// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "application/ports/progress_reporter.hpp"

namespace seabass::application
{

// One operation, one bar (#58).
//
// The readers, the audits and the use cases each announce their own
// stretch of work with start(label, n) and tick through it, and a scan
// is a dozen of those in a row. Shown one after another they make a bar
// that fills, empties and fills again, which reads as the work starting
// over, or as the first bar having lied. This folds them: the caller
// counts the whole operation first (the catalogs' track counts are a
// page-header sum or a count(*), and LibraryCatalogCache::plannedUnits()
// says what a read will still announce), announces that total ONCE on
// the real reporter, and hands this to everything below. Each stretch
// a producer announces lands end to end on the one bar, its label going
// out as phase(), its ticks as absolute positions, and the bar only ever
// moves forward.
//
// A stretch announced with no count (start(label, 0)) is one unit of
// the bar, which stays put until the stretch ends. A stretch that runs
// past its own count is held at it, and the bar is held at the planned
// total: a plan that is short by a few units costs a bar that sits at
// the end a moment longer, which is nothing next to one that restarts.
//
// finish() on this ends the current stretch and nothing else; the real
// reporter's finish() goes out from done() or the destructor, once.
class PhasedProgress : public ProgressReporter
{
public:
    // Announces `label` with `plannedTotal` on `underlying` now. A planned
    // total of 0 means the operation could not be counted (a catalog
    // that would not open, or a test cache that has no count): nothing
    // is announced here, and each stretch is then passed through as its
    // own bar, which is what every operation showed before #58 and is
    // still better than a sweeping bar that names nothing.
    //
    // `startAt`, `announce` and `endsOperation` are for an operation run
    // as several tasks in a row that share one bar (Library Health's
    // legs, one per catalog): the first announces the whole total, the
    // ones after it do not announce and begin at the offset the legs
    // before them reached, which they tick at once so the bar never
    // dips, and only the last runs the bar to its end when done.
    PhasedProgress(ProgressReporter &underlying, const std::string &label, size_t plannedTotal, size_t startAt = 0,
                   bool announce = true, bool endsOperation = true);
    ~PhasedProgress() override;
    PhasedProgress(const PhasedProgress &) = delete;
    PhasedProgress &operator=(const PhasedProgress &) = delete;

    void start(const std::string &label, size_t total) override;
    void tick(size_t current) override;
    void finish() override;
    void warn(const std::string &message) override;
    void phase(const std::string &label) override;
    void throughput(double bytesPerSecond) override { m_underlying.throughput(bytesPerSecond); }

    // Ends this reporter's part: the current stretch ends, the bar goes
    // to its planned total when this part ends the operation, and the
    // underlying reporter's finish() goes out. Idempotent.
    void done();

    // Ends the current stretch and moves the bar on by `units`: work the
    // plan had that no stretch will announce (a pass another reader
    // finished meanwhile), paid where it falls instead of at the end.
    void skip(size_t units);

    size_t plannedTotal() const { return m_plannedTotal; }
    // Units the stretches so far have covered, the current one included.
    size_t position() const { return m_position; }

private:
    void endStretch();
    void report(size_t position);

    ProgressReporter &m_underlying;
    size_t m_plannedTotal = 0;
    size_t m_offset = 0;        // where the current stretch begins
    size_t m_stretchTotal = 0;  // its own count; 0 when it has none
    bool m_inStretch = false;
    size_t m_position = 0;
    size_t m_reported = 0;
    bool m_done = false;
    bool m_endsOperation = true;
};

// What one unit of each stretch costs, so a bar moves at the pace of the
// work and not of the count (Sync Cue Points' scan raced through a pass
// that counts a stat per track and crawled through one that reads two
// analysis files per track, each a unit). A stretch is known by the label
// it is announced with; one that is not listed weighs 1, and so does one
// listed at 0, which would otherwise be planned at nothing and still move
// the bar.
//
// A stretch of n weighs n times its weight, and one announced with no
// count still costs 1, weighted or not: it has no ticks to weigh, and
// PhasedProgress moves the bar 1 when it ends.
class StretchWeights
{
public:
    StretchWeights() = default;
    StretchWeights(std::initializer_list<std::pair<const std::string, size_t>> weights) : m_weights(weights) {}

    size_t weightOf(const std::string &label) const
    {
        const auto it = m_weights.find(label);
        return it == m_weights.end() ? 1 : std::max<size_t>(it->second, 1);
    }
    // The units a stretch of `count` takes on the bar.
    size_t unitsOf(const std::string &label, size_t count) const { return count == 0 ? 1 : count * weightOf(label); }

private:
    std::map<std::string, size_t> m_weights;
};

// The stretches a bar is planned with, in the order they are planned, each
// with the units it takes. A count made before the work can be wrong: a
// pass skips the rows that need nothing (the cue read takes the tracks of
// export.pdb, not every row), and a scan scoped to a playlist compares a
// playlist where the plan counted the library. Kept per stretch, the plan
// lets each stretch fill exactly its own share whatever its count turns
// out to be, instead of paying the difference in one jump at the end.
//
// A label can come more than once ("Checking files" for each catalog, two
// "Comparing cues"): its spans are taken in the order they were planned.
class BarPlan
{
public:
    explicit BarPlan(StretchWeights weights = {}) : m_weights(std::move(weights)) {}

    // Plans a stretch of `count` under `label`: the units it takes.
    size_t add(const std::string &label, size_t count)
    {
        const size_t units = m_weights.unitsOf(label, count);
        m_spans[label].push_back(units);
        m_total += units;
        return units;
    }
    size_t total() const { return m_total; }
    const StretchWeights &weights() const { return m_weights; }
    // Every span not taken yet, taken off the plan: what its stretches
    // that never came would have moved the bar.
    size_t takeRest()
    {
        size_t rest = 0;
        for (auto &[label, spans] : m_spans) {
            for (size_t span : spans) {
                rest += span;
            }
            spans.clear();
        }
        return rest;
    }
    // The next span planned under `label`, taken off the plan.
    std::optional<size_t> take(const std::string &label)
    {
        auto it = m_spans.find(label);
        if (it == m_spans.end() || it->second.empty()) {
            return std::nullopt;
        }
        const size_t span = it->second.front();
        it->second.pop_front();
        return span;
    }

private:
    StretchWeights m_weights;
    std::map<std::string, std::deque<size_t>> m_spans;
    size_t m_total = 0;
};

// The stretches a producer announces, laid onto a PhasedProgress as their
// plan has them: a stretch the plan holds takes its planned span, however
// many it then counts, and moves through it in proportion to its own
// ticks, ending on the span when its count is done. One the plan does not
// hold takes its count times its weight, or 1 with no count. The
// producers keep their own counts, which the CLI prints and the other
// pages' bars show.
//
// A bar that could not be planned (a catalog that would not count) says
// what is running and sweeps: each stretch on a bar of its own would show
// a share starting over at nothing a dozen times in one scan.
class WeightedStretches : public ProgressReporter
{
public:
    WeightedStretches(PhasedProgress &bar, BarPlan plan) : m_bar(bar), m_plan(std::move(plan)) {}

    void start(const std::string &label, size_t total) override;
    void tick(size_t current) override;
    void finish() override { m_bar.finish(); }
    void warn(const std::string &message) override { m_bar.warn(message); }
    void phase(const std::string &label) override { m_bar.phase(label); }
    void throughput(double bytesPerSecond) override { m_bar.throughput(bytesPerSecond); }

    // The plan's work done: every span no stretch took is paid now, so
    // the bar stands where the plan said this part ends. For a read whose
    // passes another reader finished between the plan and the read.
    void settle();

private:
    PhasedProgress &m_bar;
    BarPlan m_plan;
    size_t m_count = 0;  // what the stretch counts
    size_t m_span = 0;   // what it takes on the bar
};

}  // namespace seabass::application
