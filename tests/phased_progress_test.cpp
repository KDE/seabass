// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// PhasedProgress (#58): several announced stretches become one bar that
// is announced once, labelled per stretch, and only ever moves forward.

#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "application/phased_progress.hpp"

using namespace seabass::application;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

struct Recording : ProgressReporter
{
    std::vector<std::pair<std::string, size_t>> starts;
    std::vector<size_t> ticks;
    std::vector<std::string> phases;
    std::vector<std::string> warnings;
    int finishes = 0;
    void start(const std::string &label, size_t total) override { starts.emplace_back(label, total); }
    void tick(size_t current) override { ticks.push_back(current); }
    void finish() override { ++finishes; }
    void warn(const std::string &message) override { warnings.push_back(message); }
    void phase(const std::string &label) override { phases.push_back(label); }
};

bool forwardOnly(const std::vector<size_t> &ticks)
{
    for (size_t i = 1; i < ticks.size(); ++i) {
        if (ticks[i] < ticks[i - 1]) {
            return false;
        }
    }
    return true;
}

}  // namespace

int main()
{
    // Three stretches, counted 3, 2 and none, on a bar planned at 6: one
    // announcement, three phases, positions 0..6 forward only, one finish.
    {
        Recording r;
        {
            PhasedProgress fold(r, "Checking the stick", 6);
            fold.start("Reading tracks", 3);
            fold.tick(1);
            fold.tick(2);
            fold.tick(3);
            fold.start("Reading cues", 2);
            fold.tick(1);
            fold.tick(2);
            fold.start("Committing", 0);
            fold.tick(7);  // nothing: no count
            fold.done();
        }
        check(r.starts.size() == 1 && r.starts[0].first == "Checking the stick" && r.starts[0].second == 6,
              "announced once with the plan");
        check(r.phases == std::vector<std::string>{"Reading tracks", "Reading cues", "Committing"}, "each stretch named");
        check(forwardOnly(r.ticks), "forward only");
        check(!r.ticks.empty() && r.ticks.back() == 6, "ends at the plan");
        check(r.ticks == std::vector<size_t>{1, 2, 3, 4, 5, 6}, "stretches land end to end");
        check(r.finishes == 1, "one finish");
    }
    // A stretch that ends short of its count still moves the bar its
    // whole count, so the next stretch begins where the plan put it.
    {
        Recording r;
        PhasedProgress fold(r, "op", 10);
        fold.start("a", 5);
        fold.tick(2);
        fold.start("b", 5);
        check(r.ticks.back() == 5, "a stretch ending early is counted whole");
        fold.tick(5);
        check(r.ticks.back() == 10, "and the next lands after it");
    }
    // A plan that is short: the bar holds at the end, never past it, and
    // never backs up.
    {
        Recording r;
        PhasedProgress fold(r, "op", 4);
        fold.start("a", 3);
        fold.tick(3);
        fold.start("b", 3);
        fold.tick(1);
        fold.tick(3);
        fold.done();
        check(forwardOnly(r.ticks) && r.ticks.back() == 4, "held at the planned total");
        for (size_t t : r.ticks) {
            check(t <= 4, "never past the plan");
        }
        check(r.finishes == 1, "finished once");
    }
    // A stretch that runs past its own count is held at it.
    {
        Recording r;
        PhasedProgress fold(r, "op", 10);
        fold.start("a", 3);
        fold.tick(9);
        check(r.ticks.back() == 3, "a stretch is held at its count");
        fold.start("b", 7);
        check(r.ticks.back() == 3, "the next begins after it");
    }
    // A producer's own finish() ends its stretch and nothing more; the
    // destructor finishes the real reporter once.
    {
        Recording r;
        {
            PhasedProgress fold(r, "op", 2);
            fold.start("a", 1);
            fold.tick(1);
            fold.finish();
            check(r.finishes == 0, "a stretch's finish is not the operation's");
            fold.start("b", 1);
            fold.tick(1);
        }
        check(r.finishes == 1 && r.ticks.back() == 2, "the destructor ends the operation, once");
    }
    // No plan: nothing is announced for the operation, and each stretch
    // passes through as its own bar, as before #58.
    {
        Recording r;
        PhasedProgress fold(r, "op", 0);
        fold.start("a", 5);
        fold.tick(3);
        fold.start("b", 0);
        fold.done();
        check(r.starts == std::vector<std::pair<std::string, size_t>>{{"a", 5}, {"b", 0}}, "each stretch is its own bar");
        check(r.ticks == std::vector<size_t>{3}, "ticks pass through");
        check(r.phases.empty(), "no phases: the bars carry their labels");
        check(r.finishes == 1, "and it finishes once");
    }
    // Legs of one bar: the second does not announce, begins where the
    // first stopped, and the bar never dips between them.
    {
        Recording r;
        {
            PhasedProgress first(r, "op", 10, 0, true, /*endsOperation=*/false);
            first.start("a", 4);
            first.tick(4);
            first.done();
        }
        {
            PhasedProgress second(r, "op", 10, 4, false, true);
            check(r.starts.size() == 1, "a later leg does not announce again");
            check(r.ticks.back() == 4, "and holds the bar where the first leg left it");
            second.start("b", 6);
            second.tick(3);
            check(r.ticks.back() == 7, "its stretches land after the first leg's");
            second.done();
        }
        check(forwardOnly(r.ticks) && r.ticks.back() == 10, "forward only, to the end");
        check(r.finishes == 2, "each leg finishes its task's reporter");
    }
    // Warnings and nested phases pass through.
    {
        Recording r;
        PhasedProgress fold(r, "op", 1);
        fold.warn("careful");
        fold.phase("inner");
        check(r.warnings == std::vector<std::string>{"careful"} && r.phases == std::vector<std::string>{"inner"},
              "warn and phase pass through");
    }

    // Weighed stretches laid out by their plan: a cheap pass of 4
    // (weight 1), a dear one of 2 (weight 5), one with nothing to count
    // (weight 9, still 1) and one the weights do not list. Each lands on
    // the bar as its count times its weight, end to end, forward only,
    // and the bar ends exactly at its plan.
    {
        const StretchWeights weights{{"Reading cues", 5}, {"Committing", 9}};
        check(weights.unitsOf("Checking files", 4) == 4 && weights.unitsOf("Reading cues", 2) == 10
                  && weights.unitsOf("Committing", 0) == 1,
              "a stretch weighs its count times its weight, and nothing counted is 1");
        BarPlan plan(weights);
        plan.add("Checking files", 4);
        plan.add("Reading cues", 2);
        plan.add("Committing", 0);
        plan.add("Comparing", 3);
        const size_t total = plan.total();
        check(total == 4 + 10 + 1 + 3, "the plan adds up its stretches");
        Recording r;
        {
            PhasedProgress bar(r, "Scanning", total);
            WeightedStretches weighed(bar, plan);
            weighed.start("Checking files", 4);
            for (size_t i = 1; i <= 4; ++i) {
                weighed.tick(i);
            }
            weighed.finish();
            weighed.start("Reading cues", 2);
            weighed.tick(1);
            check(r.ticks.back() == 4 + 5, "a tick of a dear stretch moves the bar its weight");
            weighed.tick(2);
            weighed.finish();
            weighed.start("Committing", 0);
            weighed.finish();
            check(r.ticks.back() == 4 + 10 + 1, "a stretch with nothing to count moves the bar 1");
            weighed.start("Comparing", 3);
            weighed.tick(2);
            weighed.tick(3);
            check(r.ticks.back() == total, "the last stretch's own last tick ends on the plan");
            weighed.finish();
            bar.done();
        }
        check(r.starts.size() == 1 && r.starts[0].second == total, "one bar, announced with the weighed plan");
        check(forwardOnly(r.ticks) && r.ticks.back() == total, "forward only, and ends at its total");
        check(r.ticks == std::vector<size_t>{1, 2, 3, 4, 9, 14, 15, 17, 18}, "each stretch its weighed share");
        check(r.phases == std::vector<std::string>{"Checking files", "Reading cues", "Committing", "Comparing"},
              "each stretch named");
    }
    // A stretch that counts other than its plan said still fills exactly
    // its planned span, so nothing is left for a jump at the end: fewer
    // (a playlist compared where the plan counted the library), more (held
    // at the span), and none at all (sits, then takes the span). A label
    // planned twice hands its spans out in order, and a stretch the plan
    // does not hold falls back to its count times its weight.
    {
        BarPlan plan(StretchWeights{{"Reading OneLibrary", 3}, {"Comparing cues", 4}});
        plan.add("Reading OneLibrary", 10);  // 30: the row pass
        plan.add("Reading OneLibrary", 2);   // 6: a second pass under the same label
        plan.add("Comparing cues", 100);     // 400, of which 3 are compared
        plan.add("Checking files", 5);       // 5, none of which needs a look
        plan.add("Comparing cues", 4);       // 16, ticking past its count
        const size_t total = plan.total() + 2;  // and one stretch nobody planned, weight 1
        Recording r;
        PhasedProgress bar(r, "Scanning", total);
        WeightedStretches weighed(bar, plan);
        weighed.start("Reading OneLibrary", 5);
        weighed.tick(5);
        check(r.ticks.back() == 30, "the first span under a label is the first planned");
        weighed.start("Reading OneLibrary", 2);
        weighed.tick(1);
        check(r.ticks.back() == 30 + 3, "the second, in proportion");
        weighed.tick(2);
        weighed.start("Comparing cues", 3);
        weighed.tick(1);
        check(r.ticks.back() == 36 + 133, "three compared where a hundred were planned: a third each");
        weighed.tick(3);
        check(r.ticks.back() == 36 + 400, "and the span is filled when the three are");
        weighed.start("Checking files", 0);
        weighed.tick(4);  // nothing counted, nothing to tick
        check(r.ticks.back() == 436, "a stretch with nothing to count sits at its start");
        weighed.start("Comparing cues", 4);
        check(r.ticks.back() == 436 + 5, "and takes its planned span when it ends");
        weighed.tick(9);
        check(r.ticks.back() == 441 + 16, "a stretch ticking past its count is held at its span");
        weighed.start("Unplanned", 2);
        weighed.tick(2);
        check(r.ticks.back() == total, "an unplanned stretch takes its count times its weight");
        check(forwardOnly(r.ticks), "forward only throughout");
        const size_t ticksBeforeDone = r.ticks.size();
        bar.done();
        check(r.ticks.size() == ticksBeforeDone, "done() has nothing left to add: no jump at the end");
    }
    // A weight of 0 weighs 1, in the plan and on the bar alike: planned at
    // nothing, the stretch would still move the bar.
    {
        const StretchWeights weights{{"Free", 0}};
        check(weights.weightOf("Free") == 1 && weights.unitsOf("Free", 3) == 3, "a weight of 0 is 1");
    }
    // A bar that could not be planned names each stretch on a sweeping
    // bar: a share starting over at nothing with every stretch says
    // nothing about the scan.
    {
        BarPlan plan(StretchWeights{{"Reading cues", 5}});
        plan.add("Reading cues", 3);
        Recording r;
        PhasedProgress bar(r, "Scanning", 0);
        WeightedStretches weighed(bar, plan);
        weighed.start("Reading cues", 3);
        weighed.tick(2);
        check(r.starts.size() == 1 && r.starts[0] == std::make_pair(std::string("Reading cues"), size_t(0)),
              "an unplanned stretch is named with no count");
        check(r.ticks.empty(), "and moves nothing");
        weighed.settle();
        check(r.ticks.empty(), "and settling an unplanned bar moves nothing");
    }
    // A part whose stretches never came (another reader finished them
    // between the plan and the read) is paid when the part is settled,
    // where it falls, and not at the end: the next part begins where the
    // plan put it.
    {
        BarPlan first(StretchWeights{{"Reading cues", 5}});
        first.add("Scanning", 4);
        first.add("Reading cues", 4);  // 20, never announced
        first.add("Checking files", 4);  // 4, never announced
        BarPlan second;
        second.add("Comparing", 2);
        const size_t total = first.total() + second.total();
        Recording r;
        PhasedProgress bar(r, "Scanning", total);
        WeightedStretches a(bar, first);
        WeightedStretches b(bar, second);
        a.start("Scanning", 4);
        a.tick(4);
        a.settle();
        check(r.ticks.back() == 4 + 20 + 4, "what the part did not announce is paid when it is settled");
        a.settle();
        check(r.ticks.back() == 28, "and only once");
        b.start("Comparing", 2);
        b.tick(1);
        check(r.ticks.back() == 29, "the next part begins where the plan put it");
        b.tick(2);
        const size_t ticksBeforeDone = r.ticks.size();
        check(r.ticks.back() == total, "the bar reaches its total on the last stretch's own tick");
        bar.done();
        check(r.ticks.size() == ticksBeforeDone, "and done() has nothing left to add");
        check(forwardOnly(r.ticks), "forward only");
    }

    if (failures) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "phased_progress_test: all cases passed\n";
    return 0;
}
