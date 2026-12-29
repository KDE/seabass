// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cmath>
#include <functional>
#include <iostream>
#include <random>
#include <string>
#include <tuple>

#include "domain/matching_policy.hpp"
#include "domain/sync_last_check.hpp"
#include "domain/onelibrary_cue_table.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track_matching.hpp"

using namespace seabass::domain;
using namespace std::chrono;

Track makeTrack(std::string id, std::string filename, double duration, std::vector<CuePoint> cues,
                 std::string title = "", std::string artist = "")
{
    Track t;
    t.sourceId = std::move(id);
    t.filename = std::move(filename);
    t.durationSeconds = duration;
    t.cues = std::move(cues);
    t.title = std::move(title);
    t.artist = std::move(artist);
    return t;
}

// #516 slice 2: Sync and a loop on another pad than Engine's. Printing
// checks, so a build without asserts still fails: each prints FAILED with
// its name, and main returns non-zero.
namespace moved_loop
{

int failures = 0;

void check(bool ok, const std::string &name, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED " << name << ": " << what << "\n";
    }
}

CuePoint hot(int pad, double ms)
{
    CuePoint c;
    c.kind = CuePoint::Kind::Hot;
    c.hotCueNumber = pad;
    c.positionMs = ms;
    return c;
}

CuePoint loop(int pad, double ms, double endMs)
{
    CuePoint c = hot(pad, ms);
    c.isLoop = true;
    c.loopEndMs = endMs;
    return c;
}

Track side(const std::string &format, std::vector<CuePoint> cues)
{
    Track t = makeTrack(format == "engine" ? "e1" : "r1", "Nachtfahrt.mp3", 240.0, std::move(cues), "Nachtfahrt",
                        "Seabass Test");
    t.format = format;
    t.bpm = 128.0;
    return t;
}

SyncPlan planOf(const Track &x, const Track &e, bool engineIsA)
{
    const auto now = std::chrono::system_clock::now();
    return engineIsA ? SyncPlanner::plan(SyncMatch{e, x}, now, now) : SyncPlanner::plan(SyncMatch{x, e}, now, now);
}

// What each answer writes, named by the side it goes onto.
const std::vector<CuePoint> &ontoX(const SyncPlan &plan, bool engineIsA)
{
    return engineIsA ? plan.cuesIfAWins : plan.cuesIfBWins;
}
const std::vector<CuePoint> &ontoE(const SyncPlan &plan, bool engineIsA)
{
    return engineIsA ? plan.cuesIfBWins : plan.cuesIfAWins;
}
SyncPlan::Direction toX(bool engineIsA)
{
    return engineIsA ? SyncPlan::Direction::ToB : SyncPlan::Direction::ToA;
}
SyncPlan::Direction toE(bool engineIsA)
{
    return engineIsA ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;
}

std::vector<CuePoint> loopsOf(const std::vector<CuePoint> &cues)
{
    std::vector<CuePoint> out;
    for (const CuePoint &c : cues) {
        if (c.kind == CuePoint::Kind::Hot && c.isLoop) {
            out.push_back(c);
        }
    }
    return out;
}

bool hasLoop(const std::vector<CuePoint> &cues, int pad, double ms, double endMs)
{
    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return c.kind == CuePoint::Kind::Hot && c.isLoop && c.hotCueNumber == pad && std::abs(c.positionMs - ms) < 1.0
            && std::abs(c.loopEndMs - endMs) < 1.0;
    });
}

bool loopOnPad(const std::vector<CuePoint> &cues, int pad)
{
    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return c.kind == CuePoint::Kind::Hot && c.isLoop && c.hotCueNumber == pad;
    });
}

bool cueOnPad(const std::vector<CuePoint> &cues, int pad)
{
    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return c.kind == CuePoint::Kind::Hot && !c.isLoop && c.hotCueNumber == pad;
    });
}

// A pad with a hot cue and a loop at once: what Sync must never make.
bool anyPair(const std::vector<CuePoint> &cues)
{
    for (int pad = 1; pad <= 8; ++pad) {
        if (cueOnPad(cues, pad) && loopOnPad(cues, pad)) {
            return true;
        }
    }
    return false;
}

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

std::string said(const SyncPlan &plan)
{
    return " (reason " + std::to_string(static_cast<int>(plan.reason)) + ", needsChoice "
        + std::to_string(plan.needsChoice) + ", direction " + std::to_string(static_cast<int>(plan.direction))
        + ", kind " + std::to_string(static_cast<int>(plan.kind)) + ": \"" + plan.reasonText + "\" / note \""
        + plan.padNote + "\"" + (plan.lastCheck.empty() ? "" : ", last check \"" + plan.lastCheck + "\"") + ")";
}

bool quiet(const SyncPlan &plan)
{
    return !plan.needsChoice && plan.direction == SyncPlan::Direction::None;
}

// The hot cues (not loops) of a list, for comparing two plans' pads.
std::vector<std::pair<int, long long>> hotCuesOf(const std::vector<CuePoint> &cues)
{
    std::vector<std::pair<int, long long>> out;
    for (const CuePoint &c : cues) {
        if (c.kind == CuePoint::Kind::Hot && !c.isLoop) {
            out.emplace_back(c.hotCueNumber, std::llround(c.positionMs));
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Every list a plan can write onto the other side (not Engine).
std::vector<std::vector<CuePoint>> writesOntoX(const SyncPlan &plan, bool engineIsA)
{
    std::vector<std::vector<CuePoint>> out;
    if (plan.direction == toX(engineIsA)) {
        out.push_back(plan.cuesToApply);
    }
    if (plan.needsChoice && (engineIsA ? plan.offersA : plan.offersB)) {
        out.push_back(ontoX(plan, engineIsA));
    }
    if (!plan.cuesIfKeepBoth.empty() && plan.keepBothDirection == toX(engineIsA)) {
        out.push_back(plan.cuesIfKeepBoth);
    }
    return out;
}

bool noWriteMakesAPair(const SyncPlan &plan, bool engineIsA)
{
    const auto writes = writesOntoX(plan, engineIsA);
    return std::none_of(writes.begin(), writes.end(), [](const std::vector<CuePoint> &w) { return anyPair(w); });
}

// The round 2 review's MUST cases (M1a, M1b, M2): a Sync never makes a
// pad pair on the other side, and never takes a pad a cue there holds.
void runReview2(bool engineIsA, const std::string &order)
{
    // M1a: rekordbox has nothing on pad 1 (or no cues at all, or only a
    // 0:00 cue there): Engine's hot cue 1 lands on pad 1, so its loop 1
    // goes onto a free pad, said, and the next Sync is quiet.
    for (const auto &[what, xCues] : std::vector<std::pair<std::string, std::vector<CuePoint>>>{
             {"pad 1 empty", {hot(2, 5000.0)}},
             {"no cues", {}},
             {"0:00 cue on pad 1", {hot(1, 0.0), hot(2, 5000.0)}}}) {
        const std::string name = "m1a-loop-beside-engine-hot-cue (" + what + ")" + order;
        const Track x = side("rekordbox", xCues);
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0), hot(2, 5000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(!writesOntoX(plan, engineIsA).empty(), name, "a write onto rekordbox" + said(plan));
        check(noWriteMakesAPair(plan, engineIsA), name, "no write makes a pair on pad 1" + said(plan));
        check(plan.direction != toX(engineIsA) || hasLoop(plan.cuesToApply, 3, 2268.0, 2721.0), name,
              "the loop onto pad 3, the first free one" + said(plan));
        // Round 3, S4: rekordbox's pad 1 holds no hot cue, so the row says
        // what is true: Engine's hot cue 1 goes there.
        check(plan.padNote == "Pad 1 loop goes onto pad 3 in rekordbox: Engine DJ's hot cue 1 goes there.", name,
              "the row says so, and why" + said(plan));
        if (plan.direction == toX(engineIsA)) {
            Track after = x;
            after.cues = plan.cuesToApply;
            const SyncPlan again = planOf(after, e, engineIsA);
            check(quiet(again) && again.padPairs == 0, name + " again", "quiet, no pair" + said(again));
        }
        std::cout << name << " done\n";
    }

    // M1b: after the first Sync rekordbox holds the loop on pad 3, then the
    // DJ sets hot cue 3 on the Prime. Hot cue 3 must not land beside the
    // loop on pad 3: the loop moves to the next free pad (2), said.
    {
        const std::string name = "m1b-hot-cue-set-later" + order;
        const Track x = side("rekordbox", {hot(1, 1000.0), loop(3, 2268.0, 2721.0)});
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0), hot(3, 8000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(noWriteMakesAPair(plan, engineIsA), name, "no write makes a pair on pad 3" + said(plan));
        check(plan.direction == toX(engineIsA) && !plan.needsChoice, name, "a write onto rekordbox" + said(plan));
        check(cueOnPad(plan.cuesToApply, 3) && hasLoop(plan.cuesToApply, 2, 2268.0, 2721.0)
                  && loopsOf(plan.cuesToApply).size() == 1,
              name, "hot cue 3 on pad 3, the loop once, on pad 2");
        check(contains(plan.padNote, "pad 2"), name, "the row names the loop's new pad" + said(plan));
        Track after = x;
        after.cues = plan.cuesToApply;
        const SyncPlan again = planOf(after, e, engineIsA);
        check(quiet(again), name + " again", "quiet" + said(again));
        std::cout << name << " done\n";
    }
    // M1b: rekordbox has loop 1 alone, Engine hot cue 1 and loop 1.
    {
        const std::string name = "m1b-loop-alone-in-rekordbox" + order;
        const Track x = side("rekordbox", {loop(1, 2268.0, 2721.0)});
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(noWriteMakesAPair(plan, engineIsA), name, "no write makes a pair on pad 1" + said(plan));
        check(plan.direction != toX(engineIsA)
                  || (cueOnPad(plan.cuesToApply, 1) && hasLoop(plan.cuesToApply, 2, 2268.0, 2721.0)),
              name, "hot cue 1 on pad 1, the loop on pad 2" + said(plan));
        check(contains(plan.padNote, "pad 2"), name, "the row names the loop's new pad" + said(plan));
        std::cout << name << " done\n";
    }
    // M1b with no free pad: asked, and no answer makes a pair.
    {
        const std::string name = "m1b-no-free-pad" + order;
        std::vector<CuePoint> full{loop(1, 2268.0, 2721.0)};
        std::vector<CuePoint> eFull{hot(1, 1000.0), loop(1, 2268.0, 2721.0)};
        for (int pad = 2; pad <= 8; ++pad) {
            full.push_back(hot(pad, 10000.0 * pad));
            eFull.push_back(hot(pad, 10000.0 * pad));
        }
        const SyncPlan plan = planOf(side("rekordbox", full), side("engine", eFull), engineIsA);
        check(plan.needsChoice, name, "asked" + said(plan));
        check(noWriteMakesAPair(plan, engineIsA), name, "no answer makes a pair" + said(plan));
        // Round 3, N3: Engine's answer takes the loop off rekordbox.
        check(contains(plan.reasonText, "Engine DJ's cues put the hot cue there and take the loop off rekordbox, so it "
                                        "stays on Engine DJ only"),
              name, "says the loop is taken off rekordbox" + said(plan));
        std::cout << name << " done\n";
    }

    // S1: the partner beside another difference (hot cue 5 set on the
    // Prime): Engine's loop is compared with the pad 3 loop as one pad of
    // the question, said, and either answer settles the track.
    {
        const std::string name = "s1-partner-beside-other-difference" + order;
        const Track x = side("rekordbox", {hot(1, 1000.0), loop(3, 5100.0, 9000.0), hot(2, 60000.0)});
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 20000.0, 22000.0), hot(2, 61000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.needsChoice, name, "asked" + said(plan));
        // Round 3, S2: which loop each answer overwrites.
        check(contains(plan.reasonText,
                       "Engine DJ's loop 1 (0:20.000 to 0:22.000) is compared with the loop on pad 3 in rekordbox (0:05.100 "
                       "to 0:09.000): pad 1 holds a hot cue there. They may be two loops: Engine DJ's cues put its loop "
                       "on pad 3 in rekordbox, over the loop there; rekordbox's cues put the pad 3 loop on Engine DJ as "
                       "its loop 1, over Engine DJ's"),
              name, "says which loops are compared, and which each answer overwrites" + said(plan));
        check(noWriteMakesAPair(plan, engineIsA), name, "no answer makes a pair" + said(plan));
        Track afterEngine = x;
        afterEngine.cues = ontoX(plan, engineIsA);
        const SyncPlan e1 = planOf(afterEngine, e, engineIsA);
        check(quiet(e1), name + " after Engine's answer", "quiet" + said(e1));
        check(loopsOf(afterEngine.cues).size() == 1 && hasLoop(afterEngine.cues, 3, 20000.0, 22000.0), name,
              "Engine's answer: its loop on pad 3, once");
        Track afterOther = e;
        afterOther.cues = ontoE(plan, engineIsA);
        const SyncPlan x1 = planOf(x, afterOther, engineIsA);
        check(quiet(x1), name + " after rekordbox's answer", "quiet" + said(x1));
        check(hasLoop(afterOther.cues, 1, 5100.0, 9000.0) && !loopOnPad(afterOther.cues, 3), name,
              "rekordbox's answer: the pad 3 loop's place on Engine's loop 1");
        std::cout << name << " done\n";
    }
    // S2: the loop question says what differs and why.
    {
        const std::string name = "s2-question-says-what-and-why" + order;
        const Track x = side("rekordbox", {hot(1, 1000.0), loop(3, 5100.0, 9000.0)});
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 20000.0, 22000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(contains(plan.reasonText, "Engine DJ's loop 1 (0:20.000 to 0:22.000) and the loop on pad 3 in rekordbox "
                                        "(0:05.100 to 0:09.000) differ. They may be one loop that was changed, or two "
                                        "loops; pad 1 in rekordbox holds a hot cue, so Engine DJ's loop cannot go there"),
              name, "what and why" + said(plan));
        std::cout << name << " done\n";
    }
    // N5: the left-out line names the pads that cannot be cleared in
    // rekordbox (Engine's own loop, OneLibrary's cue table).
    {
        const std::string name = "n5-left-out-names-pads-elsewhere" + order;
        std::vector<CuePoint> xCues{hot(1, 1000.0)};
        std::vector<CuePoint> eCues{hot(1, 1000.0), loop(1, 2268.0, 2721.0), loop(8, 90000.0, 92000.0)};
        for (int pad = 2; pad <= 6; ++pad) {
            xCues.push_back(hot(pad, 10000.0 * pad));
            eCues.push_back(hot(pad, 10000.0 * pad));
        }
        Track x = side("rekordbox", xCues);
        x.padsTakenElsewhere = {7};
        const SyncPlan plan = planOf(x, side("engine", eCues), engineIsA);
        check(contains(plan.padNote, "pad 8 in Engine DJ only and pad 7 in OneLibrary's cue table only"), name,
              "names pads 8 and 7" + said(plan));
        std::cout << name << " done\n";
    }

    // M2: a hot cue in the first second (ignored by the preference) holds
    // its pad: never the loop's "free" pad, never written over.
    {
        const std::string name = "m2-start-cue-holds-its-pad" + order;
        const Track x = side("rekordbox", {hot(1, 30000.0), hot(2, 50.0)});
        const Track e = side("engine", {hot(1, 30000.0), loop(1, 2268.0, 2721.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.direction == toX(engineIsA), name, "a write onto rekordbox" + said(plan));
        check(hasLoop(plan.cuesToApply, 3, 2268.0, 2721.0) && !loopOnPad(plan.cuesToApply, 2), name,
              "the loop onto pad 3, not pad 2" + said(plan));
        check(std::any_of(plan.cuesToApply.begin(), plan.cuesToApply.end(),
                          [](const CuePoint &c) { return !c.isLoop && c.hotCueNumber == 2 && c.positionMs == 50.0; }),
              name, "hot cue 2 at 0:00.050 stays");
        std::cout << name << " done\n";
    }
    {
        const std::string name = "m2-start-hot-cue-1" + order;
        const Track x = side("rekordbox", {hot(1, 50.0)});
        const Track e = side("engine", {hot(1, 50.0), loop(1, 2268.0, 2721.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(noWriteMakesAPair(plan, engineIsA), name, "no write makes a pair on pad 1" + said(plan));
        check(plan.direction == toX(engineIsA) && hasLoop(plan.cuesToApply, 2, 2268.0, 2721.0)
                  && std::any_of(plan.cuesToApply.begin(), plan.cuesToApply.end(),
                                 [](const CuePoint &c) { return !c.isLoop && c.hotCueNumber == 1 && c.positionMs == 50.0; }),
              name, "the loop on pad 2, hot cue 1 at 0:00.050 stays" + said(plan));
        std::cout << name << " done\n";
    }
}

CuePoint memoryCue(double ms)
{
    CuePoint c;
    c.kind = CuePoint::Kind::Memory;
    c.positionMs = ms;
    return c;
}

CuePoint memoryLoop(double ms, double endMs)
{
    CuePoint c = memoryCue(ms);
    c.isLoop = true;
    c.loopEndMs = endMs;
    return c;
}

bool holds(const std::vector<CuePoint> &cues, const CuePoint &want)
{
    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return c.kind == want.kind && c.isLoop == want.isLoop && std::abs(c.positionMs - want.positionMs) < 1.0
            && (c.kind != CuePoint::Kind::Hot || c.hotCueNumber == want.hotCueNumber)
            && (!c.isLoop || std::abs(c.loopEndMs - want.loopEndMs) < 1.0);
    });
}

// Every way out of a plan, applied as a save would, then planned again.
// `writesAfter`: that many writes that ask nothing may follow first (a plan
// writes one way, so what the other side alone has goes over next).
void settlesAfterEveryAnswer(const Track &x, const Track &e, bool engineIsA, const std::string &name,
                             int writesAfter = 0)
{
    const SyncPlan plan = planOf(x, e, engineIsA);
    if (quiet(plan)) {
        return;
    }
    std::vector<std::pair<std::string, std::pair<bool, std::vector<CuePoint>>>> ways;
    if (!plan.needsChoice) {
        ways.push_back({"the write", {plan.direction == toE(engineIsA), plan.cuesToApply}});
    } else {
        // An answer the last check took away is not there to pick.
        if (engineIsA ? plan.offersA : plan.offersB) {
            ways.push_back({"Engine's answer", {false, ontoX(plan, engineIsA)}});
        }
        if (engineIsA ? plan.offersB : plan.offersA) {
            ways.push_back({"rekordbox's answer", {true, ontoE(plan, engineIsA)}});
        }
        if (!plan.cuesIfKeepBoth.empty()) {
            ways.push_back({"Keep both", {plan.keepBothDirection == toE(engineIsA), plan.cuesIfKeepBoth}});
        }
    }
    for (const auto &[answer, write] : ways) {
        Track x2 = x;
        Track e2 = e;
        (write.first ? e2 : x2).cues = write.second;
        SyncPlan again = planOf(x2, e2, engineIsA);
        for (int step = 0; step < writesAfter && !again.needsChoice && again.direction != SyncPlan::Direction::None;
             ++step) {
            (again.direction == toE(engineIsA) ? e2 : x2).cues = again.cuesToApply;
            again = planOf(x2, e2, engineIsA);
        }
        check(quiet(again), name + ", " + answer, "the next Sync is quiet" + said(again));
    }
}

// Round 3 of the review (M2, M3).
void runReview3(bool engineIsA, const std::string &order)
{
    // Round 3, S3: a question whose Engine answer moves rekordbox's loop
    // off pad 1 (Engine's hot cue 1 goes there) says so in the question,
    // and a row that writes onto Engine only says no move.
    {
        const std::string name = "s3-move-said-in-question" + order;
        const Track x = side("rekordbox", {loop(1, 120000.0, 122000.0)});
        const Track e = side("engine", {hot(1, 10000.0), loop(1, 150000.0, 152000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.needsChoice, name, "asked" + said(plan));
        check(noWriteMakesAPair(plan, engineIsA), name, "no answer makes a pair" + said(plan));
        check(contains(plan.reasonText, "If Engine DJ wins, its loop goes onto pad 2 in rekordbox, as pad 1 gets "
                                        "Engine DJ's hot cue.")
                  && contains(plan.reasonText, "(2:30.000 to 2:32.000)"),
              name, "the question says the move" + said(plan));
        settlesAfterEveryAnswer(x, e, engineIsA, name);
        std::cout << name << " done\n";
    }
    {
        const std::string name = "s3-no-move-said-on-a-write-onto-engine" + order;
        // rekordbox gained a memory cue; Engine's loop beside its hot cue
        // 1 would go onto pad 3 in rekordbox, but this row writes only
        // onto Engine.
        const Track x = side("rekordbox", {hot(1, 1000.0), hot(2, 5000.0), memoryCue(90000.0)});
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0), hot(2, 5000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        if (!plan.needsChoice && plan.direction != SyncPlan::Direction::None && plan.direction != toX(engineIsA)) {
            check(!contains(plan.padNote, "goes onto pad"), name, "no move said on a write onto Engine" + said(plan));
        }
        std::cout << name << " done\n";
    }

    // M3: rekordbox holds a hot loop and a memory loop at one place, as it
    // often does. Engine's loop 1 beside its hot cue 1 is that hot loop on
    // pad 3: nothing to do.
    {
        const std::string name = "m3-hot-loop-and-memory-loop-at-one-place" + order;
        const Track x = side("rekordbox", {hot(1, 1000.0), loop(3, 2268.0, 2721.0), memoryLoop(2268.0, 2721.0)});
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(quiet(plan) && plan.padPairs == 0, name, "nothing to do" + said(plan));
        settlesAfterEveryAnswer(x, e, engineIsA, name);
        std::cout << name << " done\n";
    }
    // M3: only the memory loop in rekordbox. Engine's loop 1 is that memory
    // loop as Engine holds it: nothing to do, and never renumbered.
    {
        const std::string name = "m3-memory-loop-only" + order;
        const Track x = side("rekordbox", {hot(1, 1000.0), memoryLoop(2268.0, 2721.0)});
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(quiet(plan), name, "nothing to do" + said(plan));
        settlesAfterEveryAnswer(x, e, engineIsA, name);
        for (const auto *list : {&ontoE(plan, engineIsA), &plan.cuesToApply}) {
            check(list->empty() || hasLoop(*list, 1, 2268.0, 2721.0), name, "Engine's loop stays loop 1");
        }
        // rekordbox's pad 1 empty: Engine's hot cue 1 goes there, the loop
        // stays the memory loop, and then it is quiet.
        const Track empty = side("rekordbox", {memoryLoop(2268.0, 2721.0)});
        const SyncPlan first = planOf(empty, e, engineIsA);
        check(noWriteMakesAPair(first, engineIsA), name + " pad 1 empty", "no pair" + said(first));
        settlesAfterEveryAnswer(empty, e, engineIsA, name + " pad 1 empty");
        std::cout << name << " done\n";
    }

    // M2: no pad is free for the loop beside the hot cue 3 the DJ set on
    // the Prime, so Sync asks. rekordbox's answer takes hot cue 3 off
    // Engine and nothing else: Engine's pads 5 to 7 (rekordbox's memory
    // cues), its cue point and its own hot cue 8 all stay.
    {
        const std::string name = "m2-no-free-pad-rekordbox-answer-keeps-engine" + order;
        const Track x = side("rekordbox", {hot(1, 1000.0), hot(2, 2000.0), loop(3, 2268.0, 2721.0), hot(4, 4000.0),
                                           memoryCue(40000.0), memoryCue(50000.0), memoryCue(60000.0)});
        const Track e = side("engine", {hot(1, 1000.0), hot(2, 2000.0), hot(3, 8000.0), hot(4, 4000.0),
                                        loop(1, 2268.0, 2721.0), hot(5, 40000.0), hot(6, 50000.0), hot(7, 60000.0),
                                        hot(8, 70000.0), memoryCue(15000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.needsChoice, name, "asked" + said(plan));
        check(noWriteMakesAPair(plan, engineIsA), name, "no answer makes a pair" + said(plan));
        const std::vector<CuePoint> &other = ontoE(plan, engineIsA);
        for (const CuePoint &want : {hot(1, 1000.0), hot(2, 2000.0), hot(4, 4000.0), loop(1, 2268.0, 2721.0),
                                     hot(5, 40000.0), hot(6, 50000.0), hot(7, 60000.0), hot(8, 70000.0),
                                     memoryCue(15000.0)}) {
            check(holds(other, want), name,
                  "rekordbox's answer keeps Engine's " + std::string(want.kind == CuePoint::Kind::Memory ? "cue point" : "pad ")
                      + (want.kind == CuePoint::Kind::Memory ? "" : std::to_string(want.hotCueNumber)) + " at "
                      + formatCuePosition(want.positionMs));
        }
        check(!cueOnPad(other, 3), name, "rekordbox's answer takes hot cue 3 off Engine");
        check(std::none_of(other.begin(), other.end(),
                           [](const CuePoint &c) { return c.kind == CuePoint::Kind::Memory && c.positionMs != 15000.0; }),
              name, "no raw memory cue of rekordbox's onto Engine");
        std::cout << name << " done\n";
    }
}

// Every list a plan can write onto Engine DJ.
std::vector<std::pair<std::string, std::vector<CuePoint>>> writesOntoE(const SyncPlan &plan, bool engineIsA)
{
    std::vector<std::pair<std::string, std::vector<CuePoint>>> out;
    if (plan.direction == toE(engineIsA)) {
        out.push_back({"the write", plan.cuesToApply});
    }
    if (plan.needsChoice && (engineIsA ? plan.offersB : plan.offersA)) {
        out.push_back({"rekordbox's answer", ontoE(plan, engineIsA)});
    }
    if (!plan.cuesIfKeepBoth.empty() && plan.keepBothDirection == toE(engineIsA)) {
        out.push_back({"Keep both", plan.cuesIfKeepBoth});
    }
    return out;
}

// Engine DJ holds one hot cue and one loop a pad: a list with two of one
// kind on a pad loses one of them (its writer keeps the last).
std::string twoOnOneSlot(const std::vector<CuePoint> &cues)
{
    for (int pad = 1; pad <= 8; ++pad) {
        for (const bool isLoop : {false, true}) {
            const auto count = std::count_if(cues.begin(), cues.end(), [&](const CuePoint &c) {
                return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad && c.isLoop == isLoop;
            });
            if (count > 1) {
                return std::string("two ") + (isLoop ? "loops" : "hot cues") + " on pad " + std::to_string(pad);
            }
        }
    }
    return {};
}

std::string listed(const std::vector<CuePoint> &cues)
{
    std::string out;
    for (const CuePoint &c : cues) {
        out += (out.empty() ? "" : " ")
            + (c.kind == CuePoint::Kind::Memory ? std::string(c.isLoop ? "mL" : "m")
                                                : std::string(c.isLoop ? "L" : "H") + std::to_string(c.hotCueNumber))
            + "@" + std::to_string(std::llround(c.positionMs));
    }
    return "{" + out + "}";
}

// Round 4 of the review (M1, M2): writes onto Engine DJ that lose a loop.
void runReview4(bool engineIsA, const std::string &order)
{
    // M1: hot cue 1 in the first second on both sides (ignored, the
    // default), so loop slot 1 looks free to the translation. Engine's
    // loop 1 at L was just set on the Prime; rekordbox has a new memory
    // loop K. Every write onto Engine keeps L on loop 1 and gives K
    // another slot (or leaves it out, said); none holds two loops on one.
    const CuePoint engineLoop = loop(1, 2268.0, 2721.0);
    const CuePoint newLoop = memoryLoop(90000.0, 92000.0);
    std::vector<CuePoint> fullPads;
    for (int pad = 2; pad <= 8; ++pad) {
        fullPads.push_back(hot(pad, pad * 5000.0));
    }
    std::vector<CuePoint> m1aX{hot(1, 400.0), hot(2, 10000.0), newLoop};
    std::vector<CuePoint> m1aE{hot(1, 400.0), hot(2, 10000.0), engineLoop};
    std::vector<CuePoint> m1bX{hot(1, 400.0), hot(2, 10000.0), loop(3, 2268.0, 2721.0), newLoop};
    std::vector<CuePoint> m1cX{hot(1, 400.0)};
    std::vector<CuePoint> m1cE{hot(1, 400.0), engineLoop};
    for (const CuePoint &c : fullPads) {
        m1cX.push_back(c);
        m1cE.push_back(c);
    }
    m1cX.push_back(newLoop);
    for (const auto &[what, xCues, eCues] : std::vector<std::tuple<std::string, std::vector<CuePoint>, std::vector<CuePoint>>>{
             {"a new memory loop", m1aX, m1aE},
             {"rekordbox holds loop 3 at L already", m1bX, m1aE},
             {"no pad free", m1cX, m1cE}}) {
        const std::string name = "m1-first-second-hot-cue-keeps-engine-loop (" + what + ")" + order;
        const Track x = side("rekordbox", xCues);
        const Track e = side("engine", eCues);
        const SyncPlan plan = planOf(x, e, engineIsA);
        const auto writes = writesOntoE(plan, engineIsA);
        // No pad free: K has no slot on Engine and stays off it, said, and
        // nothing need be written; else a write onto Engine.
        const bool keptOff = std::any_of(plan.cuesLeftOut.begin(), plan.cuesLeftOut.end(),
                                         [&](const CuePoint &c) { return std::abs(c.positionMs - newLoop.positionMs) < 1.0; });
        check(!writes.empty() || (what == "no pad free" && keptOff && plan.reason != SyncPlan::Reason::LoopsHeldOut),
              name, "a write onto Engine is offered, or K said to stay off" + said(plan));
        for (const auto &[answer, write] : writes) {
            const std::string two = twoOnOneSlot(write);
            check(two.empty(), name, answer + " holds " + two + " " + listed(write) + said(plan));
            check(hasLoop(write, 1, 2268.0, 2721.0), name,
                  answer + " keeps Engine's loop 1 at 0:02.268 " + listed(write) + said(plan));
        }
        settlesAfterEveryAnswer(x, e, engineIsA, name, 1);
        std::cout << name << " done\n";
    }

    // M2: Engine's loop 1 beside its hot cue 1 is rekordbox's memory loop
    // at L (no hot loop there). A write onto Engine gives that memory
    // loop Engine's own number and adds nothing beside it.
    for (const auto &[what, xCues] : std::vector<std::pair<std::string, std::vector<CuePoint>>>{
             {"unasked, a new memory cue", {hot(1, 1000.0), memoryLoop(2268.0, 2721.0), memoryCue(90000.0)}},
             {"rekordbox's answer, hot cue 1 elsewhere", {hot(1, 14000.0), memoryLoop(2268.0, 2721.0)}}}) {
        const std::string name = "m2-memory-loop-not-written-twice (" + what + ")" + order;
        const Track x = side("rekordbox", xCues);
        const Track e = side("engine", {hot(1, 1000.0), engineLoop});
        const SyncPlan plan = planOf(x, e, engineIsA);
        const auto writes = writesOntoE(plan, engineIsA);
        check(!writes.empty(), name, "a write onto Engine is offered" + said(plan));
        for (const auto &[answer, write] : writes) {
            const auto atL = std::count_if(write.begin(), write.end(), [](const CuePoint &c) {
                return c.kind == CuePoint::Kind::Hot && c.isLoop && std::abs(c.positionMs - 2268.0) < 1.0;
            });
            check(atL == 1, name, answer + " holds the loop at 0:02.268 once " + listed(write) + said(plan));
            check(hasLoop(write, 1, 2268.0, 2721.0), name, answer + " keeps it on loop 1 " + listed(write) + said(plan));
            check(twoOnOneSlot(write).empty(), name, answer + " holds " + twoOnOneSlot(write) + said(plan));
        }
        settlesAfterEveryAnswer(x, e, engineIsA, name);
        std::cout << name << " done\n";
    }


    // S4: hot cue 1 in the first second on both sides, Engine's loop 1
    // beside it moves in rekordbox: the note does not say Engine's hot
    // cue 1 goes onto pad 1, which rekordbox already holds.
    {
        const std::string name = "s4-first-second-cue-not-said-to-go-there" + order;
        const Track x = side("rekordbox", {hot(1, 400.0), hot(2, 20000.0)});
        const Track e = side("engine", {hot(1, 400.0), loop(1, 120000.0, 122000.0), hot(2, 20000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        const std::string all = plan.reasonText + " " + plan.padNote;
        check(!all.contains("hot cue 1 goes there"), name, "no first-second cue said to go there" + said(plan));
        std::cout << name << " done\n";
    }
}

bool writesNothing(const SyncPlan &plan)
{
    return plan.cuesToApply.empty() && plan.cuesIfAWins.empty() && plan.cuesIfBWins.empty()
        && plan.cuesIfKeepBoth.empty() && !plan.offersA && !plan.offersB;
}

// Round 5: rare shapes are held out and said, not handled.
void runReview5(bool engineIsA, const std::string &order)
{
    // 1. Engine DJ holds the same loop on two pads: held out before it is
    // planned, with the pads, whatever else differs. Round 4's M1 (loop 1
    // beside hot cue 1, loop 4 where the import puts the memory loop), one
    // of round 4's 48 (loops 1 and 2, a hot cue in the first second on
    // pad 2), and two loops with no hot cue beside either.
    for (const auto &[what, xCues, eCues, pads] :
         std::vector<std::tuple<std::string, std::vector<CuePoint>, std::vector<CuePoint>, std::string>>{
             {"round 4's M1",
              {hot(1, 10000.0), hot(2, 20000.0), memoryLoop(120000.0, 122000.0), memoryCue(180000.0)},
              {hot(1, 10000.0), loop(1, 120000.0, 122000.0), hot(2, 20000.0), loop(4, 120000.0, 122000.0)},
              "pads 1 and 4"},
             {"one of round 4's 48",
              {memoryCue(180000.0), memoryLoop(120000.0, 122000.0)},
              {hot(1, 10000.0), loop(1, 120000.0, 122000.0), hot(2, 400.0), loop(2, 120000.0, 122000.0)},
              "pads 1 and 2"},
             {"no hot cue beside either",
              {loop(2, 120000.0, 122000.0), memoryCue(180000.0)},
              {loop(2, 120000.0, 122000.0), loop(5, 120020.0, 122010.0)},
              "pads 2 and 5"}}) {
        const std::string name = "r5-same-loop-on-two-pads-held-out (" + what + ")" + order;
        const SyncPlan plan = planOf(side("rekordbox", xCues), side("engine", eCues), engineIsA);
        check(plan.reason == SyncPlan::Reason::LoopsHeldOut && plan.needsChoice && writesNothing(plan), name,
              "held out, nothing offered" + said(plan));
        check(contains(plan.reasonText, "Engine DJ has the same loop on " + pads
                                            + ". Delete one of them in Browse Library, then Sync again"),
              name, "the text names " + pads + said(plan));
        check(plan.padNote.empty(), name, "no pad note beside it" + said(plan));
        std::cout << name << " done\n";
    }
    // rekordbox holds one loop on two pads, and Engine a loop: which of
    // the two Engine's loop is nothing tells. Held out too, said for
    // rekordbox.
    for (const auto &[what, eCues] : std::vector<std::pair<std::string, std::vector<CuePoint>>>{
             {"Engine holds a loop", {hot(1, 10000.0), loop(1, 150000.0, 152000.0)}}}) {
        const std::string name = "r5-same-loop-on-two-rekordbox-pads-held-out (" + what + ")" + order;
        const Track x = side("rekordbox", {loop(2, 120000.0, 122000.0), loop(5, 120000.0, 122000.0), hot(1, 10000.0)});
        const SyncPlan plan = planOf(x, side("engine", eCues), engineIsA);
        check(plan.reason == SyncPlan::Reason::LoopsHeldOut && writesNothing(plan), name,
              "held out, nothing offered" + said(plan));
        check(contains(plan.reasonText, "rekordbox has the same loop on pads 2 and 5. Delete one of them in rekordbox, "
                                        "export the track again, then Sync again"),
              name, "the text names rekordbox's pads 2 and 5" + said(plan));
        std::cout << name << " done\n";
    }
    // But with no loop on Engine there is nothing to tell apart: the
    // loop goes over on both pads, as a track of the anonymized fixture
    // (rekordbox's loop on pads 1 and 3, Engine DJ empty) shows. And a
    // loop both sides hold on the same two pads, pad for pad, is no
    // question either: Engine's other hot cue goes over and Sync ends.
    for (const auto &[what, xCues, eCues] :
         std::vector<std::tuple<std::string, std::vector<CuePoint>, std::vector<CuePoint>>>{
             {"Engine holds no loop", {loop(1, 59636.0, 61874.0), loop(3, 59636.0, 61874.0)}, {}},
             {"Engine holds a hot cue", {loop(2, 120000.0, 122000.0), loop(5, 120000.0, 122000.0), hot(1, 10000.0)},
              {hot(1, 10000.0)}},
             {"both pad for pad", {loop(1, 120000.0, 122000.0), loop(2, 120000.0, 122000.0)},
              {loop(1, 120000.0, 122000.0), loop(2, 120000.0, 122000.0), hot(3, 30000.0)}}}) {
        const std::string name = "r5-same-loop-on-two-pads-not-held-out (" + what + ")" + order;
        const Track x = side("rekordbox", xCues);
        const Track e = side("engine", eCues);
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.reason != SyncPlan::Reason::LoopsHeldOut && (!plan.needsChoice || (plan.offersA && plan.offersB)),
              name, "not held out, no answer taken away" + said(plan));
        settlesAfterEveryAnswer(x, e, engineIsA, name, 1);
        std::cout << name << " done\n";
    }
    // Round 6 (review 5, M2): loops of half and a quarter beat from one
    // start (at 128 BPM their ends are 117 ms apart) are two loops, to
    // stutter with. Seabass cannot tell them apart within half a beat, so
    // the track is still held out, but the text says why, names pads and
    // places, and gives no advice to delete either. Only loops within the
    // 60 ms of the last check's rule 3 are called the same loop.
    for (const auto &[what, xCues, eCues, says] :
         std::vector<std::tuple<std::string, std::vector<CuePoint>, std::vector<CuePoint>, std::string>>{
             {"on Engine",
              {hot(1, 10000.0), loop(5, 150000.0, 152000.0), memoryCue(180000.0)},
              {hot(1, 10000.0), loop(2, 120000.0, 120234.375), loop(3, 120000.0, 120117.1875)},
              "Engine DJ's loops on pads 2 (2:00.000 to 2:00.234) and 3 (2:00.000 to 2:00.117) are too close "
              "together for Seabass to tell apart, so it leaves the cues of this track alone"},
             {"in rekordbox",
              {hot(1, 10000.0), loop(2, 120000.0, 120234.375), loop(3, 120000.0, 120117.1875)},
              {hot(1, 10000.0), loop(5, 150000.0, 152000.0)},
              "rekordbox's loops on pads 2 (2:00.000 to 2:00.234) and 3 (2:00.000 to 2:00.117) are too close "
              "together for Seabass to tell apart, so it leaves the cues of this track alone"}}) {
        const std::string name = "r6-m2-loops-too-close-to-tell-apart (" + what + ")" + order;
        const SyncPlan plan = planOf(side("rekordbox", xCues), side("engine", eCues), engineIsA);
        check(plan.reason == SyncPlan::Reason::LoopsHeldOut && writesNothing(plan), name,
              "held out, nothing offered" + said(plan));
        check(plan.reasonText == says, name, "said as \"" + says + "\"" + said(plan));
        check(!contains(plan.reasonText, "elete") && !contains(plan.reasonText, "same loop"), name,
              "no advice to delete, not called the same loop" + said(plan));
        std::cout << name << " done\n";
    }
    // Round 7 (review 6, M1): one loop a side, half a beat on rekordbox's
    // pad 2 and a quarter beat on Engine's pad 3, from one start (ends
    // 117 ms apart at 128 BPM). rekordbox's answer would put both on
    // Engine: it is withheld as two loops too close together for Seabass
    // to tell apart, with pads and places, not as "the loop twice" with
    // advice to delete one, which would lose a loop the DJ made. (Sync
    // holds the track out only where both answers would; with one loop a
    // side Engine DJ's answer replaces rekordbox's loop, so the Export
    // page's test below reads the held-out text.)
    {
        const std::string name = "r7-m1-loops-too-close-withheld-answer (review 6's loops)" + order;
        const SyncPlan plan =
            planOf(side("rekordbox", {hot(1, 10000.0), loop(2, 120000.0, 120234.375), memoryCue(180000.0)}),
                   side("engine", {hot(1, 10000.0), loop(3, 120000.0, 120117.1875)}), engineIsA);
        const bool rekordboxOffered = engineIsA ? plan.offersB : plan.offersA;
        check(plan.needsChoice && !rekordboxOffered && (engineIsA ? plan.offersA : plan.offersB), name,
              "rekordbox's answer only is taken away" + said(plan));
        const std::string says = "rekordbox's cues are not offered here: Engine DJ's loops on pads 2 (2:00.000 to "
                                 "2:00.234) and 3 (2:00.000 to 2:00.117) would be too close together for Seabass to "
                                 "tell apart.";
        check(contains(plan.reasonText, says), name, "says \"" + says + "\"" + said(plan));
        check(!contains(plan.reasonText, "elete") && !contains(plan.reasonText, "twice"), name,
              "no advice to delete, not one loop twice" + said(plan));
        std::cout << name << " done\n";
    }
    {
        const std::string name = "r7-m1-loops-too-close-withheld-answer (loop 1 on Engine)" + order;
        const SyncPlan plan = planOf(side("rekordbox", {hot(1, 400.0), loop(2, 120000.0, 120234.375)}),
                                     side("engine", {loop(1, 120000.0, 120117.1875)}), engineIsA);
        const bool rekordboxOffered = engineIsA ? plan.offersB : plan.offersA;
        check(plan.needsChoice && !rekordboxOffered && (engineIsA ? plan.offersA : plan.offersB), name,
              "rekordbox's answer only is taken away" + said(plan));
        const std::string says = "rekordbox's cues are not offered here: Engine DJ's loops on pads 1 (2:00.000 to "
                                 "2:00.117) and 2 (2:00.000 to 2:00.234) would be too close together for Seabass to "
                                 "tell apart.";
        check(contains(plan.reasonText, says), name, "says \"" + says + "\"" + said(plan));
        check(!contains(plan.reasonText, "elete or move") && !contains(plan.reasonText, "twice"), name,
              "no advice to delete, not one loop twice" + said(plan));
        std::cout << name << " done\n";
    }
    // Round 6 (review 5, S3): Engine holds a hot cue and a loop on pad 1,
    // and rekordbox has no pad free to move the loop to. The question
    // names the loop as Engine DJ's, with its place, not as "the loop on
    // pad 1 in rekordbox": where rekordbox's pad 1 holds another loop,
    // that one is not it.
    for (const auto &[what, rekordboxLoop] : std::vector<std::pair<std::string, CuePoint>>{
             {"rekordbox holds that loop on pad 1", loop(1, 120000.0, 122000.0)},
             {"rekordbox holds another loop on pad 1", loop(1, 150000.0, 152000.0)}}) {
        const std::string name = "r6-s3-no-room-names-engine-djs-loop (" + what + ")" + order;
        std::vector<CuePoint> xCues{rekordboxLoop};
        std::vector<CuePoint> eCues{hot(1, 10000.0), loop(1, 120000.0, 122000.0)};
        for (int pad = 2; pad <= 8; ++pad) {
            xCues.push_back(hot(pad, pad * 5000.0 + 10000.0));
            eCues.push_back(hot(pad, pad * 5000.0 + 10000.0));
        }
        const SyncPlan plan = planOf(side("rekordbox", xCues), side("engine", eCues), engineIsA);
        check(plan.needsChoice && plan.reason == SyncPlan::Reason::LoopOnOtherPad, name, "a question" + said(plan));
        check(contains(plan.reasonText, "Engine DJ's hot cue (0:10.000) and loop (2:00.000 to 2:02.000) would share "
                                        "pad 1 in rekordbox, and a player shows only one"),
              name, "the loop named as Engine DJ's, with its place" + said(plan));
        check(!contains(plan.reasonText, "and the loop on pad"), name, "no \"and the loop on pad\"" + said(plan));
        std::cout << name << " done\n";
    }
    // 4 (review 4, S1): the last check holds out no ordinary track.
    // A hot loop and a memory loop with one start and two ends: Engine's
    // import keeps the hot one (one loop per start), so the memory loop
    // never arrives, and a new memory cue still goes over.
    {
        const std::string name = "r5-s1-hot-and-memory-loop-one-start" + order;
        const Track x = side("rekordbox", {hot(1, 10000.0), loop(2, 120000.0, 122000.0), memoryLoop(120000.0, 124000.0),
                                           memoryCue(180000.0)});
        const Track e = side("engine", {hot(1, 10000.0), loop(2, 120000.0, 122000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.reason != SyncPlan::Reason::LoopsHeldOut && !writesOntoE(plan, engineIsA).empty(), name,
              "not held out, the memory cue goes onto Engine" + said(plan));
        settlesAfterEveryAnswer(x, e, engineIsA, name, 1);
        std::cout << name << " done\n";
    }
    // An uncertain pad and four pads Engine's answer takes off rekordbox:
    // each is named, none hides behind "and 1 more".
    {
        const std::string name = "r5-s1-every-pad-that-goes-named" + order;
        const Track x = side("rekordbox", {hot(1, 10000.0), memoryCue(180000.0), hot(3, 30000.0), hot(4, 40000.0),
                                           hot(5, 50000.0), hot(6, 60000.0)});
        const Track e = side("engine", {hot(1, 10000.0), loop(1, 120000.0, 122000.0), hot(3, 180000.0),
                                        hot(4, 41000.0), hot(5, 51000.0), hot(6, 61000.0), hot(7, 70000.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.reason != SyncPlan::Reason::LoopsHeldOut && (!plan.needsChoice || (plan.offersA && plan.offersB)),
              name, "neither held out nor an answer taken away" + said(plan));
        check(!contains(plan.reasonText, " more go") && !contains(plan.reasonText, "more goes"), name,
              "no pad hides behind \"more\"" + said(plan));
        std::cout << name << " done\n";
    }
    // Two different hot cues 100 ms apart on two pads, one per side, at
    // 128 BPM (half a beat is 234 ms): two cues, not one twice.
    {
        const std::string name = "r5-s1-two-hot-cues-close-together" + order;
        const Track x = side("rekordbox", {hot(1, 10000.0), hot(3, 30000.0), memoryCue(180000.0)});
        const Track e = side("engine", {hot(1, 10000.0), loop(1, 120000.0, 122000.0), hot(2, 30100.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.reason != SyncPlan::Reason::LoopsHeldOut && (!plan.needsChoice || (plan.offersA && plan.offersB)),
              name, "neither held out nor an answer taken away" + said(plan));
        std::cout << name << " done\n";
    }
    // 5 (review 4, S3): an answer not offered says what it would do (a
    // loop twice, a loop moved, a loop lost) and how to get it back; the
    // question no longer says what that answer would take.
    for (const auto &[what, xCues, eCues, says] :
         std::vector<std::tuple<std::string, std::vector<CuePoint>, std::vector<CuePoint>, std::string>>{
             {"twice",
              {hot(1, 400.0), loop(2, 120000.0, 122000.0)},
              {loop(1, 120000.0, 122000.0)},
              "rekordbox's cues are not offered here: Engine DJ would get the loop at 2:00.000 twice. To use them, "
              "delete or move that loop in Browse Library, then Sync again."},
             {"moved",
              {hot(1, 10000.0), loop(2, 120000.0, 122000.0), loop(3, 150000.0, 152000.0)},
              {hot(3, 30000.0), loop(3, 120000.0, 122000.0)},
              "rekordbox's cues are not offered here: Engine DJ's loop 3 would move to pad 2. To use them, delete or "
              "move that loop in Browse Library, then Sync again."},
             {"lost",
              {loop(1, 120000.0, 122000.0)},
              {hot(1, 10000.0), loop(1, 150000.0, 152000.0), loop(2, 120000.0, 122000.0)},
              "rekordbox's cues are not offered here: Engine DJ's loop on pad 2 at 2:00.000 would go. To use them, "
              "delete or move that loop in Browse Library, then Sync again."},
             {"lost, no pad free",
              {loop(1, 120000.0, 122000.0), hot(3, 30000.0), hot(4, 40000.0), hot(5, 50000.0), hot(6, 60000.0),
               hot(7, 70000.0), hot(8, 80000.0)},
              {hot(1, 10000.0), loop(1, 150000.0, 152000.0), loop(2, 120000.0, 122000.0), hot(3, 30000.0),
               hot(4, 40000.0), hot(5, 50000.0), hot(6, 60000.0), hot(7, 70000.0), hot(8, 80000.0)},
              "Engine DJ's cues put the hot cue there and take the loop off rekordbox, so it stays on Engine DJ only. "
              "Or clear a pad in Browse Library, then Sync again. rekordbox's cues are not offered here: Engine DJ's "
              "loop on pad 2 at 2:00.000 would go. To use them, delete or move that loop in Browse Library, then Sync "
              "again."}}) {
        const std::string name = "r5-s3-withheld-answer-says-why (" + what + ")" + order;
        const SyncPlan plan = planOf(side("rekordbox", xCues), side("engine", eCues), engineIsA);
        const bool rekordboxOffered = engineIsA ? plan.offersB : plan.offersA;
        check(plan.needsChoice && !rekordboxOffered && (engineIsA ? plan.offersA : plan.offersB), name,
              "rekordbox's answer only is taken away" + said(plan));
        check(contains(plan.reasonText, says), name, "says \"" + says + "\"" + said(plan));
        check(!contains(plan.reasonText, "If rekordbox wins") && !contains(plan.reasonText, "without losing a loop")
                  && !contains(plan.reasonText, "rekordbox's cues put") && !contains(plan.reasonText, "rekordbox's cues take"),
              name, "says nothing of what the answer not offered would take" + said(plan));
        std::cout << name << " done\n";
    }
    // Both sides hold the same: nothing to do, so no row at all.
    {
        const std::string name = "r5-same-loop-on-two-pads-agreeing-is-quiet" + order;
        const std::vector<CuePoint> cues{loop(2, 120000.0, 122000.0), loop(5, 120000.0, 122000.0)};
        const SyncPlan plan = planOf(side("rekordbox", cues), side("engine", cues), engineIsA);
        check(quiet(plan), name, "quiet" + said(plan));
        std::cout << name << " done\n";
    }
}

// Round 5, M1 and S2 of review 4: the last check itself, on writes made by
// hand, so it is tested without the planner that it checks.
// Round 4 of the review, N1 and S3: each finding of the last check reads
// as what it is: a loop lost, a loop twice, a loop or hot cue moved.
void runLastCheckSays()
{
    Track r;
    r.format = "rekordbox";
    Track e;
    e.format = "engine";
    const std::vector<std::tuple<std::string, std::string, bool, std::string>> cases{
        {"twice", "3: the loop at 2:00.000 would be there 2 times", true,
         "Engine DJ would get the loop at 2:00.000 twice. To use them, delete or move that loop in Browse Library, "
         "then Sync again."},
        {"lost", "4: the loop on pad 2 at 2:00.000 would go unsaid", true,
         "Engine DJ's loop on pad 2 at 2:00.000 would go. To use them, delete or move that loop in Browse Library, "
         "then Sync again."},
        {"moved", "6: Engine's loop 3 would become pad 2", true,
         "Engine DJ's loop 3 would move to pad 2. To use them, delete or move that loop in Browse Library, then "
         "Sync again."},
        {"hot cue moved", "6: Engine's hot cue 3 would become pad 2", true,
         "Engine DJ's hot cue 3 would move to pad 2. To use them, delete or move that hot cue in Browse Library, "
         "then Sync again."},
        {"pair", "1: pad 4 would hold a hot cue and a loop", false,
         "rekordbox's pad 4 would hold a hot cue and a loop. To use them, delete or move that hot cue or that loop "
         "in rekordbox, export the track again, then Sync again."},
        {"lost on rekordbox", "4: the cue on pad 5 at 0:50.000 would go unsaid", false,
         "rekordbox's cue on pad 5 at 0:50.000 would go. To use them, delete or move that cue in rekordbox, export "
         "the track again, then Sync again."},
    };
    for (const auto &[name, problem, ontoEngine, says] : cases) {
        const std::string got = ontoEngine ? lastCheckSays(problem, r, e) : lastCheckSays(problem, e, r);
        check(got == says, "last-check-says (" + name + ")", "\"" + says + "\", got \"" + got + "\"");
    }
}

void runLastCheckRules()
{
    const double tol = 234.0;  // half a beat at 128 BPM
    const auto problem = [&](const Track &source, const Track &target, const std::vector<CuePoint> &written,
                             const std::string &text) {
        return lastCheckProblem(source, target, written, text, {}, false, tol, tol);
    };
    const auto asked = [&](const Track &source, const Track &target, const std::vector<CuePoint> &written,
                           const std::string &text) {
        return lastCheckProblem(source, target, written, text, {}, true, tol, tol);
    };
    const auto expectFails = [](const std::string &name, const std::string &why, const std::string &rule) {
        check(why.rfind(rule, 0) == 0, name, "fails rule " + rule + ", got \"" + why + "\"");
    };
    const auto expectPasses = [](const std::string &name, const std::string &why) {
        check(why.empty(), name, "passes, got \"" + why + "\"");
    };
    // M1: a write onto Engine keeps loop 1 at L and drops loop 4 at L. That
    // something is still at L is not enough: one for one, per kind.
    {
        const Track r = side("rekordbox", {hot(1, 10000.0), hot(2, 20000.0), memoryLoop(120000.0, 122000.0),
                                           memoryCue(180000.0)});
        const Track e = side("engine", {hot(1, 10000.0), loop(1, 120000.0, 122000.0), hot(2, 20000.0),
                                        loop(4, 120000.0, 122000.0)});
        const std::vector<CuePoint> written{hot(1, 10000.0), loop(1, 120000.0, 122000.0), hot(2, 20000.0),
                                            hot(3, 180000.0)};
        expectFails("r5-check-m1-one-for-one", problem(r, e, written, ""), "4:");
        expectPasses("r5-check-m1-one-for-one, pad 4 named",
                     problem(r, e, written, "Engine DJ's loop on pad 4 goes"));
    }
    // #516: pad 4 holds a different loop on each side. "Pad 4" does not say
    // which loop is lost: only its place does.
    {
        const Track e = side("engine", {hot(4, 89975.0), loop(4, 45414.0, 47381.0)});
        const Track r = side("rekordbox", {loop(4, 90000.0, 94000.0)});
        const std::vector<CuePoint> ontoR{hot(4, 89975.0), loop(1, 45414.0, 47381.0)};
        expectFails("r5-check-516-pad-name-is-not-the-loop", asked(e, r, ontoR, "Pad 4: Engine DJ 1:29.975"), "4:");
        expectPasses("r5-check-516-loop-named-by-place",
                     asked(e, r, ontoR, "Pad 4: Engine DJ 1:29.975, rekordbox loop (1:30.000 to 1:34.000)"));
        // The source's own label names its own loop, not the target's loss.
        const std::vector<CuePoint> ontoE{loop(4, 90000.0, 94000.0)};
        expectFails("r5-check-516-source-label-is-not-a-loss-said",
                    asked(r, e, ontoE, "Pad 4: rekordbox loop (1:30.000 to 1:34.000), Engine DJ 1:29.975"), "4:");
        expectPasses("r5-check-516-target-loop-named-by-place",
                     asked(r, e, ontoE,
                             "Pad 4: rekordbox loop (1:30.000 to 1:34.000), Engine DJ 1:29.975, loop (0:45.414 to 0:47.381)"));
    }
    // #516 round 2: an Export row names the loop it changed by the record's
    // place, which Engine's own may be 1 ms off. The row says "pad 4", and
    // on the merge (no question) "pad 4" says which loop goes.
    {
        const Track r = side("rekordbox", {loop(4, 90000.0, 94000.0)});
        const Track e = side("engine", {loop(4, 45414.0, 47381.0)});
        const std::vector<CuePoint> ontoE{loop(4, 90000.0, 94000.0)};
        expectPasses("r5-check-516-export-row-record-1-ms-off",
                     problem(r, e, ontoE, "rekordbox set pad 4 to loop (1:30.000 to 1:34.000) (was loop 0:45.413)"));
    }
    // S2: a hot cue of rekordbox's replaced by a memory cue at its place is
    // gone as a hot cue.
    {
        const Track e = side("engine", {loop(1, 50000.0, 52000.0), hot(2, 180000.0)});
        const Track r = side("rekordbox", {loop(1, 50000.0, 52000.0), hot(3, 180000.0)});
        expectFails("r5-check-hot-cue-is-no-memory-cue",
                    problem(e, r, {loop(1, 50000.0, 52000.0), memoryCue(180000.0)}, ""), "4:");
    }
    // S2: rekordbox holds a loop as a hot loop and as a memory loop: Engine
    // holds it once (its import gives the memory loop no second slot).
    {
        const Track r = side("rekordbox", {loop(2, 120000.0, 122000.0), memoryLoop(120000.0, 122000.0)});
        const Track e = side("engine", {hot(1, 10000.0), loop(1, 150000.0, 152000.0)});
        expectFails("r5-check-hot-and-memory-loop-once-on-engine",
                    problem(r, e, {loop(2, 120000.0, 122000.0), loop(5, 120000.0, 122000.0)},
                            "Engine DJ's hot cue 1 at 0:10.000 and loop 1 (2:30.000 to 2:32.000) go"),
                    "3:");
    }
    // S2: a hot cue that changes pad in rekordbox, unsaid.
    {
        const Track e = side("engine", {loop(1, 50000.0, 52000.0), hot(5, 30000.0)});
        const Track r = side("rekordbox", {loop(1, 50000.0, 52000.0), hot(3, 30000.0)});
        expectFails("r5-check-pad-move-on-rekordbox", problem(e, r, {loop(1, 50000.0, 52000.0), hot(5, 30000.0)}, ""),
                    "4:");
        expectPasses("r5-check-pad-move-on-rekordbox, said",
                     problem(e, r, {loop(1, 50000.0, 52000.0), hot(5, 30000.0)}, "Pad 3: rekordbox 0:30.000, Engine DJ empty"));
    }
    // S2: a place is named only as itself, not inside another ("0:10.000"
    // in "10:10.000").
    {
        const Track e = side("engine", {loop(1, 50000.0, 52000.0)});
        const Track r = side("rekordbox", {loop(1, 50000.0, 52000.0), memoryCue(10000.0)});
        expectFails("r5-check-place-inside-another", problem(e, r, {loop(1, 50000.0, 52000.0)}, "the cue at 10:10.000 goes"),
                    "4:");
    }
    // Round 6 (review 5, S1): rule 3 compares loops at the pair's
    // tolerance, as the hold-out before planning does. rekordbox's loop 2
    // at 2:00.000 written beside Engine's loop 4 at 2:00.100 is that loop
    // twice on Engine, and Engine's beside rekordbox's twice on rekordbox;
    // two hot cues 100 ms apart stay two cues (60 ms, review 4's S1).
    {
        const Track r = side("rekordbox", {hot(1, 10000.0), loop(2, 120000.0, 122000.0)});
        const Track e = side("engine", {hot(1, 10000.0), loop(4, 120100.0, 122100.0)});
        expectFails("r6-check-s1-loops-100-ms-apart-onto-engine",
                    problem(r, e, {hot(1, 10000.0), loop(2, 120000.0, 122000.0), loop(4, 120100.0, 122100.0)}, ""),
                    "3:");
        expectFails("r6-check-s1-loops-100-ms-apart-onto-rekordbox",
                    problem(e, r, {hot(1, 10000.0), loop(2, 120000.0, 122000.0), loop(4, 120100.0, 122100.0)}, ""),
                    "3:");
        // Round 7 (review 6, M1): two loops 100 ms apart are two loops,
        // not one twice: the text names both, pads and places, and gives
        // no advice to delete or move either. Within 60 ms it stays one
        // loop twice, with the advice.
        for (const auto &[name, ontoEngine, says] : std::vector<std::tuple<std::string, bool, std::string>>{
                 {"onto Engine", true,
                  "Engine DJ's loops on pads 2 (2:00.000 to 2:02.000) and 4 (2:00.100 to 2:02.100) would be too close "
                  "together for Seabass to tell apart."},
                 {"onto rekordbox", false,
                  "rekordbox's loops on pads 2 (2:00.000 to 2:02.000) and 4 (2:00.100 to 2:02.100) would be too close "
                  "together for Seabass to tell apart."}}) {
            const std::vector<CuePoint> written{hot(1, 10000.0), loop(2, 120000.0, 122000.0), loop(4, 120100.0, 122100.0)};
            const std::string why = ontoEngine ? problem(r, e, written, "") : problem(e, r, written, "");
            const std::string got = ontoEngine ? lastCheckSays(why, r, e) : lastCheckSays(why, e, r);
            check(got == says, "r7-check-m1-loops-100-ms-apart-too-close (" + name + ")",
                  "\"" + says + "\", got \"" + got + "\" (" + why + ")");
        }
        {
            const Track e20 = side("engine", {hot(1, 10000.0), loop(4, 120020.0, 122010.0)});
            const std::string why =
                problem(r, e20, {hot(1, 10000.0), loop(2, 120000.0, 122000.0), loop(4, 120020.0, 122010.0)}, "");
            const std::string says = "Engine DJ would get the loop at 2:00.000 twice. To use them, delete or move that "
                                     "loop in Browse Library, then Sync again.";
            const std::string got = lastCheckSays(why, r, e20);
            check(got == says, "r7-check-m1-loops-20-ms-apart-twice", "\"" + says + "\", got \"" + got + "\"");
        }
        const Track rh = side("rekordbox", {hot(1, 10000.0), hot(3, 30000.0)});
        const Track eh = side("engine", {hot(1, 10000.0), loop(1, 120000.0, 122000.0), hot(2, 30100.0)});
        expectPasses("r6-check-s1-hot-cues-100-ms-apart-stay-two",
                     problem(rh, eh, {hot(1, 10000.0), loop(1, 120000.0, 122000.0), hot(2, 30100.0), hot(3, 30000.0)},
                             ""));
    }
    std::cout << "r5-last-check-rules done\n";
}

// #516: a loop and a hot cue on one pad. Only the texts changed: the
// writes of each answer are asserted entry by entry against what they were.
bool sameWrites(const std::vector<CuePoint> &got, const std::vector<CuePoint> &want)
{
    if (got.size() != want.size()) {
        return false;
    }
    for (std::size_t i = 0; i < got.size(); ++i) {
        const CuePoint &g = got[i];
        const CuePoint &w = want[i];
        if (g.kind != w.kind || g.hotCueNumber != w.hotCueNumber || g.isLoop != w.isLoop || g.positionMs != w.positionMs
            || (g.isLoop && g.loopEndMs != w.loopEndMs)) {
            return false;
        }
    }
    return true;
}

void runBothLoops516(bool engineIsA, const std::string &order)
{
    const std::string both = "On pad 4, each side's cues take the other's loop off.";
    const std::string moved = "If Engine DJ wins, its loop goes onto pad 1 in rekordbox, as pad 4 gets Engine DJ's hot cue.";
    const std::string firstSentence = engineIsA
        ? "Pad 4: Engine DJ 1:29.975 and loop (0:45.414 to 0:47.381), rekordbox loop (1:30.000 to 1:34.000)."
        : "Pad 4: rekordbox loop (1:30.000 to 1:34.000), Engine DJ 1:29.975 and loop (0:45.414 to 0:47.381).";
    // The real case: one free pad.
    {
        const std::string name = "516-real-case" + order;
        const Track x = side("rekordbox", {loop(4, 90000.0, 94000.0)});
        const Track e = side("engine", {hot(4, 89975.0), loop(4, 45414.0, 47381.0)});
        const SyncPlan plan = planOf(x, e, engineIsA);
        check(plan.reasonText == firstSentence + " " + both + " " + moved,
              name, "the question names both loops, the move and where it lands" + said(plan));
        check(plan.needsChoice && plan.direction == SyncPlan::Direction::None && plan.cuesToApply.empty()
                  && plan.padNote.empty(),
              name, "still a choice, nothing applied" + said(plan));
        const std::vector<CuePoint> rekordboxWins{loop(4, 90000.0, 94000.0)};
        const std::vector<CuePoint> engineWins{hot(4, 89975.0), loop(1, 45414.0, 47381.0)};
        check(sameWrites(engineIsA ? plan.cuesIfBWins : plan.cuesIfAWins, rekordboxWins), name,
              "rekordbox wins writes what it did" + said(plan));
        check(sameWrites(engineIsA ? plan.cuesIfAWins : plan.cuesIfBWins, engineWins), name,
              "Engine DJ wins writes what it did" + said(plan));
    }
    // No free pad, and another loop on pad 1.
    {
        const std::string name = "516-no-free-pad" + order;
        std::vector<CuePoint> xc{loop(4, 90000.0, 94000.0)};
        std::vector<CuePoint> ec{hot(4, 89975.0), loop(4, 45414.0, 47381.0)};
        for (const int pad : {2, 3, 5, 6, 7, 8}) {
            xc.push_back(hot(pad, 1000.0 * pad));
            ec.push_back(hot(pad, 1000.0 * pad));
        }
        xc.push_back(loop(1, 150000.0, 152000.0));
        const SyncPlan plan = planOf(side("rekordbox", xc), side("engine", ec), engineIsA);
        check(contains(plan.reasonText, firstSentence)
                  && plan.reasonText.size() > both.size()
                  && plan.reasonText.compare(plan.reasonText.size() - both.size(), std::string::npos, both) == 0
                  && !contains(plan.reasonText, "If Engine DJ wins, its loop"),
              name, "names both loops, nothing renumbered" + said(plan));
        std::vector<CuePoint> rekordboxWins{loop(4, 90000.0, 94000.0)};
        std::vector<CuePoint> engineWins{hot(4, 89975.0)};
        for (const int pad : {2, 3, 5, 6, 7, 8}) {
            rekordboxWins.push_back(hot(pad, 1000.0 * pad));
            engineWins.push_back(hot(pad, 1000.0 * pad));
        }
        rekordboxWins.push_back(loop(1, 150000.0, 152000.0));
        check(plan.needsChoice && plan.cuesToApply.empty(), name, "a choice" + said(plan));
        check(sameWrites(engineIsA ? plan.cuesIfBWins : plan.cuesIfAWins, rekordboxWins), name,
              "rekordbox wins writes what it did" + said(plan));
        check(sameWrites(engineIsA ? plan.cuesIfAWins : plan.cuesIfBWins, engineWins), name,
              "Engine DJ wins writes what it did" + said(plan));
    }
    // Two pads whose loops end differently: both answers pass the last check
    // and the track is not held out ("Pad 2 loop ends differ ..., and 1 more
    // pad differs").
    {
        const std::string name = "516-two-pads-ends-differ" + order;
        const SyncPlan plan = planOf(side("rekordbox", {loop(2, 15000.0, 23265.0), loop(4, 50000.0, 52000.0)}),
                                     side("engine", {loop(2, 15000.0, 24000.0), loop(4, 50000.0, 53000.0)}), engineIsA);
        check(plan.offersA && plan.offersB && plan.lastCheck.empty(), name,
              "both answers stay offered, got lastCheck \"" + plan.lastCheck + "\"" + said(plan));
        check(plan.reason != SyncPlan::Reason::LoopsHeldOut, name, "not held out" + said(plan));
        // Pad 2 is named in the text; pad 4 is not, so only pad 4 gets the sentence.
        check(contains(plan.reasonText, "On pad 4, each side's cues take the other's loop off.")
                  && !contains(plan.reasonText, "On pad 2,"),
              name, "the unnamed pad says it once" + said(plan));
    }
    // A pad whose loops differ only in their end keeps its own text.
    {
        const std::string name = "516-ends-differ-unchanged" + order;
        const SyncPlan plan = planOf(side("rekordbox", {loop(2, 15000.0, 23265.0)}),
                                     side("engine", {loop(2, 15000.0, 24000.0)}), engineIsA);
        check(!contains(plan.reasonText, "each side's cues take the other's loop off"), name,
              "pad 2 is already named, no repeating sentence" + said(plan));
    }
    std::cout << "516-both-loops" << order << " done\n";
}

void run()
{
    runLastCheckRules();
    runLastCheckSays();
    for (const bool engineIsA : {false, true}) {
        const std::string order = engineIsA ? " [Engine as A]" : " [Engine as B]";
        runReview2(engineIsA, order);
        runReview3(engineIsA, order);
        runReview4(engineIsA, order);
        runReview5(engineIsA, order);
        runBothLoops516(engineIsA, order);

        // 1. displaced-loop-same: Engine's loop 1 is rekordbox's loop 3, at
        // the same place: agreement, nothing written. Colour never decides.
        {
            const std::string name = "displaced-loop-same" + order;
            const Track x = side("rekordbox", {hot(1, 1000.0), loop(3, 2268.0, 2721.0)});
            const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
            const SyncPlan plan = planOf(x, e, engineIsA);
            check(plan.kind == SyncPlan::Kind::AlreadyConsistent && quiet(plan), name, "consistent" + said(plan));

            Track coloured = e;
            coloured.cues[1].color = "#FF0000";
            Track xColoured = x;
            xColoured.cues[1].color = "#00FF00";
            const SyncPlan colour = planOf(xColoured, coloured, engineIsA);
            check(colour.kind == SyncPlan::Kind::AlreadyConsistent && quiet(colour), name + " colour",
                  "colour decides nothing" + said(colour));

            // 600 ms off at the end or the start: not the same place, so a
            // loop that may have changed place, never written over unasked.
            Track endOff = e;
            endOff.cues[1].loopEndMs = 3321.0;
            const SyncPlan endPlan = planOf(x, endOff, engineIsA);
            check(endPlan.needsChoice && endPlan.reason == SyncPlan::Reason::LoopOnOtherPad, name + " end off",
                  "a choice" + said(endPlan));
            check(contains(endPlan.reasonText, "0:02.721") && contains(endPlan.reasonText, "0:03.321")
                      && contains(endPlan.reasonText, "pad 3"),
                  name + " end off", "both ends and pad 3 named" + said(endPlan));
            Track startOff = e;
            startOff.cues[1].positionMs = 2868.0;
            startOff.cues[1].loopEndMs = 3321.0;
            const SyncPlan startPlan = planOf(x, startOff, engineIsA);
            check(startPlan.needsChoice && startPlan.reason == SyncPlan::Reason::LoopOnOtherPad, name + " start off",
                  "a choice" + said(startPlan));
            check(contains(startPlan.reasonText, "0:02.268") && contains(startPlan.reasonText, "0:02.868"),
                  name + " start off", "both places named" + said(startPlan));
            std::cout << name << " done\n";
        }

        // 2. displaced-loop-two-candidates: the loop on rekordbox pads 3
        // and 6, at the place of Engine's loop 1. Which one is Engine's
        // nothing tells: since round 5 such a track is held out and said,
        // also where one of the two is a little nearer.
        {
            const std::string name = "displaced-loop-two-candidates" + order;
            const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
            for (const double three : {2268.0, 2368.0}) {
                const Track x = side("rekordbox", {hot(1, 1000.0), loop(3, three, 2721.0), loop(6, 2268.0, 2721.0)});
                const SyncPlan plan = planOf(x, e, engineIsA);
                check(plan.reason == SyncPlan::Reason::LoopsHeldOut && writesNothing(plan), name,
                      "held out, nothing offered" + said(plan));
                // Round 6 (review 5, M2): 100 ms apart, they are two loops
                // too close together to tell apart, not the same loop.
                const std::string says = three == 2268.0
                    ? std::string("rekordbox has the same loop on pads 3 and 6")
                    : std::string("rekordbox's loops on pads 3 (0:02.368 to 0:02.721) and 6 (0:02.268 to 0:02.721) are "
                                  "too close together for Seabass to tell apart, so it leaves the cues of this track "
                                  "alone");
                check(contains(plan.reasonText, says), name, "says \"" + says + "\"" + said(plan));
            }
            std::cout << name << " done\n";
        }

        // 3. engine-loop-onto-hot-pad: rekordbox's pad 1 holds a hot cue, so
        // Engine's loop 1 goes onto pad 3 (pad 2 taken in Engine, pad 4 by
        // rekordbox's loop), never onto pad 1, and the row says so.
        {
            const std::string name = "engine-loop-onto-hot-pad" + order;
            const Track x = side("rekordbox", {hot(1, 1000.0), loop(4, 3352.0, 5007.0)});
            const Track e = side("engine", {hot(1, 1000.0), hot(2, 1500.0), hot(5, 9000.0), loop(1, 2268.0, 2721.0),
                                            loop(4, 3352.0, 5007.0)});
            const SyncPlan plan = planOf(x, e, engineIsA);
            check(!plan.needsChoice && plan.direction == toX(engineIsA), name, "a write onto rekordbox" + said(plan));
            check(hasLoop(plan.cuesToApply, 3, 2268.0, 2721.0) && !loopOnPad(plan.cuesToApply, 1)
                      && !anyPair(plan.cuesToApply),
                  name, "loop on pad 3, none on pad 1");
            check(contains(plan.padNote, "Pad 1 loop goes onto pad 3 in rekordbox: pad 1 holds a hot cue there."), name,
                  "the row's line" + said(plan));
            Track after = x;
            after.cues = plan.cuesToApply;
            const SyncPlan again = planOf(after, e, engineIsA);
            check(quiet(again), name + " again", "planning again plans nothing" + said(again));
            std::cout << name << " done\n";
        }

        // 4. engine-loop-no-free-pad: every pad holds a hot cue: the loop
        // is left out, said, and never made a pair.
        {
            const std::string name = "engine-loop-no-free-pad" + order;
            std::vector<CuePoint> pads;
            for (int pad = 1; pad <= 8; ++pad) {
                pads.push_back(hot(pad, pad * 1000.0));
            }
            const Track x = side("rekordbox", pads);
            std::vector<CuePoint> engine = pads;
            engine.push_back(loop(1, 20000.0, 22000.0));
            const Track e = side("engine", engine);
            const SyncPlan plan = planOf(x, e, engineIsA);
            check(plan.engineLoopsLeftOut.size() == 1 && !plan.engineLoopsLeftOut.empty()
                      && plan.engineLoopsLeftOut.front().positionMs == 20000.0,
                  name, "the loop is left out" + said(plan));
            check(contains(plan.padNote, "was not copied") && contains(plan.padNote, "Sync again"), name,
                  "the left-out line says what to clear" + said(plan));
            check(quiet(plan), name, "nothing else to write" + said(plan));
            for (const auto *list : {&plan.cuesToApply, &plan.cuesIfAWins, &plan.cuesIfBWins}) {
                check(!anyPair(*list), name, "no pair in any write");
            }
            std::cout << name << " done\n";
        }

        // Trap 1: the left-out loop is missing from what is compared, but a
        // write onto Engine must not read that as deleted: whichever side
        // wins, Engine keeps its loop 1.
        {
            const std::string name = "left-out-loop-stays-on-engine" + order;
            std::vector<CuePoint> pads;
            for (int pad = 1; pad <= 8; ++pad) {
                pads.push_back(hot(pad, pad * 1000.0));
            }
            std::vector<CuePoint> rekordbox = pads;
            rekordbox[1].positionMs = 2600.0;  // pad 2 differs: a choice
            std::vector<CuePoint> engine = pads;
            engine.push_back(loop(1, 20000.0, 22000.0));
            const SyncPlan choice = planOf(side("rekordbox", rekordbox), side("engine", engine), engineIsA);
            check(choice.needsChoice, name, "pad 2 asks" + said(choice));
            check(hasLoop(ontoE(choice, engineIsA), 1, 20000.0, 22000.0), name,
                  "rekordbox's answer keeps Engine's loop 1");
            check(!anyPair(ontoX(choice, engineIsA)), name, "Engine's answer makes no pair");
            // Only a memory cue Engine lacks: written onto Engine unasked,
            // on Engine's free pad 8 (rekordbox's pad 8 is held by a row of
            // OneLibrary's cue table, so the loop has no pad there still).
            std::vector<CuePoint> withMemory(pads.begin(), pads.begin() + 7);
            CuePoint memory;
            memory.kind = CuePoint::Kind::Memory;
            memory.positionMs = 30000.0;
            withMemory.push_back(memory);
            Track sevenPads = side("rekordbox", withMemory);
            sevenPads.padsTakenElsewhere = {8};
            std::vector<CuePoint> engineSeven(pads.begin(), pads.begin() + 7);
            engineSeven.push_back(loop(1, 20000.0, 22000.0));
            const SyncPlan write = planOf(sevenPads, side("engine", engineSeven), engineIsA);
            check(write.direction == toE(engineIsA), name, "a write onto Engine" + said(write));
            check(hasLoop(write.cuesToApply, 1, 20000.0, 22000.0), name, "the write onto Engine keeps loop 1");
            std::cout << name << " done\n";
        }

        // Trap 2: several Engine loops at once each get their own pad, none
        // on one another library or an earlier loop of the pass took.
        {
            const std::string name = "several-loops-each-their-own-pad" + order;
            Track x = side("rekordbox", {hot(1, 1000.0), hot(2, 2000.0), hot(3, 3000.0)});
            x.padsTakenElsewhere = {5};
            const Track e = side("engine", {hot(1, 1000.0), hot(2, 2000.0), hot(3, 3000.0), loop(1, 20000.0, 21000.0),
                                            loop(2, 30000.0, 31000.0), loop(3, 40000.0, 41000.0)});
            const SyncPlan plan = planOf(x, e, engineIsA);
            check(plan.direction == toX(engineIsA), name, "a write onto rekordbox" + said(plan));
            check(hasLoop(plan.cuesToApply, 4, 20000.0, 21000.0) && hasLoop(plan.cuesToApply, 6, 30000.0, 31000.0)
                      && hasLoop(plan.cuesToApply, 7, 40000.0, 41000.0),
                  name, "loops on pads 4, 6 and 7");
            check(!anyPair(plan.cuesToApply) && !loopOnPad(plan.cuesToApply, 5), name, "no pair, nothing on pad 5");
            Track after = x;
            after.cues = plan.cuesToApply;
            const SyncPlan again = planOf(after, e, engineIsA);
            check(quiet(again), name + " again", "planning again plans nothing" + said(again));
            std::cout << name << " done\n";
        }

        // 5. table-row-counts: a row of OneLibrary's cue table on pad 3 that
        // the files lack keeps pad 3 from being free.
        {
            const std::string name = "table-row-counts" + order;
            Track x = side("rekordbox", {hot(1, 1000.0), loop(4, 3352.0, 5007.0)});
            x.padsTakenElsewhere = {3};
            const Track e = side("engine", {hot(1, 1000.0), hot(2, 1500.0), hot(5, 9000.0), loop(1, 2268.0, 2721.0),
                                            loop(4, 3352.0, 5007.0)});
            const SyncPlan plan = planOf(x, e, engineIsA);
            check(hasLoop(plan.cuesToApply, 6, 2268.0, 2721.0) && !loopOnPad(plan.cuesToApply, 3), name,
                  "the loop goes to pad 6" + said(plan));
            std::cout << name << " done\n";
        }

        // 6. existing-pair-left-alone: rekordbox's pad 1 holds the hot cue
        // and the loop Engine holds on 1: nothing written, the pair counted.
        {
            const std::string name = "existing-pair-left-alone" + order;
            const Track x = side("rekordbox", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
            const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
            const SyncPlan plan = planOf(x, e, engineIsA);
            check(plan.kind == SyncPlan::Kind::AlreadyConsistent && quiet(plan), name, "consistent" + said(plan));
            check(plan.padPairs == 1, name, "the pair counted (" + std::to_string(plan.padPairs) + ")");
            std::cout << name << " done\n";
        }

        // Case a and the integrator's counter-case have one shape: Engine's
        // loop 1 at 0:20.000, rekordbox's loop 3 at 0:05.100. A changed
        // loop or two loops: asked, three ways out, none preset.
        for (const char *what : {"displaced-loop-changed-on-engine", "unrelated-loops-on-both-sides"}) {
            const std::string name = what + order;
            Track x = side("rekordbox", {hot(1, 1000.0), loop(3, 5100.0, 9000.0)});
            Track e = side("engine", {hot(1, 1000.0), loop(1, 20000.0, 22000.0)});
            x.cues[1].comment = "Break";
            e.cues[1].comment = "Drop";
            for (int round = 0; round < 2; ++round) {
                const std::string at = name + " round " + std::to_string(round + 1);
                const double start = round == 0 ? 20000.0 : 30000.0;
                e.cues[1].positionMs = start;
                e.cues[1].loopEndMs = start + 2000.0;
                const SyncPlan plan = planOf(x, e, engineIsA);
                check(plan.needsChoice && plan.reason == SyncPlan::Reason::LoopOnOtherPad, at, "a choice" + said(plan));
                check(contains(plan.reasonText, "pad 3") && contains(plan.reasonText, "0:05.100")
                          && contains(plan.reasonText, "0:09.000") && contains(plan.reasonText, formatCuePosition(start))
                          && contains(plan.reasonText, formatCuePosition(start + 2000.0)),
                      at, "both places named" + said(plan));
                // Replace in rekordbox: one loop, on pad 3, at Engine's place.
                const std::vector<CuePoint> &replaceX = ontoX(plan, engineIsA);
                check(loopsOf(replaceX).size() == 1 && hasLoop(replaceX, 3, start, start + 2000.0), at,
                      "Engine's answer: one loop, on pad 3, at the new place");
                const auto nameOf = [&](const std::vector<CuePoint> &cues) {
                    const std::vector<CuePoint> loops = loopsOf(cues);
                    return loops.empty() ? std::string() : loops.front().comment;
                };
                check(nameOf(replaceX) == "Drop" && nameOf(ontoE(plan, engineIsA)) == "Break", at,
                      "the side picked brings its name (#549): " + nameOf(replaceX) + ", " + nameOf(ontoE(plan, engineIsA)));
                check(cueOnPad(replaceX, 1), at, "Engine's answer keeps rekordbox's hot cue 1");
                // Replace on Engine: Engine's loop 1 at the pad 3 loop's place.
                const std::vector<CuePoint> &replaceE = ontoE(plan, engineIsA);
                check(loopsOf(replaceE).size() == 1 && hasLoop(replaceE, 1, 5100.0, 9000.0), at,
                      "rekordbox's answer: Engine's loop 1 at the pad 3 loop's place, not on 3");
                // Keep both: onto Engine, both loops, each once.
                check(plan.keepBothDirection == toE(engineIsA), at, "keep both writes Engine");
                check(loopsOf(plan.cuesIfKeepBoth).size() == 2 && hasLoop(plan.cuesIfKeepBoth, 1, start, start + 2000.0)
                          && hasLoop(plan.cuesIfKeepBoth, 3, 5100.0, 9000.0),
                      at, "keep both: Engine keeps loop 1 and gets loop 3");
                check(!plan.choiceLabelA.empty() && !plan.choiceLabelB.empty() && !plan.keepBothLabel.empty(), at,
                      "every way out has its button");
                // Replace in rekordbox, then plan again: nothing.
                Track afterX = x;
                afterX.cues = replaceX;
                const SyncPlan againX = planOf(afterX, e, engineIsA);
                check(quiet(againX), at + " after Engine's answer", "nothing planned" + said(againX));
                // Replace on Engine, then plan again: nothing.
                Track afterE = e;
                afterE.cues = replaceE;
                const SyncPlan againE = planOf(x, afterE, engineIsA);
                check(quiet(againE), at + " after rekordbox's answer", "nothing planned" + said(againE));
                // Keep both, then plan again: no partner question; Engine's
                // loop goes onto the first free pad, 2, and pad 3 stays.
                Track kept = e;
                kept.cues = plan.cuesIfKeepBoth;
                const SyncPlan next = planOf(x, kept, engineIsA);
                check(next.reason != SyncPlan::Reason::LoopOnOtherPad && !next.needsChoice
                          && next.direction == toX(engineIsA),
                      at + " after keep both", "a write onto rekordbox, no question" + said(next));
                check(hasLoop(next.cuesToApply, 2, start, start + 2000.0) && hasLoop(next.cuesToApply, 3, 5100.0, 9000.0)
                          && loopsOf(next.cuesToApply).size() == 2,
                      at + " after keep both", "the new loop on pad 2, the pad 3 loop stays");
                Track settled = x;
                settled.cues = next.cuesToApply;
                const SyncPlan last = planOf(settled, kept, engineIsA);
                check(quiet(last), at + " after keep both", "settled" + said(last));
            }
            std::cout << name << " done\n";
        }

        // No free pad for keeping both: the third way out keeps the pad 3
        // loop, and the line says what to clear.
        {
            const std::string name = "partner-no-free-pad" + order;
            std::vector<CuePoint> rekordbox = {hot(1, 1000.0), hot(2, 2000.0), loop(3, 5100.0, 9000.0)};
            for (int pad = 4; pad <= 8; ++pad) {
                rekordbox.push_back(hot(pad, pad * 1000.0));
            }
            std::vector<CuePoint> engine = rekordbox;
            engine.erase(engine.begin() + 2);
            engine.push_back(loop(1, 20000.0, 22000.0));
            const SyncPlan plan = planOf(side("rekordbox", rekordbox), side("engine", engine), engineIsA);
            check(plan.needsChoice && plan.reason == SyncPlan::Reason::LoopOnOtherPad, name, "a choice" + said(plan));
            check(contains(plan.keepBothLabel, "Keep the Pad 3 Loop"), name,
                  "the third way out keeps the pad 3 loop: " + plan.keepBothLabel);
            check(contains(plan.reasonText, "every other pad holds a cue point"), name, "says no pad is free" + said(plan));
            std::cout << name << " done\n";
        }

        // Case b: the hot cue on rekordbox's pad 1 is gone. Engine's loop 1
        // and rekordbox's loop 3 are still one loop; the hot cue is planned
        // as a deleted hot cue 1 is without any moved loop.
        {
            const std::string name = "displaced-loop-hot-cue-gone" + order;
            const Track x = side("rekordbox", {loop(3, 5100.0, 9000.0)});
            const Track e = side("engine", {hot(1, 1000.0), loop(1, 5100.0, 9000.0)});
            const SyncPlan plan = planOf(x, e, engineIsA);
            const SyncPlan plain = planOf(x, side("engine", {hot(1, 1000.0), loop(3, 5100.0, 9000.0)}), engineIsA);
            check(plan.kind == plain.kind && plan.direction == plain.direction && plan.needsChoice == plain.needsChoice,
                  name, "planned as without a moved loop" + said(plan) + " vs" + said(plain));
            check(hotCuesOf(plan.cuesToApply) == hotCuesOf(plain.cuesToApply)
                      && hotCuesOf(ontoX(plan, engineIsA)) == hotCuesOf(ontoX(plain, engineIsA)),
                  name, "the same hot cue entries");
            for (const auto *list : {&plan.cuesToApply, &ontoX(plan, engineIsA)}) {
                check(!loopOnPad(*list, 1) && loopsOf(*list).size() <= 1, name, "no copy of the loop onto pad 1");
            }
            // A second candidate on pad 5: held out and said (round 5).
            Track two = x;
            two.cues.push_back(loop(5, 5100.0, 9000.0));
            const SyncPlan unsure = planOf(two, e, engineIsA);
            check(unsure.reason == SyncPlan::Reason::LoopsHeldOut && writesNothing(unsure)
                      && contains(unsure.reasonText, "rekordbox has the same loop on pads 3 and 5"),
                  name + " two candidates", "held out, pads 3 and 5 named" + said(unsure));
            std::cout << name << " done\n";
        }

        // Case c: the loop deleted on one side, planned as the same deletion
        // without a moved loop.
        {
            const std::string name = "displaced-loop-gone-in-rekordbox" + order;
            const Track x = side("rekordbox", {hot(1, 1000.0)});
            const SyncPlan plan = planOf(x, side("engine", {hot(1, 1000.0), loop(1, 20000.0, 22000.0)}), engineIsA);
            const SyncPlan plain = planOf(x, side("engine", {hot(1, 1000.0), loop(2, 20000.0, 22000.0)}), engineIsA);
            check(plan.kind == plain.kind && plan.direction == plain.direction && plan.needsChoice == plain.needsChoice,
                  name, "planned as without a moved loop" + said(plan) + " vs" + said(plain));
            check(hasLoop(plan.cuesToApply, 2, 20000.0, 22000.0) && !anyPair(plan.cuesToApply), name,
                  "the loop onto pad 2, the free pad, no pair on pad 1");
            std::cout << name << " done\n";
        }
        {
            const std::string name = "displaced-loop-gone-in-engine" + order;
            const Track x = side("rekordbox", {hot(1, 1000.0), loop(3, 5100.0, 9000.0)});
            const Track e = side("engine", {hot(1, 1000.0)});
            const SyncPlan plan = planOf(x, e, engineIsA);
            check(plan.kind != SyncPlan::Kind::AlreadyConsistent, name, "a loop only rekordbox has" + said(plan));
            check(!loopOnPad(ontoE(plan, engineIsA), 1) && cueOnPad(ontoX(plan, engineIsA), 1), name,
                  "no Engine loop 1, rekordbox's hot cue 1 stays");
            check(hasLoop(ontoE(plan, engineIsA), 3, 5100.0, 9000.0), name, "Engine gets loop 3");
            Track after = e;
            after.cues = ontoE(plan, engineIsA);
            const SyncPlan again = planOf(x, after, engineIsA);
            check(quiet(again), name + " again", "planning again plans nothing" + said(again));
            std::cout << name << " done\n";
        }
    }

    // 7. pair-in-one-library-only: DeviceLibrary holds the pair, OneLibrary
    // does not: a real difference between the two, its text names the pair.
    {
        const std::string name = "pair-in-one-library-only";
        const Track a = side("rekordbox", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
        const Track b = side("onelibrary", {hot(1, 1000.0)});
        const auto now = std::chrono::system_clock::now();
        const SyncPlan plan = SyncPlanner::plan(SyncMatch{a, b}, now, now);
        check(plan.needsChoice && plan.reason == SyncPlan::Reason::PadsDiffer, name, "PadsDiffer" + said(plan));
        check(contains(plan.reasonText, "hot cue and a loop"), name, "names the pair" + said(plan));
        std::cout << name << " done\n";
    }

    // The same cues for Sync between rekordbox and Engine, the moved loop
    // read as the pass reads it (the ledger's question, round 2 review M3).
    {
        const std::string name = "same-cues-with-engine";
        const Track x = side("rekordbox", {hot(1, 1000.0), loop(3, 2268.0, 2721.0)});
        const Track e = side("engine", {hot(1, 1000.0), loop(1, 2268.0, 2721.0)});
        check(sameCuesForSyncWithEngine(x, e), name, "a loop moved by Sync is the same cues");
        check(engineHoldsLoopBesideHotCue(e) && !engineHoldsLoopBesideHotCue(x), name, "Engine's pad 1 holds both");
        Track changed = e;
        changed.cues[1].positionMs = 20000.0;
        changed.cues[1].loopEndMs = 22000.0;
        check(!sameCuesForSyncWithEngine(x, changed), name, "a changed loop is not");
        std::cout << name << " done\n";
    }

    // Track::padsTakenElsewhere from OneLibrary's cue tables: the row's own
    // table, and the DeviceLibrary row naming the same analysis file.
    {
        const std::string name = "pads-in-cue-tables";
        Track device = side("rekordbox", {});
        device.analysisFile = "/PIONEER/USBANLZ/P001/0001/ANLZ0000.DAT";
        Track other = device;
        other.analysisFile = "/PIONEER/USBANLZ/P002/0002/ANLZ0000.DAT";
        Track row = side("onelibrary", {});
        row.sourceId = "7";
        row.analysisFile = device.analysisFile;
        std::vector<Track> deviceRows{device, other};
        std::vector<Track> rows{row};
        notePadsInCueTables(deviceRows, rows, [](const Track &t) {
            std::vector<CueTableEntry> table;
            if (t.sourceId == "7") {
                CueTableEntry entry;
                entry.cueId = 1;
                entry.kind = 3;
                entry.cue = hot(3, 4000.0);
                table.push_back(entry);
                CueTableEntry memory;
                memory.cueId = 2;
                memory.kind = 0;
                memory.cue.kind = CuePoint::Kind::Memory;
                table.push_back(memory);
            }
            return table;
        });
        check(rows[0].padsTakenElsewhere == std::vector<int>{3}, name, "the row's own table");
        check(deviceRows[0].padsTakenElsewhere == std::vector<int>{3}, name, "the DeviceLibrary row of that file");
        check(deviceRows[1].padsTakenElsewhere.empty(), name, "not another file's row");
        // Paths compared as the caller folds them (N2).
        std::vector<Track> folded{device};
        folded[0].analysisFile = "/pioneer/usbanlz/p001/0001/anlz0000.dat";
        std::vector<Track> rows2{row};
        notePadsInCueTables(
            folded, rows2,
            [](const Track &) {
                CueTableEntry entry;
                entry.cueId = 1;
                entry.kind = 5;
                entry.cue = hot(5, 4000.0);
                return std::vector<CueTableEntry>{entry};
            },
            [](const std::string &path) {
                std::string key = path;
                std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return std::tolower(c); });
                return key;
            });
        check(folded[0].padsTakenElsewhere == std::vector<int>{5}, name, "the same file in another case");
        std::cout << name << " done\n";
    }
}

}  // namespace moved_loop

// With --enumerate (ctest sync_planning_enumeration_test) the #267
// enumeration of small no-tempo shapes runs as well, in a test of its own.
// #549: a cue a sync keeps has the name and colour the DJ gave it on the
// track written onto; the picked side's where a question was answered.
namespace kept_labels
{
using namespace moved_loop;

CuePoint named(CuePoint cue, const std::string &name, const std::string &colour)
{
    cue.comment = name;
    cue.color = colour;
    return cue;
}

std::string label(const std::vector<CuePoint> &cues, int pad)
{
    for (const CuePoint &cue : cues) {
        if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
            return cue.comment + "|" + cue.color;
        }
    }
    return "no cue";
}

void is(const std::vector<CuePoint> &cues, int pad, const std::string &want, const std::string &name, bool engineIsA)
{
    const std::string got = label(cues, pad);
    check(got == want, std::string("#549, ") + (engineIsA ? "Engine first: " : "Engine second: ") + name,
          "pad " + std::to_string(pad) + " is " + got + ", not " + want);
}

void run(bool engineIsA)
{
    const std::string red = "#FF0000";
    const std::string green = "#00FF00";
    const std::string engines1 = "#F4D338";  // Engine's default for pad 1
    const CuePoint one = hot(1, 5000.0);
    const CuePoint two = hot(2, 20000.0);

    // Nothing asked, onto Engine, which has no memory cue.
    CuePoint start;
    start.positionMs = 1500.0;
    const auto filledE = [&](const CuePoint &x1, const CuePoint &e1) {
        const SyncPlan plan = planOf(side("rekordbox", {x1, start}), side("engine", {e1}), engineIsA);
        check(plan.direction == toE(engineIsA) && !plan.needsChoice, "#549", "the memory cue goes onto Engine");
        // Written, it is settled: the names that still differ list nothing.
        const SyncPlan again =
            planOf(side("rekordbox", {x1, start}), side("engine", plan.cuesToApply), engineIsA);
        check(again.kind == SyncPlan::Kind::AlreadyConsistent, "#549", "a second Sync finds nothing");
        return plan.cuesToApply;
    };
    is(filledE(named(one, "Theirs", red), named(one, "Drop", green)), 1, "Drop|" + green, "Engine's stay", engineIsA);
    is(filledE(one, named(one, "Drop", green)), 1, "Drop|" + green, "nothing clears nothing", engineIsA);
    is(filledE(named(one, "1.1Bars", ""), named(one, "Drop", engines1)), 1, "Drop|" + engines1, "a label over a name",
       engineIsA);
    is(filledE(named(one, "Theirs", red), named(one, "Cue 1", engines1)), 1, "Theirs|" + red, "Engine's defaults go",
       engineIsA);
    is(filledE(one, named(one, "Cue 1", engines1)), 1, "Cue 1|" + engines1, "Engine's defaults over nothing", engineIsA);
    is(filledE(named(one, "Theirs", red), named(one, "", "")), 1, "Theirs|" + red, "none there", engineIsA);

    // Nothing asked, onto rekordbox.
    const auto filledX = [&](const CuePoint &x1, const CuePoint &e1) {
        const SyncPlan plan = planOf(side("rekordbox", {x1}), side("engine", {e1, named(two, "New", red)}), engineIsA);
        check(plan.direction == toX(engineIsA) && !plan.needsChoice, "#549", "pad 2 goes onto rekordbox");
        is(plan.cuesToApply, 2, "New|" + red, "a new pad brings its own", engineIsA);
        return plan.cuesToApply;
    };
    is(filledX(named(one, "Drop", green), named(one, "Theirs", red)), 1, "Drop|" + green, "rekordbox's stay", engineIsA);
    is(filledX(named(one, "Drop", green), one), 1, "Drop|" + green, "nothing clears rekordbox's", engineIsA);
    is(filledX(one, named(one, "Theirs", red)), 1, "Theirs|" + red, "none in rekordbox", engineIsA);
    is(filledX(one, named(one, "Cue 1", engines1)), 1, "|", "Engine's defaults stay in Engine", engineIsA);
    is(filledX(named(one, "1.1Bars", "#000000"), named(one, "Theirs", red)), 1, "Theirs|" + red, "rekordbox's label",
       engineIsA);

    // A loop, and a memory cue.
    {
        const CuePoint l = loop(3, 30000.0, 32000.0);
        const SyncPlan plan = planOf(side("rekordbox", {named(l, "Theirs", red), start}),
                                     side("engine", {named(l, "Roll", green)}), engineIsA);
        check(plan.direction == toE(engineIsA), "#549", "a loop: onto Engine");
        is(plan.cuesToApply, 3, "Roll|" + green, "a loop's", engineIsA);
        CuePoint m;
        m.positionMs = 40000.0;
        const SyncPlan memory = planOf(side("rekordbox", {named(m, "Intro", green)}),
                                       side("engine", {named(hot(1, 40000.0), "Theirs", red), named(two, "New", red)}),
                                       engineIsA);
        const std::vector<CuePoint> &onto = memory.direction == toX(engineIsA) ? memory.cuesToApply
                                                                               : ontoX(memory, engineIsA);
        const auto found = std::find_if(onto.begin(), onto.end(),
                                        [](const CuePoint &c) { return c.kind == CuePoint::Kind::Memory; });
        check(found != onto.end() && found->comment == "Intro" && found->color == green, "#549", "a memory cue's");
    }

    // A question: pad 2 is elsewhere on each side.
    const auto asked = [&](const CuePoint &x1, const CuePoint &e1) {
        const SyncPlan plan = planOf(side("rekordbox", {x1, two}),
                                     side("engine", {e1, named(hot(2, 60000.0), "Old", green)}), engineIsA);
        check(plan.needsChoice, "#549", "pad 2 is asked about");
        is(ontoE(plan, engineIsA), 2, "|" + green, "a cue that moved keeps no name", engineIsA);
        return plan;
    };
    {
        const SyncPlan plan = asked(named(one, "Theirs", red), named(one, "Drop", green));
        is(ontoE(plan, engineIsA), 1, "Theirs|" + red, "rekordbox picked", engineIsA);
        is(ontoX(plan, engineIsA), 1, "Drop|" + green, "Engine picked", engineIsA);
        for (const std::vector<CuePoint> *cues : {&plan.cuesIfAWins, &plan.cuesIfBWins}) {
            check(std::any_of(cues->begin(), cues->end(),
                              [](const CuePoint &c) { return c.hotCueNumber == 1 && c.nameDecided; }),
                  "#549", "the writers are told the name was decided on");
        }
    }
    {
        const SyncPlan plan = asked(one, named(one, "Drop", green));
        is(ontoE(plan, engineIsA), 1, "Drop|" + green, "rekordbox picked, which has none", engineIsA);
    }
    {
        const SyncPlan plan = asked(named(one, "1.1Bars", ""), named(one, "Drop", green));
        is(ontoE(plan, engineIsA), 1, "Drop|" + green, "rekordbox picked, which has only its label", engineIsA);
    }
    {
        const SyncPlan plan = asked(named(one, "Drop", green), named(one, "Cue 1", engines1));
        is(ontoX(plan, engineIsA), 1, "Drop|" + green, "Engine picked, which has only its defaults", engineIsA);
    }

    // Names and colours alone are no difference.
    check(planOf(side("rekordbox", {named(one, "Theirs", red)}), side("engine", {named(one, "Drop", green)}), engineIsA)
                  .kind
              == SyncPlan::Kind::AlreadyConsistent,
          "#549", "names alone list nothing");
}

}  // namespace kept_labels

int main(int argc, char **argv)
{
    const bool enumerate = argc > 1 && std::string(argv[1]) == "--enumerate";
    auto now = system_clock::now();
    if (!enumerate) {
        moved_loop::run();
    }

    // One pad differs and the DJ is asked: whichever side wins, a cue that
    // is a rounding away stays where the side written has it. One 40 ms
    // away is the same cue too, and takes the winner's place.
    {
        const auto cue = [](int pad, double ms, double endMs = 0.0) {
            CuePoint c;
            c.kind = CuePoint::Kind::Hot;
            c.hotCueNumber = pad;
            c.positionMs = ms;
            c.isLoop = endMs > 0.0;
            c.loopEndMs = endMs;
            return c;
        };
        Track r = makeTrack("r1", "song.mp3", 200.0, {cue(1, 12631.0), cue(2, 8421.0, 10000.0), cue(3, 30000.0), cue(5, 40000.0)});
        Track e = makeTrack("e1", "song.mp3", 200.0, {cue(1, 12630.98), cue(2, 8420.98, 9999.5), cue(3, 30040.0), cue(5, 41000.0)});
        r.format = "rekordbox";
        e.format = "engine";
        const SyncPlan plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.needsChoice);
        const auto holds = [](const std::vector<CuePoint> &cues, const std::vector<CuePoint> &expected) {
            return cues.size() == expected.size()
                && std::all_of(expected.begin(), expected.end(), [&](const CuePoint &want) {
                       return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
                           return c.hotCueNumber == want.hotCueNumber && c.positionMs == want.positionMs
                               && c.isLoop == want.isLoop && (!c.isLoop || c.loopEndMs == want.loopEndMs);
                       });
                   });
        };
        assert(holds(plan.cuesIfBWins, {r.cues[0], r.cues[1], e.cues[2], e.cues[3]}));
        assert(holds(plan.cuesIfAWins, {e.cues[0], e.cues[1], r.cues[2], r.cues[3]}));
        std::cout << "a rounding keeps its place OK\n";
    }

    // Two memory cues in OneLibrary, one in rekordbox near the second: no
    // place goes missing in what a sync writes. Nor at a rounding apart.
    for (const double off : {10.0, 1.0}) {
        const auto memory = [](double ms) {
            CuePoint c;
            c.kind = CuePoint::Kind::Memory;
            c.positionMs = ms;
            return c;
        };
        const double first = off > 2.0 ? 4000.0 : 4200.0 - 1.5;
        Track r = makeTrack("r1", "song.mp3", 200.0, {memory(4200.0 - off)});
        Track o = makeTrack("o1", "song.mp3", 200.0, {memory(first), memory(4200.0)});
        r.format = "rekordbox";
        o.format = "onelibrary";
        r.bpm = o.bpm = 128.0;
        const SyncPlan plan = SyncPlanner::plan(SyncMatch{o, r}, now, now);
        assert(plan.cuesToApply.size() == 2);
        for (const CuePoint &was : o.cues) {
            assert(std::any_of(plan.cuesToApply.begin(), plan.cuesToApply.end(), [&](const CuePoint &c) {
                return std::abs(c.positionMs - was.positionMs) <= off;
            }));
        }
    }
    std::cout << "no memory cue lost OK\n";

    // Matching: same filename + duration across formats pairs up.
    {
        std::vector<Track> rekordbox = {makeTrack("r1", "song.mp3", 200.0, {})};
        std::vector<Track> engine = {makeTrack("e1", "song.mp3", 200.5, {})};
        auto matches = TrackMatcher::match(rekordbox, engine);
        assert(matches.size() == 1);
        assert(matches[0].trackA.sourceId == "r1");
        assert(matches[0].trackB.sourceId == "e1");
        std::cout << "case 1 (matching) OK\n";
    }

    // No match when filenames differ and there's no title/artist metadata
    // to fall back on.
    {
        std::vector<Track> rekordbox = {makeTrack("r1", "a.mp3", 200.0, {})};
        std::vector<Track> engine = {makeTrack("e1", "b.mp3", 200.0, {})};
        auto matches = TrackMatcher::match(rekordbox, engine);
        assert(matches.empty());
        std::cout << "case 2 (no match, different filenames, no metadata) OK\n";
    }

    // Title+artist is the primary matching signal: filenames can legitimately
    // differ across formats (e.g. a playlist index embedded in the
    // filename), but matching title+artist still pairs the tracks up.
    {
        std::vector<Track> rekordbox = {
            makeTrack("r1", "01 - song.mp3", 200.0, {}, "Song", "Artist")};
        std::vector<Track> engine = {
            makeTrack("e1", "song (export).mp3", 200.5, {}, "Song", "Artist")};
        auto matches = TrackMatcher::match(rekordbox, engine);
        assert(matches.size() == 1);
        assert(matches[0].trackA.sourceId == "r1");
        assert(matches[0].trackB.sourceId == "e1");
        std::cout << "case 2b (matching by title+artist despite differing filenames) OK\n";
    }

    // Title+artist matches but duration is wildly different (e.g. a cover
    // version, or coincidentally identical metadata) -> not treated as the
    // same track.
    {
        std::vector<Track> rekordbox = {
            makeTrack("r1", "a.mp3", 200.0, {}, "Song", "Artist")};
        std::vector<Track> engine = {
            makeTrack("e1", "b.mp3", 400.0, {}, "Song", "Artist")};
        auto matches = TrackMatcher::match(rekordbox, engine);
        assert(matches.empty());
        std::cout << "case 2c (title+artist match but duration too different -> no match) OK\n";
    }

    // rekordbox has cues, engine doesn't -> propagate to engine.
    {
        SyncMatch m{makeTrack("r1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"}}),
                    makeTrack("e1", "song.mp3", 200.0, {})};
        auto plan = SyncPlanner::plan(m, now, now);
        assert(plan.kind == SyncPlan::Kind::AOnly);
        assert(plan.direction == SyncPlan::Direction::ToB);
        assert(plan.cuesToApply.size() == 1);
        std::cout << "case 3 (rekordbox-only -> to engine) OK\n";
    }

    // Engine has cues, rekordbox doesn't -> would propagate to rekordbox (unwritable, but planned).
    {
        SyncMatch m{makeTrack("r1", "song.mp3", 200.0, {}),
                    makeTrack("e1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"}})};
        auto plan = SyncPlanner::plan(m, now, now);
        assert(plan.kind == SyncPlan::Kind::BOnly);
        assert(plan.direction == SyncPlan::Direction::ToA);
        std::cout << "case 4 (engine-only -> to rekordbox) OK\n";
    }

    // Both consistent -> no-op.
    {
        SyncMatch m{makeTrack("r1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"}}),
                    makeTrack("e1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.4, "#FF0000", "drop"}})};
        auto plan = SyncPlanner::plan(m, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent);
        std::cout << "case 5 (already consistent) OK\n";
    }

    // No clock decides a conflict (2026-10-04): the catalog files' mtimes
    // used to pick the side, newer one way and then the other. Both ways
    // round it is the DJ's choice now, and nothing is applied meanwhile.
    for (const bool rekordboxNewer : {true, false}) {
        SyncMatch m{makeTrack("r1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"}}),
                    makeTrack("e1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "#00FF00", "intro"}})};
        auto plan = rekordboxNewer ? SyncPlanner::plan(m, now, now - hours(1)) : SyncPlanner::plan(m, now - hours(1), now);
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(plan.needsChoice);
        assert(plan.direction == SyncPlan::Direction::None && plan.cuesToApply.empty());
    }
    std::cout << "case 6/7 (a conflict is never settled by the catalog files' mtimes) OK\n";

    // The wipe this planner used to do. rekordbox has three memory cues,
    // Engine can only hold one, and after a sync Engine holds the first of
    // them. Same hot cues. That is agreement: Engine's one memory cue is
    // among rekordbox's. It used to read as a conflict, m.db was the newer
    // file (the sync had just written it), and Engine's single memory cue
    // replaced rekordbox's three -- on every sync after the first.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 2000.0, "", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 60000.0, "", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 120000.0, "", ""}});
        r.format = "rekordbox";
        Track e = makeTrack("e1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 2000.0, "", ""}});
        e.format = "engine";
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now - hours(1), now);
        // Engine is written, never rekordbox: it lacks pads for the memory
        // cues at 60 s and 120 s, the way Engine DJ's own import gives them
        // pads. Its main cue stays, and rekordbox keeps all three.
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(plan.direction == SyncPlan::Direction::ToB);
        std::vector<double> pads;
        int mains = 0;
        for (const auto &cue : plan.cuesToApply) {
            if (cue.kind == CuePoint::Kind::Hot) {
                pads.push_back(cue.positionMs);
            } else {
                mains++;
                assert(cue.positionMs == 2000.0 && "Engine DJ's own main cue is kept");
            }
        }
        assert(mains == 1);
        assert((pads == std::vector<double>{1000.0, 2000.0, 60000.0, 120000.0}) && "memory cues take the free pads");
        e.cues = plan.cuesToApply;
        auto after = SyncPlanner::plan(SyncMatch{r, e}, now - hours(1), now);
        assert(after.kind == SyncPlan::Kind::AlreadyConsistent && "one sync settles it");
        std::cout << "case 8 (rekordbox's memory cues become Engine DJ hot cues, and the pair then agrees) OK\n";
    }

    // A genuine hot cue conflict with Engine newer still goes to rekordbox
    // -- but rekordbox keeps all three of its memory cues.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 2000.0, "", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 60000.0, "", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 120000.0, "", ""}});
        r.format = "rekordbox";
        Track e = makeTrack("e1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 9000.0, "#00FF00", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 2000.0, "", ""}});
        e.format = "engine";
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now - hours(1), now);
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(plan.needsChoice && plan.direction == SyncPlan::Direction::None);
        int hot = 0;
        int memory = 0;
        for (const auto &cue : plan.cuesIfBWins) {
            if (cue.kind == CuePoint::Kind::Hot) {
                hot++;
                assert(cue.positionMs == 9000.0);  // Engine's hot cue, if Engine is picked
            } else {
                memory++;
            }
        }
        assert(hot == 1);
        assert(memory == 3);  // none of rekordbox's memory cues is taken away
        std::cout << "case 9 (picking Engine DJ's hot cues keeps every memory cue) OK\n";
    }

    // Nor by each track's own edit time. The stick's clocks are not to be
    // trusted: an XDJ-RX2 was measured stamping 2017, a Prime 4 two hours
    // off, and FAT times move with the time zone. rekordbox edited "in
    // 2017" and Engine "in 2026", and the reverse, catalog files either
    // way: always a choice, never a write.
    for (const bool rekordboxIn2017 : {true, false}) {
        for (const bool rekordboxFileNewer : {true, false}) {
            Track r = makeTrack("r1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""}});
            r.format = "rekordbox";
            r.metadataModifiedAt = rekordboxIn2017 ? 1'500'000'000 : 1'790'000'000;  // 2017-07 / 2026-09
            Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "#FF0000", ""}});
            e.format = "engine";
            e.metadataModifiedAt = rekordboxIn2017 ? 1'790'000'000 : 1'500'000'000;
            auto plan = rekordboxFileNewer ? SyncPlanner::plan(SyncMatch{r, e}, now, now - hours(1))
                                           : SyncPlanner::plan(SyncMatch{r, e}, now - hours(1), now);
            assert(plan.kind == SyncPlan::Kind::Conflict);
            assert(plan.needsChoice && plan.direction == SyncPlan::Direction::None && plan.cuesToApply.empty());
            assert(plan.reason == SyncPlan::Reason::PadsDiffer);
            assert(plan.reasonText == "Pad 1: rekordbox 0:01.000, Engine DJ 0:05.000");
        }
    }
    std::cout << "case 10/11 (edit times decide nothing, whatever they say) OK\n";

    // The review finding: Engine's only memory cue destroyed. rekordbox has
    // memory cues at 10s and 20s, Engine one at 15s, and rekordbox is newer
    // with a differing hot cue. The plan goes onto Engine -- and must not
    // send it a union whose earliest (10s) would replace Engine's 15s, a cue
    // that exists nowhere else.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 10000.0, "", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 20000.0, "", ""}});
        r.format = "rekordbox";
        r.metadataModifiedAt = 1'800'000'000;
        Track e = makeTrack("e1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 9000.0, "#00FF00", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 15000.0, "", ""}});
        e.format = "engine";
        e.metadataModifiedAt = 1'700'000'000;
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(plan.needsChoice);
        std::vector<double> memory;
        std::vector<double> pads;
        for (const auto &cue : plan.cuesIfAWins) {  // picking rekordbox writes Engine
            if (cue.kind == CuePoint::Kind::Hot) {
                pads.push_back(cue.positionMs);
            } else {
                memory.push_back(cue.positionMs);
            }
        }
        assert((pads == std::vector<double>{1000.0, 10000.0, 20000.0}) && "rekordbox's hot cue, then its memory cues on pads");
        assert(memory.size() == 1 && memory[0] == 15000.0 && "Engine DJ keeps its own memory cue");
        std::cout << "case 12 (picking rekordbox's hot cues keeps Engine DJ's only memory cue) OK\n";
    }

    // ...and the next sync carries it across. Hot cues now agree, Engine's
    // cue point at 15 s is not among rekordbox's memory cues, and Engine
    // happens to be the newer side. The cue point is Engine's own (not a
    // memory cue: rekordbox never gets it), so the one difference left is
    // the two memory cues Engine lacks pads for, and Engine is written.
    // Until 2026-10-17 rekordbox was written first, with the cue point as
    // a memory cue: that is how WHALESHARK came to carry 207 memory cues
    // in the first second.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 10000.0, "", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 20000.0, "", ""}});
        r.format = "rekordbox";
        r.metadataModifiedAt = 1'700'000'000;
        Track e = makeTrack("e1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 15000.0, "", ""}});
        e.format = "engine";
        e.metadataModifiedAt = 1'800'000'000;
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(plan.direction == SyncPlan::Direction::ToB && "Engine DJ gains the pads; rekordbox never gets the cue point");
        std::vector<double> pads;
        std::vector<double> mains;
        for (const auto &cue : plan.cuesToApply) {
            (cue.kind == CuePoint::Kind::Hot ? pads : mains).push_back(cue.positionMs);
        }
        assert((pads == std::vector<double>{1000.0, 10000.0, 20000.0}) && "rekordbox's memory cues take pads");
        assert((mains == std::vector<double>{15000.0}) && "Engine DJ's own cue point stays");
        std::cout << "case 13 (a memory-only difference writes Engine DJ, and the cue point is not a memory cue) OK\n";

        // One sync settles it: rekordbox keeps its two, Engine its cue point.
        e.cues = plan.cuesToApply;
        auto after = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(after.kind == SyncPlan::Kind::AlreadyConsistent);
        assert(r.cues.size() == 3 && "rekordbox was not written");
        std::cout << "case 13b (one sync settles it with no memory cue lost) OK\n";
    }

    // Engine's cue point alone is never a reason to write rekordbox. The
    // shape of WHALESHARK on 2026-10-17: hot cue 1 on both sides, Engine's
    // analysis-placed cue point at 1.5 s, nothing else. And a track with
    // only a cue point against one with no cues at all.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 1660.0, "#FF0000", ""}});
        r.format = "rekordbox";
        Track e = makeTrack("e1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1660.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 1512.76, "", ""}});
        e.format = "engine";
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent && "rekordbox lacking Engine DJ's cue point is no difference");

        Track bare = makeTrack("r2", "song.mp3", 200.0, {});
        bare.format = "rekordbox";
        // Past the first second, so the planner's stray-cue strip does not
        // take it out before the question is asked.
        Track pointOnly = makeTrack("e2", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Memory, 0, 1500.0, "", ""}});
        pointOnly.format = "engine";
        auto nothing = SyncPlanner::plan(SyncMatch{bare, pointOnly}, now, now);
        assert(nothing.kind == SyncPlan::Kind::AlreadyConsistent && "a cue point alone is nothing rekordbox takes");
        std::cout << "case 13c (Engine DJ's cue point is Engine DJ's own: never written onto rekordbox) OK\n";
    }

    // The third review's finding: an Engine track with no memory cue at all
    // never got one. Hot cues agree, rekordbox has memory cues at 2s and 60s,
    // Engine has none. Writing rekordbox would hand it back exactly what it
    // has and repeat on every sync; Engine is the side missing something,
    // and has nothing to lose.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 2000.0, "", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 60000.0, "", ""}});
        r.format = "rekordbox";
        r.metadataModifiedAt = 1'800'000'000;  // rekordbox newer: must not matter here
        Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""}});
        e.format = "engine";
        e.metadataModifiedAt = 1'700'000'000;
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(plan.direction == SyncPlan::Direction::ToB && "an Engine DJ side with no memory cue is the one written");
        std::cout << "case 14 (an Engine DJ track with no memory cue is given one) OK\n";

        // Engine's writer keeps the earliest memory cue it is given. After
        // that write the pair agrees: nothing left to rewrite next time.
        std::vector<CuePoint> engineAfter;
        const CuePoint *earliest = nullptr;
        for (const auto &cue : plan.cuesToApply) {
            if (cue.kind == CuePoint::Kind::Hot) {
                engineAfter.push_back(cue);
            } else if (!earliest || cue.positionMs < earliest->positionMs) {
                earliest = &cue;
            }
        }
        assert(earliest != nullptr && earliest->positionMs == 2000.0);
        engineAfter.push_back(*earliest);
        e.cues = engineAfter;
        auto after = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(after.kind == SyncPlan::Kind::AlreadyConsistent && "one sync settles it; no endless conflict");
        std::cout << "case 14b (the empty Engine DJ side settles in one sync) OK\n";
    }

    // Your decision after the third review: a real hot cue conflict is asked,
    // not settled by a clock. Both sides have hot cues and they differ.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""}});
        r.format = "rekordbox";
        r.metadataModifiedAt = 1'700'000'000;
        Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "#FF0000", ""}});
        e.format = "engine";
        e.metadataModifiedAt = 1'800'000'000;  // e.g. rated in Engine DJ after the rekordbox cue edit
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(plan.needsChoice && "both sides have different hot cues: the DJ chooses");
        // Both choices are ready to write, each with its own hot cues.
        assert(!plan.cuesIfAWins.empty() && plan.cuesIfAWins.front().positionMs == 1000.0);
        assert(!plan.cuesIfBWins.empty() && plan.cuesIfBWins.front().positionMs == 5000.0);
        // No suggestion: the newer side used to be one, and a caller that
        // ignored the flag wrote it.
        assert(plan.direction == SyncPlan::Direction::None && plan.cuesToApply.empty());
        std::cout << "case 15 (differing hot cues on both sides need a choice, with both options prepared) OK\n";
    }

    // Only one side has hot cues: nothing to choose, nothing at risk. That
    // side wins even when the other is newer.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 2000.0, "", ""}});
        r.format = "rekordbox";
        r.metadataModifiedAt = 1'700'000'000;
        Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Memory, 0, 9000.0, "", ""}});
        e.format = "engine";
        e.metadataModifiedAt = 1'800'000'000;
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(!plan.needsChoice);
        assert(plan.direction == SyncPlan::Direction::ToB && "the side with hot cues wins; none are erased");
        std::cout << "case 16 (hot cues on one side only are copied across without asking) OK\n";
    }

    // Counting a write the way the page shows it: a hot cue already on the
    // same pad at the same place is kept, the rest are gained.
    {
        std::vector<CuePoint> current = {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "", ""}};
        std::vector<CuePoint> written = {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "", ""},
                                         CuePoint{CuePoint::Kind::Hot, 2, 20000.0, "", ""},
                                         CuePoint{CuePoint::Kind::Hot, 3, 40000.0, "", ""},
                                         CuePoint{CuePoint::Kind::Hot, 4, 60000.0, "", ""}};
        CueChange change = describeCueChange(current, written);
        assert(change.gainedHot == 3 && "four written, one of them already there");
        assert(change.keptHot == 1);
        assert(change.droppedHot == 0);
        std::cout << "case 17 (a hot cue already there is kept, not gained) OK\n";
    }

    // A cue moved to another pad is not the same hot cue: one gained, one
    // dropped. A memory cue a rounding away is still the same cue.
    {
        std::vector<CuePoint> current = {CuePoint{CuePoint::Kind::Hot, 2, 5000.0, "", ""},
                                         CuePoint{CuePoint::Kind::Memory, 0, 9000.0, "", ""}};
        std::vector<CuePoint> written = {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "", ""},
                                         CuePoint{CuePoint::Kind::Memory, 0, 9001.0, "", ""}};
        CueChange change = describeCueChange(current, written);
        assert(change.gainedHot == 1 && change.droppedHot == 1 && change.keptHot == 0);
        assert(change.keptMemory == 1 && change.gainedMemory == 0 && change.droppedMemory == 0);
        std::cout << "case 18 (a moved pad is dropped and gained; a drifted memory cue is kept) OK\n";
    }

    // Colour is extra information about a cue, not what a cue is. Two
    // sides holding the same cue in another shade used to be a plan --
    // a conflict to weigh, an offer to write, a row that came back after
    // every sync, because the shade was all that ever differed.
    {
        SyncMatch m{makeTrack("r1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"}}),
                    makeTrack("e1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#00FF00", ""}})};
        auto plan = SyncPlanner::plan(m, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent);
        assert(plan.direction == SyncPlan::Direction::None);
        assert(!plan.needsChoice);
        std::cout << "case (a colour difference is not a disagreement) OK\n";
    }

    // Nor is a colour on one side only: rekordbox colours hot cue 1, the
    // OneLibrary export left it bare. Colour is decoration, so the pair is
    // consistent, not a plan and not a choice. This listed whole libraries
    // as conflicts on Sync Cue Points.
    {
        SyncMatch m{makeTrack("r1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""}}),
                    makeTrack("e1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "", ""}})};
        auto plan = SyncPlanner::plan(m, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent);
        assert(plan.direction == SyncPlan::Direction::None);
        assert(!plan.needsChoice);
        std::cout << "case (a colour on one side only is not a disagreement either) OK\n";
    }

    // But it is not thrown away either. A cue written onto a side that
    // already had a colour for it keeps that colour: the format the cue
    // came from may simply have no way to say (an Engine memory cue never
    // does, and the rekordbox writer records no comment at all), and
    // silence must not paint over what is there.
    {
        SyncMatch m{makeTrack("r1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"},
                               CuePoint{CuePoint::Kind::Hot, 2, 2000.0, "#0000FF", ""}}),
                    makeTrack("e1", "song.mp3", 200.0,
                              {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "", ""},
                               CuePoint{CuePoint::Kind::Hot, 3, 9000.0, "", ""}})};
        auto plan = SyncPlanner::plan(m, now, now);
        assert(plan.needsChoice && "the slots really differ, which is a choice");
        // Whichever way the user goes, a colour the target holds survives.
        for (const CuePoint &cue : plan.cuesIfBWins) {
            if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
                assert(cue.color == "#FF0000" && "writing Engine DJ's colourless cue onto rekordbox keeps the red");
            }
        }
        std::cout << "case (a colour is carried onto the side being written) OK\n";
    }

    // WHALESHARK2, 2026-10-02: rekordbox carries a memory cue at 0:00 on
    // most tracks (179 of them on that stick), Engine stores "no main cue"
    // as offset 0, and every sync offered the same 26 tracks again. Two
    // rules now keep that from happening, one per preference setting.
    //
    // With "Ignore cues at 0:00" on (the default), such a cue is not part
    // of the sync at all: not compared, so the pair is consistent...
    {
        MatchingPolicy::set(MatchingPolicy::DefaultExactMatchSeconds, MatchingPolicy::DefaultCompareAudioSeconds,
                            true);
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 0.0, "", ""}});
        r.format = "rekordbox";
        Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""}});
        e.format = "engine";
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent && "an ignored cue is no difference");
        assert(plan.match.trackA.cues.size() == 2 && "the plan still carries the track as scanned");
        std::cout << "case (an ignored cue at 0:00 is not a difference) OK\n";

        // ...and not copied: a hot cue inside the first second stays where
        // it is, the real one travels.
        Track r2 = makeTrack("r1", "song.mp3", 200.0,
                             {CuePoint{CuePoint::Kind::Hot, 1, 500.0, "#FF0000", ""},
                              CuePoint{CuePoint::Kind::Hot, 2, 30000.0, "#00FF00", ""},
                              CuePoint{CuePoint::Kind::Memory, 0, 0.0, "", ""}});
        r2.format = "rekordbox";
        Track e2 = makeTrack("e1", "song.mp3", 200.0, {});
        e2.format = "engine";
        auto copy = SyncPlanner::plan(SyncMatch{r2, e2}, now, now);
        assert(copy.kind == SyncPlan::Kind::AOnly && copy.direction == SyncPlan::Direction::ToB);
        assert(copy.cuesToApply.size() == 1 && copy.cuesToApply[0].hotCueNumber == 2
               && "only the cue the preference does not ignore is written");
        std::cout << "case (an ignored cue is not copied) OK\n";

        // A track with nothing but ignored cues against an empty one: no
        // write, rather than a write of nothing.
        Track r3 = makeTrack("r1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Memory, 0, 0.0, "", ""}});
        r3.format = "rekordbox";
        auto none = SyncPlanner::plan(SyncMatch{r3, e2}, now, now);
        assert(none.direction == SyncPlan::Direction::None && "nothing to write");
        std::cout << "case (only ignored cues on one side is nothing to sync) OK\n";
        MatchingPolicy::reset();
    }

    // With the preference off the cue counts, but Engine still cannot hold
    // it: writing a memory cue at 0:00 to Engine stores "no cue". So it is
    // never something Engine lacks, and never in what is written to Engine.
    {
        MatchingPolicy::set(MatchingPolicy::DefaultExactMatchSeconds, MatchingPolicy::DefaultCompareAudioSeconds,
                            false);
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 0.0, "", ""}});
        r.format = "rekordbox";
        Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""}});
        e.format = "engine";
        // The cue at 0:00 counts, so it goes onto an Engine pad, as it
        // would in Engine DJ's own import. It cannot be the main cue (0 is
        // "no cue" there), so Engine gets none, and after the write the
        // pair agrees.
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.direction == SyncPlan::Direction::ToB);
        int mains = 0;
        for (const auto &cue : plan.cuesToApply) {
            mains += cue.kind == CuePoint::Kind::Memory ? 1 : 0;
        }
        assert(mains == 0 && "a cue at 0:00 is never written as the main cue");
        e.cues = plan.cuesToApply;
        assert(SyncPlanner::plan(SyncMatch{r, e}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
        std::cout << "case (a cue at 0:00 that counts becomes an Engine DJ pad, never the main cue) OK\n";

        // One at 0:00 and one at 1:00: both take pads, the main cue is
        // the one at 1:00, and one sync settles it.
        Track r2 = makeTrack("r1", "song.mp3", 200.0,
                             {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""},
                              CuePoint{CuePoint::Kind::Memory, 0, 0.0, "", ""},
                              CuePoint{CuePoint::Kind::Memory, 0, 60000.0, "", ""}});
        r2.format = "rekordbox";
        Track e2 = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""}});
        e2.format = "engine";
        auto onto = SyncPlanner::plan(SyncMatch{r2, e2}, now, now);
        assert(onto.kind == SyncPlan::Kind::Conflict && onto.direction == SyncPlan::Direction::ToB);
        std::vector<double> memory;
        std::vector<double> pads;
        for (const auto &cue : onto.cuesToApply) {
            (cue.kind == CuePoint::Kind::Memory ? memory : pads).push_back(cue.positionMs);
        }
        assert((pads == std::vector<double>{30000.0, 0.0, 60000.0}));
        assert(memory.size() == 1 && memory[0] == 60000.0 && "the main cue is the earliest Engine DJ can hold");
        e2.cues = onto.cuesToApply;
        auto after = SyncPlanner::plan(SyncMatch{r2, e2}, now, now);
        assert(after.kind == SyncPlan::Kind::AlreadyConsistent && "one sync settles it");
        std::cout << "case (the main cue is the earliest memory cue Engine DJ can hold) OK\n";

        // The reverse direction keeps rekordbox's own cue at 0:00: a sync
        // onto rekordbox (Engine alone has hot cues, so Engine wins) writes
        // the union, and rekordbox can hold it. Engine's cue point at 1:30
        // is not part of that union: it is Engine's own, not a memory cue.
        Track r3 = makeTrack("r1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Memory, 0, 0.0, "", ""}});
        r3.format = "rekordbox";
        Track e3 = makeTrack("e1", "song.mp3", 200.0,
                             {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""},
                              CuePoint{CuePoint::Kind::Memory, 0, 90000.0, "", ""}});
        e3.format = "engine";
        auto back = SyncPlanner::plan(SyncMatch{r3, e3}, now, now);
        assert(back.direction == SyncPlan::Direction::ToA && "rekordbox lacks Engine DJ's hot cue");
        int atStart = 0;
        int cuePoints = 0;
        for (const auto &cue : back.cuesToApply) {
            if (cue.kind == CuePoint::Kind::Memory && cue.positionMs == 0.0) {
                atStart++;
            }
            if (cue.kind == CuePoint::Kind::Memory && cue.positionMs == 90000.0) {
                cuePoints++;
            }
        }
        assert(atStart == 1 && "rekordbox keeps its cue at 0:00 when the preference says it counts");
        assert(cuePoints == 0 && back.cuesToApply.size() == 2 && "Engine DJ's cue point does not come along");
        std::cout << "case (a sync onto rekordbox keeps its cue at 0:00, without Engine DJ's cue point) OK\n";
        MatchingPolicy::reset();
    }

    // #50: on an MP3 whose Engine cues are shifted by the lead-in, a
    // memory cue inside the lead-in lands at or before Engine's 0, which
    // Engine reads as "no main cue", exactly like one at 0:00. 30 ms on a
    // LAME file whose shift is 51.18 ms: it takes a pad like the 0:00 cue
    // does, it is never planned as the main cue (the writer would drop it
    // and the next plan offer it again), and the main cue is the earliest
    // one past the lead-in.
    {
        MatchingPolicy::set(MatchingPolicy::DefaultExactMatchSeconds, MatchingPolicy::DefaultCompareAudioSeconds,
                            false);
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""},
                             CuePoint{CuePoint::Kind::Memory, 0, 30.0, "", ""}});
        r.format = "rekordbox";
        Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""}});
        e.format = "engine";
        e.cueTimelineShiftMs = 51.18;
        e.engineCueWriteShiftMs = 51.18;
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        for (const auto &cue : plan.cuesToApply) {
            assert(cue.kind != CuePoint::Kind::Memory && "a memory cue inside the lead-in is never the main cue");
        }
        assert(!engineCanHoldMemoryCue(CuePoint{CuePoint::Kind::Memory, 0, 30.0, "", ""}, 51.18));
        assert(engineCanHoldMemoryCue(CuePoint{CuePoint::Kind::Memory, 0, 60.0, "", ""}, 51.18));

        Track r2 = r;
        r2.cues.push_back(CuePoint{CuePoint::Kind::Memory, 0, 60000.0, "", ""});
        auto onto = SyncPlanner::plan(SyncMatch{r2, e}, now, now);
        std::vector<double> mains;
        for (const auto &cue : onto.cuesToApply) {
            if (cue.kind == CuePoint::Kind::Memory) {
                mains.push_back(cue.positionMs);
            }
        }
        assert((mains == std::vector<double>{60000.0}) && "the main cue is the earliest past the lead-in");
        std::cout << "case (a memory cue inside the MP3 lead-in is never planned as the main cue) OK\n";
        MatchingPolicy::reset();
    }

    // The same on a row Engine's rekordbox import left unplayed: the
    // reader added nothing to its cues (cueTimelineShiftMs 0), but the
    // writer still takes the file's 51.18 ms off whatever it writes there
    // (Track::engineCueWriteShiftMs). A memory cue at 20 ms is never
    // planned as the main cue, which the writer would leave out.
    {
        MatchingPolicy::set(MatchingPolicy::DefaultExactMatchSeconds, MatchingPolicy::DefaultCompareAudioSeconds,
                            false);
        const CuePoint early{CuePoint::Kind::Memory, 0, 20.0, "", ""};
        Track r = makeTrack("r1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""}, early});
        r.format = "rekordbox";
        Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#FF0000", ""}});
        e.format = "engine";
        e.engineCuesOnRekordboxTimeline = true;
        e.cueTimelineShiftMs = 0.0;
        e.engineCueWriteShiftMs = 51.18;
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        for (const auto &cue : plan.cuesToApply) {
            assert(cue.kind != CuePoint::Kind::Memory && "the 20 ms cue is never the main cue on a marked row");
        }
        // As a memory cue inside an unmarked row's lead-in: it takes a free
        // pad, like one at 0:00, rather than being planned as a main cue
        // the writer would drop.
        const bool onAPad = std::any_of(plan.cuesToApply.begin(), plan.cuesToApply.end(), [](const CuePoint &c) {
            return c.kind == CuePoint::Kind::Hot && c.positionMs == 20.0;
        });
        assert(onAPad && "it takes a pad, as on an unmarked row");
        std::cout << "case (a marked row: the plan takes the writer's shift, not the reader's) OK\n";
        MatchingPolicy::reset();
    }

    // WHALESHARK2, "Voices In My Head": rekordbox has five hot cues and a
    // memory cue under hot cue 3; Engine has the five pads and that main
    // cue. In sync, not "give the marker pad 6".
    {
        std::vector<CuePoint> five = {CuePoint{CuePoint::Kind::Hot, 1, 11333.0, "#00FF00", ""},
                                      CuePoint{CuePoint::Kind::Hot, 2, 26332.0, "#00FF00", ""},
                                      CuePoint{CuePoint::Kind::Hot, 3, 52583.0, "#00FF00", ""},
                                      CuePoint{CuePoint::Kind::Hot, 4, 97583.0, "#00FF00", ""},
                                      CuePoint{CuePoint::Kind::Hot, 5, 127583.0, "#00FF00", ""}};
        Track r = makeTrack("r1", "song.mp3", 146.0, five);
        r.cues.push_back(CuePoint{CuePoint::Kind::Memory, 0, 52583.0, "#000000", ""});
        r.format = "rekordbox";
        Track e = makeTrack("e1", "song.mp3", 146.0, five);
        e.cues[1].positionMs = 26331.0;  // a millisecond of rounding
        e.cues.push_back(CuePoint{CuePoint::Kind::Memory, 0, 52583.0, "", ""});
        e.format = "engine";
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent && "the marker is on pad 3 already");
        std::cout << "case (a marker under a hot cue is in sync, not a sixth pad) OK\n";
    }

    // WHALESHARK2, 2026-10-02: an Engine-only third copy of a track, with
    // its file on the stick, matched OneLibrary's row for a different copy
    // by title and artist, and the sync wrote one file's cues onto the
    // other. A row whose file is present is that file: no name fallback.
    {
        Track engineOnly = makeTrack("e462", "10_song.mp3", 349.0, {CuePoint{CuePoint::Kind::Hot, 1, 30251.0, "", ""}},
                                     "Too Little Too Late (feat. Underworld)", "Joris Voorn, Underworld");
        engineOnly.filePath = "/stick/Contents/10_song.mp3";
        engineOnly.fileSizeBytes = 9'000'000;
        Track other = makeTrack("ol302", "28_song.mp3", 349.0, {}, "Too Little Too Late (feat. Underworld)",
                                "Joris Voorn, Underworld");
        other.filePath = "/stick/Contents/28_song.mp3";
        other.fileSizeBytes = 9'100'000;
        assert(TrackMatcher::match({engineOnly}, {other}).empty() && "a present file is never matched by name");

        // The fallback stays for a row that cannot be found by its file:
        // the committed fixture has catalogs and no audio.
        Track noAudio = engineOnly;
        noAudio.fileSizeBytes = 0;
        assert(TrackMatcher::match({noAudio}, {other}).size() == 1 && "no file behind the path: matched by name");
        std::cout << "case (a row whose file is on the stick is not matched to another file by name) OK\n";

        // The same two rows across libraries are the same song under two
        // paths, and must match: a track stored from one stick against
        // another stick's copy is what Metadata Backup and Restore do, and
        // is the matcher's default. afa3dbdb applied the one-stick rule
        // here too and halved what Restore could match.
        assert(matchTracks({engineOnly}, {other}).size() == 1 && "across libraries a name still matches");
        assert(matchTracks({engineOnly}, {other}, MatchScope::OneStick).empty());
        std::cout << "case (across libraries the same rows match by name) OK\n";
    }

    // #86: one file under two letter cases (SHAKEDOWN_8's "Akki (De)" in
    // OneLibrary, "AKKI (DE)" on the stick and in Engine). The key says
    // where to look, the filesystem whether it is one file; anything a
    // shared key cannot settle is left unpaired, never picked.
    {
        const auto lower = [](const std::string &path) {
            std::string key = path;
            for (char &c : key) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return key;
        };
        const auto row = [](const std::string &id, const std::string &path) {
            Track t = makeTrack(id, path.substr(path.rfind('/') + 1), 300.0, {}, "Midnight", "Akki (DE)");
            t.filePath = path;
            t.fileSizeBytes = 8'000'000;  // present: no name fallback
            return t;
        };
        const std::string mixed = "/stick/Contents/Akki (De)/Midnight/01 Midnight.mp3";
        const std::string upper = "/stick/Contents/AKKI (DE)/Midnight/01 Midnight.mp3";
        const std::string other = "/stick/Contents/akki (de)/Midnight/01 Midnight.mp3";
        const StickFiles fat{lower, [](const std::string &, const std::string &) { return true; }};
        const StickFiles caseSensitive{lower, [](const std::string &, const std::string &) { return false; }};

        assert(TrackMatcher::match({row("ol1", mixed)}, {row("e1", upper)}).empty() && "the exact path alone: apart");
        assert(TrackMatcher::match({row("ol1", mixed)}, {row("e1", upper)}, &fat).size() == 1
               && "one file on FAT: paired");
        assert(TrackMatcher::match({row("ol1", mixed)}, {row("e1", upper)}, &caseSensitive).empty()
               && "two files on a case-sensitive filesystem: apart");

        // Two Engine rows under the key: which one is a guess.
        assert(TrackMatcher::match({row("ol1", mixed)}, {row("e1", upper), row("e2", other)}, &fat).empty());
        // Two rows on the `a` side, one exactly Engine's: that one pairs,
        // and the other does not take the same Engine row a second time.
        const auto twoA = std::vector<Track>{row("ol1", mixed), row("ol2", upper)};
        const auto paired = TrackMatcher::match(twoA, {row("e1", upper)}, &fat);
        assert(paired.size() == 1 && paired[0].trackA.sourceId == "ol2");
        // Across libraries nothing changes: the key is for one stick.
        assert(matchTracks({row("ol1", mixed)}, {row("e1", upper)}, MatchScope::AcrossLibraries).size() == 1
               && "across libraries the name matched it already");
        std::cout << "case (one file in two letter cases pairs only where the filesystem says so, #86) OK\n";
    }

    // ---- Every conflict says why (2026-10-04) -------------------------
    const auto hot = [](int pad, double ms) { return CuePoint{CuePoint::Kind::Hot, pad, ms, "", ""}; };
    const auto memory = [](double ms) { return CuePoint{CuePoint::Kind::Memory, 0, ms, "", ""}; };
    const auto side = [](const char *format, double bpm, std::vector<CuePoint> cues) {
        Track t = makeTrack(std::string(format) + "1", "song.mp3", 300.0, std::move(cues));
        t.format = format;
        t.bpm = bpm;
        return t;
    };

    // The tolerance is half a beat: 234 ms at 128 BPM. 230 ms apart is one
    // cue on one beat; 240 ms is nearer the next beat, and the DJ is shown
    // the offset.
    {
        auto same = SyncPlanner::plan(SyncMatch{side("rekordbox", 128.0, {hot(1, 30000.0)}),
                                                side("engine", 128.0, {hot(1, 30230.0)})},
                                      now, now);
        assert(same.kind == SyncPlan::Kind::AlreadyConsistent && "230 ms at 128 BPM is one cue");
        assert(std::abs(same.positionToleranceMs - 30000.0 / 128.0) < 1e-9);
        auto apart = SyncPlanner::plan(SyncMatch{side("rekordbox", 128.0, {hot(1, 30000.0)}),
                                                 side("engine", 128.0, {hot(1, 30240.0)})},
                                       now, now);
        assert(apart.needsChoice && apart.reason == SyncPlan::Reason::SamePadApart);
        assert(apart.reasonText
               == "Pad 1 is 240 ms apart (more than half a beat at 128 BPM): rekordbox 0:30.000, Engine DJ 0:30.240");
        // The brief's own example, at 124 BPM.
        auto example = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(1, 30765.0)}),
                                                   side("engine", 124.0, {hot(1, 30251.0)})},
                                         now, now);
        assert(example.reasonText
               == "Pad 1 is 514 ms apart (more than half a beat at 124 BPM): rekordbox 0:30.765, Engine DJ 0:30.251");
        std::cout << "case (230 ms at 128 BPM is the same cue, 240 ms is a choice that shows the offset) OK\n";
    }

    // Without a tempo both sides agree on, the fallback is 60 ms, which
    // still holds every measured rounding: 1 ms (Engine's sample offsets)
    // and 52 ms (two MP3 frames of decoder delay) are the same cue. 60 ms
    // is two cues there, but half a beat of either tempo would have made
    // it one, so it is a choice that says why.
    {
        for (const double offset : {1.0, 52.0}) {
            auto plan = SyncPlanner::plan(SyncMatch{side("rekordbox", 128.0, {hot(1, 30000.0)}),
                                                    side("engine", 126.0, {hot(1, 30000.0 + offset)})},
                                          now, now);
            assert(plan.kind == SyncPlan::Kind::AlreadyConsistent && "a measured rounding is the same cue");
            assert(plan.positionToleranceMs == CueFallbackToleranceMs);
        }
        auto sixty = SyncPlanner::plan(SyncMatch{side("rekordbox", 128.0, {hot(1, 30000.0)}),
                                                 side("engine", 126.0, {hot(1, 30060.0)})},
                                       now, now);
        assert(sixty.kind == SyncPlan::Kind::Conflict && sixty.needsChoice);
        assert(sixty.reason == SyncPlan::Reason::TempoUnsure);
        // The pad and the distance stay in front of the tempo's reason.
        assert(sixty.reasonText
               == "Pad 1 is 60 ms apart: rekordbox 0:30.000, Engine DJ 0:30.060. Tempos differ (128.0 vs 126.0), so cues "
                  "within half a beat cannot be matched; 60 ms was used");
        assert(sixty.direction == SyncPlan::Direction::None && !sixty.cuesIfAWins.empty() && !sixty.cuesIfBWins.empty());

        auto noTempo = SyncPlanner::plan(SyncMatch{side("rekordbox", 0.0, {hot(1, 30000.0)}),
                                                   side("engine", 126.0, {hot(1, 30100.0)})},
                                         now, now);
        assert(noTempo.reason == SyncPlan::Reason::TempoUnsure);
        assert(noTempo.reasonText
               == "Pad 1 is 100 ms apart: rekordbox 0:30.000, Engine DJ 0:30.100. rekordbox has no tempo for this track, "
                  "so cues within half a beat cannot be matched; 60 ms was used");
        auto neither = SyncPlanner::plan(SyncMatch{side("rekordbox", 0.0, {hot(1, 30000.0)}),
                                                   side("engine", 0.0, {hot(1, 30100.0)})},
                                         now, now);
        assert(neither.reasonText
               == "Pad 1 is 100 ms apart: rekordbox 0:30.000, Engine DJ 0:30.100. Neither side has a tempo for this "
                  "track, so cues within half a beat cannot be matched; 60 ms was used");
        // A tempo no track has is no tempo: two sides "agreeing" on 1 BPM
        // would make half a beat 30 seconds.
        auto garbage = SyncPlanner::plan(SyncMatch{side("rekordbox", 1.0, {hot(1, 30000.0)}),
                                                   side("engine", 1.0, {hot(1, 40000.0)})},
                                         now, now);
        assert(garbage.positionToleranceMs == CueFallbackToleranceMs && garbage.needsChoice);
        // And it is called out of range, not missing.
        auto fast = SyncPlanner::plan(SyncMatch{side("rekordbox", 320.0, {hot(1, 30000.0)}),
                                                side("engine", 0.0, {hot(1, 30100.0)})},
                                      now, now);
        assert(fast.reasonText
               == "Pad 1 is 100 ms apart: rekordbox 0:30.000, Engine DJ 0:30.100. rekordbox's tempo (320.0) is out of "
                  "range and Engine DJ has no tempo for this track, so cues within half a beat cannot be matched; 60 ms "
                  "was used");

        // Where no half beat could have mattered the reason is the
        // difference itself, not the tempo: 700 ms is more than half a
        // beat at the one tempo named, and a pad 4 s away is another cue.
        auto farOne = SyncPlanner::plan(SyncMatch{side("rekordbox", 128.0, {hot(1, 30000.0)}),
                                               side("engine", 0.0, {hot(1, 30700.0)})},
                                     now, now);
        assert(farOne.reason == SyncPlan::Reason::SamePadApart);
        assert(farOne.reasonText == "Pad 1 is 700 ms apart: rekordbox 0:30.000, Engine DJ 0:30.700");
        auto other = SyncPlanner::plan(SyncMatch{side("rekordbox", 128.0, {hot(1, 30000.0)}),
                                                 side("engine", 126.0, {hot(1, 34000.0)})},
                                       now, now);
        assert(other.reason == SyncPlan::Reason::PadsDiffer);
        std::cout << "case (no agreed tempo: 1 and 52 ms are one cue, 60 ms is a choice saying why) OK\n";
    }

    // Pads differ: one line naming the pads, three at most, then a count.
    {
        auto plan = SyncPlanner::plan(
            // (pad 5 on rekordbox's side: an Engine pad over an empty one
            // of rekordbox's is no difference, engineCuesOverEmptyPads)
            SyncMatch{side("rekordbox", 124.0,
                           {hot(1, 10000.0), hot(2, 20000.0), hot(3, 67751.0), hot(4, 90000.0), hot(5, 120000.0)}),
                      side("engine", 124.0, {hot(1, 15000.0), hot(3, 30251.0), hot(4, 95000.0)})},
            now, now);
        assert(plan.reason == SyncPlan::Reason::PadsDiffer);
        assert(plan.reasonText
               == "Pad 1: rekordbox 0:10.000, Engine DJ 0:15.000; Pad 2: rekordbox 0:20.000, Engine DJ empty; "
                  "Pad 3: rekordbox 1:07.751, Engine DJ 0:30.251; and 2 more pads differ");
        auto one = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(3, 67751.0)}),
                                               side("engine", 124.0, {hot(3, 30251.0)})},
                                     now, now);
        assert(one.reasonText == "Pad 3: rekordbox 1:07.751, Engine DJ 0:30.251");
        std::cout << "case (pads that differ are named, with both positions) OK\n";
    }

    // Loop vs cue: the same pad and place, a loop on one side. It used to
    // read as the same cue.
    {
        CuePoint loop = hot(2, 30000.0);
        loop.isLoop = true;
        loop.loopEndMs = 37742.0;
        auto plan = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(1, 1000.0), hot(2, 30000.0)}),
                                                side("engine", 124.0, {hot(1, 1000.0), loop})},
                                      now, now);
        assert(plan.needsChoice && plan.reason == SyncPlan::Reason::LoopVsCue);
        assert(plan.reasonText == "Pad 2 is a loop on Engine DJ and a cue on rekordbox (0:30.000)");

        // WHALESHARK2, "Roam Zwei": Engine's pad 1 holds a cue and a loop,
        // OneLibrary's only the cue, 52 ms off. The cue is the same cue;
        // what differs is the loop, and the reason says so rather than
        // showing two cues 52 ms apart.
        CuePoint engineLoop = hot(1, 23051.0);
        engineLoop.isLoop = true;
        auto roam = SyncPlanner::plan(
            SyncMatch{side("engine", 132.0, {hot(1, 49486.0), engineLoop, hot(2, 56545.0)}),
                      side("onelibrary", 132.0, {hot(1, 49538.0), hot(2, 56545.0)})},
            now, now);
        // Since 2026-10-10 OneLibrary holding no loop on a pad Engine holds
        // one on is no choice: Engine's loop goes onto OneLibrary
        // (engineCuesOverEmptyPads). Since #516 not beside OneLibrary's hot
        // cue 1, which a player would show alone, but onto pad 3, the first
        // pad free in both.
        assert(!roam.needsChoice && roam.reason == SyncPlan::Reason::EngineOverEmptyPad);
        assert(roam.direction == SyncPlan::Direction::ToB);
        assert(roam.reasonText == "OneLibrary has nothing on pad 3; Engine DJ's loop at 0:23.051 goes back");
        assert(roam.padNote == "Pad 1 loop goes onto pad 3 in OneLibrary: pad 1 holds a hot cue there.");

        // A loop and a cue at different starts name both.
        CuePoint lateLoop = hot(2, 30040.0);
        lateLoop.isLoop = true;
        auto both = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(2, 30000.0)}),
                                                side("engine", 124.0, {lateLoop})},
                                      now, now);
        assert(both.reasonText == "Pad 2 is a loop on Engine DJ and a cue on rekordbox (rekordbox 0:30.000, Engine DJ 0:30.040)");

        // A second cue on a pad is compared too, not hidden behind the
        // first: two cues on pad 1 against one is a difference.
        auto doubled = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(1, 10000.0), hot(1, 40000.0)}),
                                                   side("onelibrary", 124.0, {hot(1, 10000.0)})},
                                         now, now);
        assert(doubled.kind == SyncPlan::Kind::Conflict && doubled.needsChoice);
        assert(doubled.reasonText == "Pad 1: rekordbox 0:40.000, OneLibrary no cue");
        // The cue named is the one without a counterpart, not the one that
        // shares its index with the other side's.
        auto extra = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(1, 10000.0), hot(1, 40000.0)}),
                                                 side("onelibrary", 124.0, {hot(1, 40000.0)})},
                                       now, now);
        assert(extra.reasonText == "Pad 1: rekordbox 0:10.000, OneLibrary no cue");

        // A memory loop is not the memory cue at its start: the side
        // lacking the loop receives it, and one write settles the pair.
        CuePoint memoryLoop = memory(10000.0);
        memoryLoop.isLoop = true;
        Track withLoop = side("rekordbox", 124.0, {hot(1, 1000.0), memory(10000.0), memoryLoop});
        Track withoutLoop = side("onelibrary", 124.0, {hot(1, 1000.0), memory(10000.0)});
        auto gainsLoop = SyncPlanner::plan(SyncMatch{withLoop, withoutLoop}, now, now);
        assert(gainsLoop.direction == SyncPlan::Direction::ToB);
        withoutLoop.cues = gainsLoop.cuesToApply;
        assert(SyncPlanner::plan(SyncMatch{withLoop, withoutLoop}, now, now).kind == SyncPlan::Kind::AlreadyConsistent
               && "the write carried the loop; no write that changes nothing");

        // Two memory cues half a beat apart are two cues between catalogs
        // that both hold memory cues: the side with one gains the other.
        Track two = side("rekordbox", 128.0, {hot(1, 1000.0), memory(60000.0), memory(60100.0)});
        Track one = side("onelibrary", 128.0, {hot(1, 1000.0), memory(60000.0)});
        auto gainsSecond = SyncPlanner::plan(SyncMatch{two, one}, now, now);
        assert(gainsSecond.direction == SyncPlan::Direction::ToB && "the side with one is written, not the one with both");
        one.cues = gainsSecond.cuesToApply;
        assert(SyncPlanner::plan(SyncMatch{two, one}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);

        // Of two memory cues less than a beat apart, the pairing must not
        // let the nearer one lose its counterpart to a farther one (#251):
        // pair the nearest first, and each cue is used once.
        {
            Track rbx = side("rekordbox", 128.0, {hot(1, 1000.0), memory(4190.0)});
            Track ol = side("onelibrary", 128.0, {hot(1, 1000.0), memory(4000.0), memory(4200.0)});
            for (const SyncPlan &plan : {SyncPlanner::plan(SyncMatch{rbx, ol}, now, now),
                                         SyncPlanner::plan(SyncMatch{ol, rbx}, now, now)}) {
                for (const std::vector<CuePoint> *cues : {&plan.cuesIfAWins, &plan.cuesIfBWins}) {
                    std::size_t memoryCount = 0;
                    bool has4000 = false;
                    for (const CuePoint &cue : *cues) {
                        if (cue.kind == CuePoint::Kind::Memory) {
                            ++memoryCount;
                            has4000 = has4000 || std::abs(cue.positionMs - 4000.0) < 1.0;
                        }
                    }
                    assert(memoryCount == 2 && "both memory cues are carried, whichever side wins");
                    assert(has4000 && "the cue at 4.000 s is copied too");
                }
            }
            // After the plan is applied the way a Sync applies it, the
            // next Sync calls both sides equal.
            Track rbx2 = side("rekordbox", 128.0, {hot(1, 1000.0), memory(4190.0)});
            Track ol2 = side("onelibrary", 128.0, {hot(1, 1000.0), memory(4000.0), memory(4200.0)});
            const SyncPlan plan = SyncPlanner::plan(SyncMatch{rbx2, ol2}, now, now);
            assert(plan.direction == SyncPlan::Direction::ToA && "rekordbox lacks the cue at 4.000 s");
            rbx2.cues = plan.cuesToApply;
            assert(SyncPlanner::plan(SyncMatch{rbx2, ol2}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
        }

        const auto memoryCount = [](const std::vector<CuePoint> &cues) {
            return static_cast<std::size_t>(std::count_if(cues.begin(), cues.end(), [](const CuePoint &c) {
                return c.kind == CuePoint::Kind::Memory;
            }));
        };

        // Nearest-first must not pair fewer cues than list order did: every
        // cue left without a partner is written as an extra cue (#251
        // follow-up). rekordbox 4100 and 4300 against OneLibrary 3900, 4190
        // and 9000: nearest first gives 4190 the 4100, so 3900 and 4300 stay
        // alone and four memory cues are written; in list order 3900 takes
        // 4100 and 4190 takes 4300, and one Sync settles it with 3.
        for (const bool rbxFirst : {true, false}) {
            Track rbx = side("rekordbox", 128.0, {hot(1, 1000.0), memory(4100.0), memory(4300.0)});
            Track ol = side("onelibrary", 128.0, {hot(1, 1000.0), memory(3900.0), memory(4190.0), memory(9000.0)});
            const SyncMatch match = rbxFirst ? SyncMatch{rbx, ol} : SyncMatch{ol, rbx};
            const SyncPlan plan = SyncPlanner::plan(match, now, now);
            for (const std::vector<CuePoint> *cues : {&plan.cuesIfAWins, &plan.cuesIfBWins}) {
                assert(memoryCount(*cues) == 3 && "three memory cues, not four: both pairs were made");
            }
            assert(plan.direction != SyncPlan::Direction::None && "one side only lacks a cue");
            Track appliedA = match.trackA;
            Track appliedB = match.trackB;
            if (plan.direction == SyncPlan::Direction::ToA) {
                appliedA.cues = plan.cuesToApply;
            } else {
                appliedB.cues = plan.cuesToApply;
            }
            assert(SyncPlanner::plan(SyncMatch{appliedA, appliedB}, now, now).kind == SyncPlan::Kind::AlreadyConsistent
                   && "one sync settles it");
        }

        // The same with a hot cue pad differing, so the plan is a choice:
        // each outcome still holds two memory cues, not three.
        for (const bool rbxFirst : {true, false}) {
            Track rbx = side("rekordbox", 128.0, {hot(1, 1000.0), hot(2, 20000.0), memory(4100.0), memory(4300.0)});
            Track ol = side("onelibrary", 128.0, {hot(1, 1000.0), hot(2, 20500.0), memory(3900.0), memory(4190.0)});
            const SyncMatch match = rbxFirst ? SyncMatch{rbx, ol} : SyncMatch{ol, rbx};
            const SyncPlan plan = SyncPlanner::plan(match, now, now);
            assert(plan.needsChoice && "the differing pad is a choice");
            for (const std::vector<CuePoint> *cues : {&plan.cuesIfAWins, &plan.cuesIfBWins}) {
                assert(memoryCount(*cues) == 2 && "two memory cues in each outcome, not three");
            }
            Track appliedA = match.trackA;
            Track appliedB = match.trackB;
            appliedB.cues = plan.cuesIfAWins;  // A wins
            assert(SyncPlanner::plan(SyncMatch{appliedA, appliedB}, now, now).kind == SyncPlan::Kind::AlreadyConsistent
                   && "one sync settles it");
        }
        std::cout << "case (a loop against a cue on one pad is a choice) OK\n";
    }

    // A loop's out point is compared too (#60 follow-up). The same loop
    // on one pad, its end moved on one side by more than half a beat: its
    // length changed, nothing says which side is right, and it is a choice
    // with its own reason. It used to be neither synced nor flagged.
    {
        const auto loopOn = [&](int pad, double start, double end) {
            CuePoint cue = hot(pad, start);
            cue.isLoop = true;
            cue.loopEndMs = end;
            return cue;
        };
        auto plan = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(1, 1000.0), loopOn(2, 15000.0, 23265.0)}),
                                                side("engine", 124.0, {hot(1, 1000.0), loopOn(2, 15000.0, 24000.0)})},
                                      now, now);
        assert(plan.kind == SyncPlan::Kind::Conflict && plan.needsChoice);
        assert(plan.reason == SyncPlan::Reason::LoopEndsDiffer);
        assert(plan.reasonText == "Pad 2 loop ends differ: rekordbox 0:23.265, Engine DJ 0:24.000");
        assert(plan.direction == SyncPlan::Direction::None && plan.cuesToApply.empty());

        // In the pair's own order, Engine first, and between two catalogs
        // that both hold pads.
        auto engineFirst = SyncPlanner::plan(SyncMatch{side("engine", 124.0, {loopOn(2, 15000.0, 24000.0)}),
                                                       side("rekordbox", 124.0, {loopOn(2, 15000.0, 23265.0)})},
                                             now, now);
        assert(engineFirst.reasonText == "Pad 2 loop ends differ: Engine DJ 0:24.000, rekordbox 0:23.265");
        auto twoCatalogs = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {loopOn(2, 15000.0, 23265.0)}),
                                                       side("onelibrary", 124.0, {loopOn(2, 15000.0, 24000.0)})},
                                             now, now);
        assert(twoCatalogs.reason == SyncPlan::Reason::LoopEndsDiffer);
        assert(twoCatalogs.reasonText == "Pad 2 loop ends differ: rekordbox 0:23.265, OneLibrary 0:24.000");

        // Within half a beat (242 ms at 124 BPM) it is the same loop.
        auto rounded = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {loopOn(2, 15000.0, 23265.0)}),
                                                   side("engine", 124.0, {loopOn(2, 15001.0, 23317.0)})},
                                         now, now);
        assert(rounded.kind == SyncPlan::Kind::AlreadyConsistent);

        // A memory loop between two catalogs that hold memory cues: named,
        // not "changed on both sides".
        CuePoint memoryLoop = memory(10000.0);
        memoryLoop.isLoop = true;
        memoryLoop.loopEndMs = 14000.0;
        CuePoint longerMemoryLoop = memoryLoop;
        longerMemoryLoop.loopEndMs = 18000.0;
        auto memoryPlan = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(1, 1000.0), memoryLoop}),
                                                      side("onelibrary", 124.0, {hot(1, 1000.0), longerMemoryLoop})},
                                            now, now);
        assert(memoryPlan.needsChoice && memoryPlan.reason == SyncPlan::Reason::LoopEndsDiffer);
        assert(memoryPlan.reasonText == "Memory loop at 0:10.000 ends differ: rekordbox 0:14.000, OneLibrary 0:18.000");

        // Hot cues differing as well do not hide it: the union would carry
        // both lengths of the loop. Each side's own cues are the options.
        auto withHot = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(1, 1000.0), memoryLoop}),
                                                   side("onelibrary", 124.0, {hot(1, 5000.0), longerMemoryLoop})},
                                         now, now);
        assert(withHot.needsChoice && withHot.reason == SyncPlan::Reason::LoopEndsDiffer);
        assert(withHot.reasonText
               == "Memory loop at 0:10.000 ends differ: rekordbox 0:14.000, OneLibrary 0:18.000, and 1 pad differs");
        const auto loopsIn = [](const std::vector<CuePoint> &cues) {
            int n = 0;
            for (const CuePoint &cue : cues) {
                n += cue.isLoop ? 1 : 0;
            }
            return n;
        };
        assert(loopsIn(withHot.cuesIfAWins) == 1 && loopsIn(withHot.cuesIfBWins) == 1 && "never both lengths");
        auto oneSideHot = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {hot(1, 1000.0), memoryLoop}),
                                                      side("onelibrary", 124.0, {longerMemoryLoop})},
                                            now, now);
        assert(oneSideHot.needsChoice && oneSideHot.reason == SyncPlan::Reason::LoopEndsDiffer
               && "not written as the side with hot cues winning");

        // Engine holds that memory loop as a saved loop on the pad its
        // import gives it. Its end moved there: a choice, and each option
        // carries its own side's end.
        auto enginePlan = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, {memoryLoop}),
                                                      side("engine", 124.0, {loopOn(1, 10000.0, 18000.0)})},
                                            now, now);
        assert(enginePlan.needsChoice && enginePlan.reason == SyncPlan::Reason::LoopEndsDiffer);
        assert(enginePlan.reasonText == "Pad 1 loop ends differ: rekordbox 0:14.000, Engine DJ 0:18.000");
        const auto endOf = [](const std::vector<CuePoint> &cues) {
            for (const CuePoint &cue : cues) {
                if (cue.isLoop) {
                    return cue.loopEndMs;
                }
            }
            return -1.0;
        };
        assert(endOf(enginePlan.cuesIfAWins) == 14000.0 && "rekordbox's way writes its end onto Engine DJ's pad");
        assert(endOf(enginePlan.cuesIfBWins) == 18000.0 && "Engine DJ's way gives rekordbox's memory loop Engine DJ's end");
        // On a pad the import would not have given it (pad 5, where the
        // import uses pad 2), it is still a loop whose end moved, asked
        // about as such rather than as "memory cue or hot cue".
        auto uncertainPad = SyncPlanner::plan(
            SyncMatch{side("rekordbox", 124.0, {hot(1, 1000.0), memoryLoop}),
                      side("engine", 124.0, {hot(1, 1000.0), loopOn(5, 10000.0, 18000.0)})},
            now, now);
        assert(uncertainPad.needsChoice && uncertainPad.reason == SyncPlan::Reason::LoopEndsDiffer);
        assert(uncertainPad.reasonText == "Pad 5 loop ends differ: rekordbox 0:14.000, Engine DJ 0:18.000, and 1 more pad differs");
        // No string literal of a reason holds a dash (the UI's rule).
        for (const auto *text : {&plan.reasonText, &memoryPlan.reasonText, &enginePlan.reasonText}) {
            assert(text->find(std::string(2, '-')) == std::string::npos && text->find("\xE2\x80\x94") == std::string::npos);
        }
        std::cout << "case (a loop whose out point moved is a choice, with its reason) OK\n";
    }

    // Both sides changed: each has a memory cue the other lacks. An
    // addition here or a removal there; only a clock could say, and none
    // is asked, whichever way the times point.
    for (const bool aIn2017 : {true, false}) {
        Track a = side("rekordbox", 124.0, {hot(1, 1000.0), memory(10000.0), memory(20000.0)});
        Track b = side("onelibrary", 124.0, {hot(1, 1000.0), memory(10000.0), memory(30000.0)});
        a.metadataModifiedAt = aIn2017 ? 1'500'000'000 : 1'790'000'000;
        b.metadataModifiedAt = aIn2017 ? 1'790'000'000 : 1'500'000'000;
        auto plan = aIn2017 ? SyncPlanner::plan(SyncMatch{a, b}, now - hours(24 * 365 * 9), now)
                            : SyncPlanner::plan(SyncMatch{a, b}, now, now - hours(24 * 365 * 9));
        assert(plan.kind == SyncPlan::Kind::Conflict && plan.needsChoice);
        assert(plan.direction == SyncPlan::Direction::None && plan.cuesToApply.empty());
        assert(plan.reason == SyncPlan::Reason::BothChanged);
        assert(plan.reasonText == "Changed on both sides; the stick's clocks cannot say which is newer");
        // A side that only lacks something still just receives it.
        Track c = side("onelibrary", 124.0, {hot(1, 1000.0), memory(10000.0)});
        auto gains = SyncPlanner::plan(SyncMatch{a, c}, now, now);
        assert(!gains.needsChoice && gains.direction == SyncPlan::Direction::ToB);
    }
    std::cout << "case (memory cues changed on both sides are a choice, whatever the clocks say) OK\n";

    // Engine pads at rekordbox's memory cues. Engine DJ's older import put
    // them on the free pads in time order, and on WHALESHARK2 shifted MP3s
    // by 52 ms ("Desire"): that measured shape is the memory cues, in sync.
    {
        Track r = side("rekordbox", 124.0, {hot(1, 1000.0), hot(2, 20000.0), memory(60000.0), memory(90000.0)});
        Track e = side("engine", 124.0, {hot(1, 1052.0), hot(2, 20052.0), hot(3, 60052.0), hot(4, 90052.0),
                                         memory(60052.0)});
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent && "the import's own pads, 52 ms late, are in sync");

        // The same pads swapped: not what the import does. A translation,
        // or two hot cues the DJ set there? Asked.
        Track swapped = side("engine", 124.0, {hot(1, 1000.0), hot(2, 20000.0), hot(4, 60000.0), hot(3, 90000.0),
                                               memory(60000.0)});
        auto asked = SyncPlanner::plan(SyncMatch{r, swapped}, now, now);
        assert(asked.needsChoice && asked.reason == SyncPlan::Reason::EngineMemoryOrHotCue);
        assert(asked.reasonText
               == "Engine DJ pads 4 and 3 sit where rekordbox has memory cues (1:00.000, 1:30.000); "
                  "translated memory cues or new hot cues?");

        // An Engine pad at a memory cue on a pad rekordbox's own hot cue
        // holds elsewhere: the brief's case.
        Track r2 = side("rekordbox", 123.0, {hot(1, 1000.0), hot(2, 140000.0), memory(9904.0)});
        Track e2 = side("engine", 123.0, {hot(1, 1000.0), hot(2, 9904.0), memory(9904.0)});
        auto pad2 = SyncPlanner::plan(SyncMatch{r2, e2}, now, now);
        assert(pad2.needsChoice && pad2.reason == SyncPlan::Reason::EngineMemoryOrHotCue);
        // Engine's answer takes rekordbox's pad 2 (2:20) off, and says so
        // (#333).
        assert(pad2.reasonText
               == "Engine DJ pad 2 sits where rekordbox has a memory cue (0:09.904); a translated memory cue or a new "
                  "hot cue? If Engine DJ wins, rekordbox's pad 2 (2:20.000) goes.");
        // Either answer settles it: rekordbox's puts the memory cue on the
        // import's pad and pad 2 back; Engine's makes pad 2 a hot cue on
        // rekordbox too, and the next sync is a plain copy.
        Track e2After = e2;
        e2After.cues = pad2.cuesIfAWins;
        assert(SyncPlanner::plan(SyncMatch{r2, e2After}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
        Track r2After = r2;
        r2After.cues = pad2.cuesIfBWins;
        auto next = SyncPlanner::plan(SyncMatch{r2After, e2}, now, now);
        assert(!next.needsChoice);
        if (next.direction != SyncPlan::Direction::None) {
            e2.cues = next.cuesToApply;
        }
        assert(SyncPlanner::plan(SyncMatch{r2After, e2}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);

        // Two memory cues closer than half a beat: the import gives the
        // earlier one pad 1 (and the later none, as "on a pad already").
        // Engine's pad 1 between them is that translation, whichever of
        // the two rekordbox lists first; nothing to ask.
        Track close = side("rekordbox", 128.0, {memory(60150.0), memory(60000.0)});
        Track closeE = side("engine", 128.0, {hot(1, 60100.0), memory(60000.0)});
        assert(SyncPlanner::plan(SyncMatch{close, closeE}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);

        // A second pad for the marker under hot cue 3 ("Voices In My Head"
        // with the duplicate the old translation made): asked, not taken.
        Track voicesR = side("rekordbox", 124.0, {hot(3, 52583.0), memory(52583.0)});
        Track voicesE = side("engine", 124.0, {hot(3, 52583.0), hot(6, 52583.0), memory(52583.0)});
        auto voices = SyncPlanner::plan(SyncMatch{voicesR, voicesE}, now, now);
        assert(voices.needsChoice && voices.reason == SyncPlan::Reason::EngineMemoryOrHotCue);
        std::cout << "case (Engine DJ pads at memory cues: the import's shape is in sync, any other is asked) OK\n";
    }

    // rekordbox's export puts a cue at 0:00 on almost every track
    // (2026-10-10). On a pad where Engine holds a real cue it is export
    // noise over Engine's cue: never a choice, and Engine's cue goes back
    // onto rekordbox over it, the plan's one reason saying so.
    {
        MatchingPolicy::reset();
        const Track r = side("rekordbox", 124.0, {hot(1, 10000.0), hot(3, 0.0)});
        const Track e = side("engine", 124.0, {hot(1, 10000.0), hot(3, 67751.0)});
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToA
               && "a 0:00 pad over Engine DJ's cue is a write onto rekordbox, not a choice");
        assert(plan.kind == SyncPlan::Kind::Conflict);
        assert(plan.reason == SyncPlan::Reason::StartCueOverEngine);
        assert(plan.reasonText
               == "rekordbox's export put a cue at 0:00 on pad 3 over the cue Engine DJ has at 1:07.751; Engine DJ's goes "
                  "back");
        assert(plan.cuesToApply.size() == 2);
        for (const CuePoint &cue : plan.cuesToApply) {
            assert(cue.kind == CuePoint::Kind::Hot);
            assert(cue.positionMs == (cue.hotCueNumber == 1 ? 10000.0 : 67751.0) && "Engine DJ's cue replaces 0:00");
        }
        // Applied, the pair is in sync: the next plan writes nothing.
        Track written = r;
        written.cues = plan.cuesToApply;
        const auto again = SyncPlanner::plan(SyncMatch{written, e}, now, now);
        assert(again.kind == SyncPlan::Kind::AlreadyConsistent && again.direction == SyncPlan::Direction::None);
        // Engine named first: the same, toward B.
        const auto reversed = SyncPlanner::plan(SyncMatch{e, r}, now, now);
        assert(!reversed.needsChoice && reversed.direction == SyncPlan::Direction::ToB);
        assert(reversed.reason == SyncPlan::Reason::StartCueOverEngine);
        std::cout << "case (rekordbox's 0:00 pad over Engine DJ's cue: Engine DJ's goes back) OK\n";

        // Two pads, and rekordbox's 0:00 cues its only pads: the plain plan
        // already writes Engine's pads onto rekordbox, and says why.
        const Track bare = side("rekordbox", 124.0, {hot(2, 300.0), hot(3, 0.0), memory(10000.0)});
        const Track pads = side("engine", 124.0, {hot(1, 10000.0), hot(2, 30000.0), hot(3, 67751.0), memory(10000.0)});
        const auto two = SyncPlanner::plan(SyncMatch{bare, pads}, now, now);
        assert(!two.needsChoice && two.direction == SyncPlan::Direction::ToA);
        assert(two.reasonText
               == "rekordbox's export put cues at 0:00 on pads 2 and 3 over the cues Engine DJ has at 0:30.000 and "
                  "1:07.751; Engine DJ's go back");
        Track bareWritten = bare;
        bareWritten.cues = two.cuesToApply;
        assert(SyncPlanner::plan(SyncMatch{bareWritten, pads}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
        std::cout << "case (several 0:00 pads over Engine DJ's cues) OK\n";

        // A real difference on another pad stays a choice; neither of its
        // writes takes Engine's cue off pad 3.
        const Track moved = side("rekordbox", 124.0, {hot(1, 20000.0), hot(3, 0.0)});
        const auto choice = SyncPlanner::plan(SyncMatch{moved, e}, now, now);
        assert(choice.needsChoice && choice.reason == SyncPlan::Reason::PadsDiffer);
        assert(choice.reasonText
                   == "Pad 1: rekordbox 0:20.000, Engine DJ 0:10.000. Choosing Engine DJ also replaces rekordbox's cue at "
                      "0:00.000 on pad 3"
               && "pad 3 is no choice, and what Engine DJ's side does there is said");
        for (const auto *cues : {&choice.cuesIfAWins, &choice.cuesIfBWins}) {
            const bool keepsPad3 = std::any_of(cues->begin(), cues->end(), [](const CuePoint &cue) {
                return cue.hotCueNumber == 3 && cue.positionMs == 67751.0;
            });
            assert(keepsPad3 && "either choice keeps Engine DJ's pad 3");
        }
        std::cout << "case (a 0:00 pad is never part of a choice) OK\n";

        // Engine holds nothing on the pad: the 0:00 cue stays ignored, not
        // copied onto Engine.
        const Track emptyPad = side("engine", 124.0, {hot(1, 10000.0)});
        const auto ignored = SyncPlanner::plan(SyncMatch{r, emptyPad}, now, now);
        assert(ignored.kind == SyncPlan::Kind::AlreadyConsistent && ignored.direction == SyncPlan::Direction::None);
        // Nor when Engine's own cue on it is junk too.
        const Track junkPad = side("engine", 124.0, {hot(1, 10000.0), hot(3, 400.0)});
        assert(SyncPlanner::plan(SyncMatch{r, junkPad}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
        std::cout << "case (a 0:00 pad where Engine DJ has none stays ignored) OK\n";

        // A memory cue at 0:00 has no pad: junk under the policy, ignored
        // as before, never written over or copied. Pad 3 is empty on
        // rekordbox's side, which was a choice ("Pad 3: rekordbox empty,
        // Engine 1:07.751") until 2026-10-10; an empty rekordbox pad never
        // beats an Engine cue, so Engine's goes onto rekordbox.
        const Track memoryAtStart = side("rekordbox", 124.0, {hot(1, 10000.0), memory(0.0)});
        const auto mem = SyncPlanner::plan(SyncMatch{memoryAtStart, e}, now, now);
        assert(!mem.needsChoice && mem.direction == SyncPlan::Direction::ToA);
        assert(mem.reason == SyncPlan::Reason::EngineOverEmptyPad);
        assert(mem.reasonText == "rekordbox has nothing on pad 3; Engine DJ's cue at 1:07.751 goes back");
        Track memWritten = memoryAtStart;
        memWritten.cues = mem.cuesToApply;
        assert(SyncPlanner::plan(SyncMatch{memWritten, e}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
        std::cout << "case (a memory cue at 0:00 is not a pad over Engine DJ's) OK\n";

        // With the preference off the 0:00 cue is a cue: the pad differs,
        // the DJ chooses, as before.
        MatchingPolicy::set(MatchingPolicy::DefaultExactMatchSeconds, MatchingPolicy::DefaultCompareAudioSeconds,
                            false);
        const auto off = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(off.needsChoice && off.reason == SyncPlan::Reason::PadsDiffer);
        assert(off.reasonText == "Pad 3: rekordbox 0:00.000, Engine DJ 1:07.751");
        assert(startCuesOverEngine(r.cues, e.cues).empty());
        MatchingPolicy::reset();
        std::cout << "case (with the preference off a 0:00 pad is a cue, as before) OK\n";
    }

    // A cue in the first second is left out of the comparison, not off the
    // track: the side a sync writes keeps its own (Reeves and No Limit on
    // the 7 December test stick, which lost pad 1).
    {
        MatchingPolicy::reset();
        const auto has = [](const std::vector<CuePoint> &cues, const CuePoint &cue) {
            return std::count_if(cues.begin(), cues.end(), [&](const CuePoint &c) {
                return c.kind == cue.kind && c.hotCueNumber == cue.hotCueNumber && c.positionMs == cue.positionMs
                    && c.comment == cue.comment && c.color == cue.color && c.isLoop == cue.isLoop;
            }) == 1;
        };
        const auto settled = [&](const Track &r, const Track &e) {
            for (const auto &match : {SyncMatch{r, e}, SyncMatch{e, r}}) {
                const auto again = SyncPlanner::plan(match, now, now);
                assert(again.direction == SyncPlan::Direction::None && !again.needsChoice && "the next sync offers nothing");
            }
        };
        const CuePoint bar{CuePoint::Kind::Hot, 1, 173.0, "#FF0017", "Intro"};

        // Reeves: the memory cue takes pad 2, not pad 1.
        {
            const Track r = side("rekordbox", 122.0, {bar, hot(6, 100000.0), memory(45000.0)});
            Track e = side("engine", 122.0, {bar, hot(6, 100000.0)});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToB);
            assert(has(plan.cuesToApply, bar) && has(plan.cuesToApply, hot(6, 100000.0)));
            assert(has(plan.cuesToApply, hot(2, 45000.0)) && plan.cuesToApply.size() == 4);
            e.cues = plan.cuesToApply;
            settled(r, e);
            // Engine as the older rule left it, the memory cue on pad 1,
            // and as Engine DJ's own import has it: in sync, not asked about.
            settled(r, side("engine", 122.0, {hot(1, 45000.0), hot(6, 100000.0), memory(45000.0)}));
            settled(r, side("engine", 122.0, {bar, hot(2, 45000.0), hot(6, 100000.0)}));
        }
        // No Limit: Engine's pad 5 goes onto rekordbox, pad 1 and the
        // memory cue at 0:00 stay there.
        {
            Track r = side("rekordbox", 141.0, {bar, memory(0.0)});
            const Track e = side("engine", 141.0, {bar, hot(5, 60000.0)});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToA);
            assert(has(plan.cuesToApply, bar) && has(plan.cuesToApply, memory(0.0)) && has(plan.cuesToApply, hot(5, 60000.0)));
            assert(plan.cuesToApply.size() == 3 && copiedCuesOf(plan).size() == 1 && "one cue is copied, two stay");
            r.cues = plan.cuesToApply;
            settled(r, e);
        }
        // Engine's cue point in the first second is not replaced by the
        // earliest memory cue.
        {
            const Track r = side("rekordbox", 122.0, {hot(6, 100000.0), memory(45000.0)});
            Track e = side("engine", 122.0, {hot(6, 100000.0), memory(286.0)});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.direction == SyncPlan::Direction::ToB && has(plan.cuesToApply, memory(286.0)));
            assert(!has(plan.cuesToApply, memory(45000.0)) && has(plan.cuesToApply, hot(1, 45000.0)));
            e.cues = plan.cuesToApply;
            settled(r, e);
        }
        // A choice about another pad: both sides' writes keep the target's
        // cue. rekordbox picked, it gets the name and colour typed there;
        // Engine's are only automatic ones (#549).
        {
            const CuePoint other{CuePoint::Kind::Hot, 1, 180.0, "#F4D338", "1.1Bars"};
            const Track r = side("rekordbox", 122.0, {bar, hot(6, 100000.0)});
            const Track e = side("engine", 122.0, {other, hot(6, 120000.0)});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.needsChoice && plan.reasonText == "Pad 6: rekordbox 1:40.000, Engine DJ 2:00.000");
            const CuePoint otherNamed{CuePoint::Kind::Hot, 1, 180.0, "#FF0017", "Intro"};
            assert(has(plan.cuesIfAWins, otherNamed) && has(plan.cuesIfBWins, bar));
            Track written = e;
            written.cues = plan.cuesIfAWins;
            settled(r, written);
            written = r;
            written.cues = plan.cuesIfBWins;
            settled(written, e);
        }
        // Engine's early pad against a real rekordbox cue on that pad:
        // nothing says which is meant, so the DJ is asked, and either
        // answer puts that side's cue on both.
        {
            const Track r = side("rekordbox", 122.0, {hot(1, 30000.0)});
            const Track e = side("engine", 122.0, {bar});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.needsChoice && plan.reasonText == "Pad 1: rekordbox 0:30.000, Engine DJ 0:00.173");
            assert(plan.cuesIfAWins.size() == 1 && plan.cuesIfAWins[0].positionMs == 30000.0);
            assert(plan.cuesIfBWins.size() == 1 && plan.cuesIfBWins[0].positionMs == 173.0);
            Track written = e;
            written.cues = plan.cuesIfAWins;
            settled(r, written);
            written = r;
            written.cues = plan.cuesIfBWins;
            settled(written, e);
            // The two sides of the first second are one cue.
            settled(side("rekordbox", 122.0, {hot(1, 1010.0)}), side("engine", 122.0, {hot(1, 990.0)}));
            // And that cue counts: with a pad 2 that Engine lacks, the DJ
            // is asked, as for any track with hot cues on both sides.
            const auto straddling = SyncPlanner::plan(
                SyncMatch{side("rekordbox", 120.0, {hot(1, 1024.0), hot(2, 2026.0)}), side("engine", 120.0, {hot(1, 972.0)})},
                now, now);
            assert(straddling.needsChoice && straddling.reasonText == "Pad 2: rekordbox 0:02.026, Engine DJ empty");
        }
        // A rekordbox loop on that pad goes beside Engine's early cue.
        {
            CuePoint loop = hot(1, 30000.0);
            loop.isLoop = true;
            loop.loopEndMs = 34000.0;
            const Track r = side("rekordbox", 122.0, {loop});
            Track e = side("engine", 122.0, {bar});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToB);
            assert(plan.cuesToApply.size() == 2 && has(plan.cuesToApply, bar));
            e.cues = plan.cuesToApply;
            settled(r, e);
        }
        // Two rekordbox libraries, an early cue against a real cue or loop
        // on one pad: asked, whichever side has it.
        for (const bool isLoop : {false, true}) {
            CuePoint real = hot(1, 30000.0);
            real.isLoop = isLoop;
            real.loopEndMs = isLoop ? 34000.0 : 0.0;
            const Track r = side("rekordbox", 122.0, {bar});
            const Track o = side("onelibrary", 122.0, {real});
            for (const auto &match : {SyncMatch{r, o}, SyncMatch{o, r}}) {
                assert(SyncPlanner::plan(match, now, now).needsChoice);
            }
        }
        // All eight pads taken, one of them by the early cue: the memory
        // cue stays off Engine, and is not offered again.
        {
            std::vector<CuePoint> pads;
            for (int pad = 2; pad <= 8; ++pad) {
                pads.push_back(hot(pad, pad * 10000.0));
            }
            Track r = side("rekordbox", 122.0, pads);
            r.cues.push_back(bar);
            r.cues.push_back(memory(145000.0));
            Track e = side("engine", 122.0, pads);
            e.cues.push_back(bar);
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.cuesLeftOut.size() == 1 && plan.cuesLeftOut[0].positionMs == 145000.0);
            settled(r, e);
        }
        const auto loopAt = [&](int pad, double ms) {
            CuePoint loop = pad > 0 ? hot(pad, ms) : memory(ms);
            loop.isLoop = true;
            loop.loopEndMs = ms + 4000.0;
            return loop;
        };
        // Engine's early cue point stays, and a hot cue already sits at the
        // memory cue's place: nothing to write.
        settled(side("rekordbox", 120.0, {hot(1, 10000.0), memory(10000.0)}),
                side("engine", 120.0, {hot(1, 10000.0), memory(286.0)}));
        // All pads and Engine's cue point early: the same.
        {
            std::vector<CuePoint> pads;
            for (int pad = 1; pad <= 8; ++pad) {
                pads.push_back(hot(pad, 100.0 * pad));
            }
            pads.push_back(memory(286.0));
            settled(side("rekordbox", 120.0, {memory(60000.0)}), side("engine", 120.0, pads));
        }
        // One pad is left for two memory cues, and Engine has the later one
        // on it: it stays, the earlier one does not push it off.
        {
            const std::vector<CuePoint> pads{hot(1, 1100.0), hot(2, 2000.0), hot(3, 3000.0),
                                             hot(5, 5000.0), hot(6, 6000.0), hot(8, 8000.0)};
            Track r = side("rekordbox", 120.0, pads);
            r.cues.push_back(memory(20000.0));
            r.cues.push_back(memory(90000.0));
            Track e = side("engine", 120.0, pads);
            e.cues.push_back(hot(4, 173.0));
            e.cues.push_back(hot(7, 90000.0));
            settled(r, e);
        }
        // Engine's loop 1 beside an early cue on pad 1.
        {
            std::vector<CuePoint> pads;
            for (int pad = 2; pad <= 8; ++pad) {
                pads.push_back(hot(pad, 1000.0 * pad));
            }
            Track r = side("rekordbox", 120.0, pads);
            r.cues.push_back(loopAt(0, 30000.0));
            Track e = side("engine", 120.0, pads);
            e.cues.push_back(bar);
            e.cues.push_back(loopAt(1, 30000.0));
            settled(r, e);
        }
        // Two Engine pads at one memory cue: asked, as without the early cue.
        {
            const Track r = side("rekordbox", 120.0, {memory(10000.0), memory(45000.0)});
            const Track e = side("engine", 120.0, {bar, hot(2, 45000.0), hot(3, 45000.0)});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.needsChoice && plan.reason == SyncPlan::Reason::EngineMemoryOrHotCue);
        }
        // A new memory cue before one Engine has on pad 2: that one stays.
        {
            const Track r = side("rekordbox", 120.0, {memory(10000.0), memory(45000.0)});
            Track e = side("engine", 120.0, {bar, hot(2, 45000.0)});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToB);
            assert(has(plan.cuesToApply, bar) && has(plan.cuesToApply, hot(2, 45000.0)) && has(plan.cuesToApply, hot(3, 10000.0)));
            e.cues = plan.cuesToApply;
            settled(r, e);
        }
        // A question about pad 6 whose answer also replaces pad 3 says so,
        // and names the other side's cue on pad 3 too (round 4, S2: one
        // place per pad was named).
        {
            const Track r = side("rekordbox", 120.0, {hot(3, 50000.0), memory(20000.0)});
            const Track e = side("engine", 120.0, {hot(3, 173.0), hot(6, 20000.0)});
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.needsChoice && plan.reason == SyncPlan::Reason::EngineMemoryOrHotCue);
            assert(plan.reasonText.find("? Choosing rekordbox also replaces Engine DJ's cue at 0:00.173 on pad 3.")
                   != std::string::npos);
            assert(plan.reasonText.ends_with("If Engine DJ wins, rekordbox's pad 3 (0:50.000) goes."));
        }
        // An Engine MP3 whose positions move on the write: a cue point
        // nearer to 0 than that stays, as near to 0 as Engine holds one.
        {
            const Track r = side("rekordbox", 122.0, {hot(6, 100000.0), memory(45000.0)});
            Track e = side("engine", 122.0, {hot(6, 100000.0), memory(10.0)});
            e.engineCueWriteShiftMs = 26.0;
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.direction == SyncPlan::Direction::ToB);
            const auto point = std::find_if(plan.cuesToApply.begin(), plan.cuesToApply.end(),
                                            [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Memory; });
            assert(point != plan.cuesToApply.end() && point->positionMs > 26.0 && point->positionMs < 27.0);
            assert(copiedCuesOf(plan).size() == 2 && "the cue point is not a copied cue");
            e.cues = plan.cuesToApply;
            settled(r, e);
        }
        std::cout << "case (a cue in the first second stays on the side a sync writes) OK\n";
    }

    // A memory cue where one of the hot cues is, and an earlier one, which
    // is Engine's cue point: one sync, then nothing is offered (#265).
    {
        MatchingPolicy::reset();
        const auto loopAt = [&](int pad, double ms) {
            CuePoint loop = pad > 0 ? hot(pad, ms) : memory(ms);
            loop.isLoop = true;
            loop.loopEndMs = ms + 4000.0;
            return loop;
        };
        const auto nothingToSync = [&](const Track &r, const Track &e) {
            for (const auto &match : {SyncMatch{r, e}, SyncMatch{e, r}}) {
                const auto plan = SyncPlanner::plan(match, now, now);
                if (plan.needsChoice || plan.direction != SyncPlan::Direction::None) {
                    return false;
                }
            }
            return true;
        };
        const Track r = side("rekordbox", 120.0, {hot(1, 10000.0), memory(5000.0), memory(10000.0)});
        Track e = side("engine", 120.0, {hot(1, 10000.0)});
        const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToB && plan.cuesToApply.size() == 3);
        e.cues = plan.cuesToApply;
        assert(nothingToSync(r, e));
        // Engine's cue point where rekordbox has nothing.
        assert(nothingToSync(side("rekordbox", 120.0, {hot(3, 20000.0), memory(20000.0)}),
                             side("engine", 120.0, {hot(3, 20000.0), memory(5000.0)})));
        // A loop is never Engine's cue point.
        assert(nothingToSync(side("rekordbox", 120.0, {loopAt(2, 20000.0), loopAt(0, 20000.0)}),
                             side("engine", 120.0, {loopAt(2, 20000.0)})));
        // No cue point on Engine yet: it still gets one.
        const auto first = SyncPlanner::plan(SyncMatch{side("rekordbox", 120.0, {hot(1, 10000.0), memory(10000.0)}),
                                                       side("engine", 120.0, {hot(1, 10000.0)})},
                                             now, now);
        assert(first.direction == SyncPlan::Direction::ToB && first.cuesToApply.size() == 2);
        std::cout << "case (a memory cue at a hot cue's place is not offered again, #265) OK\n";
    }

    // Random tracks with cues in the first second. A write nobody was asked
    // about takes no cue off the track and moves none to another pad, and
    // every track is done after a few syncs, whichever way a choice goes.
    {
        MatchingPolicy::reset();
        std::mt19937 random(262);
        const auto below = [&](int n) { return static_cast<int>(random() % static_cast<unsigned>(n)); };
        const auto settles = [&](const auto &self, const Track &r, const Track &e, int syncs) -> bool {
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            if (!plan.needsChoice && plan.direction == SyncPlan::Direction::None) {
                return true;
            }
            if (syncs == 0) {
                return false;
            }
            const auto after = [&](bool ontoEngine, const std::vector<CuePoint> &cues) {
                Track written = ontoEngine ? e : r;
                written.cues = cues;
                return ontoEngine ? self(self, r, written, syncs - 1) : self(self, written, e, syncs - 1);
            };
            if (plan.needsChoice) {
                // A track the last check holds out is done; an answer it
                // takes away is not offered.
                if (!plan.offersA && !plan.offersB) {
                    return true;
                }
                return (!plan.offersA || after(true, plan.cuesIfAWins)) && (!plan.offersB || after(false, plan.cuesIfBWins));
            }
            return after(plan.direction == SyncPlan::Direction::ToB, plan.cuesToApply);
        };
        int unasked = 0;
        int asked = 0;
        for (int round = 0; round < 20000; ++round) {
            // Places far apart, so only the same one is the same cue; but
            // for memory cues at 0:01.100, within half a beat of early ones at 0:00.900.
            const auto cueAt = [&](int pad, bool early) {
                const double ms = early ? 100.0 * (1 + below(9)) : pad == 0 && below(4) == 0 ? 1100.0 : 10000.0 * (1 + below(12));
                CuePoint cue = pad > 0 ? hot(pad, ms) : memory(ms);
                if (!early && below(6) == 0) {
                    cue.isLoop = true;
                    cue.loopEndMs = ms + 4000.0;
                }
                return cue;
            };
            const auto addHot = [&](Track &track, bool early) {
                const CuePoint cue = cueAt(1 + below(8), early);
                if (std::none_of(track.cues.begin(), track.cues.end(), [&](const CuePoint &c) {
                        return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == cue.hotCueNumber;
                    })) {
                    track.cues.push_back(cue);
                }
            };
            Track r = side("rekordbox", 120.0, {});
            for (int i = below(8); i > 0; --i) {
                addHot(r, below(5) == 0);
            }
            for (int i = below(4); i > 0; --i) {
                r.cues.push_back(cueAt(0, below(5) == 0));
            }
            // Engine as a sync left it, with early cues of its own; then
            // both sides change a little.
            Track e = side("engine", 120.0, {});
            for (int i = 1 + below(3); i > 0; --i) {
                addHot(e, true);
            }
            if (below(2) == 0) {
                e.cues.push_back(cueAt(0, true));
            }
            const auto first = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            if (first.direction == SyncPlan::Direction::ToB || first.needsChoice) {
                e.cues = first.needsChoice ? first.cuesIfAWins : first.cuesToApply;
            }
            if (below(2) == 0) {
                r.cues.push_back(cueAt(0, false));
            }
            if (below(3) == 0) {
                addHot(e, false);
            }
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            (plan.needsChoice ? asked : unasked) += 1;
            if (!plan.needsChoice && plan.direction != SyncPlan::Direction::None) {
                const bool ontoEngine = plan.direction == SyncPlan::Direction::ToB;
                for (const CuePoint &cue : (ontoEngine ? e : r).cues) {
                    // Engine's one cue point follows the earliest memory
                    // cue, and Engine's real cue goes over an early one on
                    // rekordbox's pad, which the plan says.
                    const bool early = cue.positionMs < 1000.0;
                    if ((ontoEngine && cue.kind == CuePoint::Kind::Memory && !early)
                        || (!ontoEngine && early && plan.reasonText.contains("on pad " + std::to_string(cue.hotCueNumber)))) {
                        continue;
                    }
                    assert(std::any_of(plan.cuesToApply.begin(), plan.cuesToApply.end(), [&](const CuePoint &c) {
                        return c.kind == cue.kind && c.hotCueNumber == cue.hotCueNumber && c.isLoop == cue.isLoop
                            && c.positionMs == cue.positionMs;
                    }) && "no cue is lost or moved unasked");
                }
            }
            if (!settles(settles, r, e, 5)) {
                std::cerr << "not settling: rekordbox " << moved_loop::listed(r.cues) << " / Engine " << moved_loop::listed(e.cues) << "\n";
                const auto trace = [&](const auto &self, const Track &tr, const Track &te, int depth, const std::string &ind) -> void {
                    const auto p = SyncPlanner::plan(SyncMatch{tr, te}, now, now);
                    std::cerr << ind << "r " << moved_loop::listed(tr.cues) << " e " << moved_loop::listed(te.cues) << " -> reason "
                              << int(p.reason) << " choice " << p.needsChoice << " dir " << int(p.direction) << " offers "
                              << p.offersA << p.offersB << " \"" << p.reasonText << "\" last \"" << p.lastCheck << "\"\n";
                    if (depth == 0 || (!p.needsChoice && p.direction == SyncPlan::Direction::None)) {
                        return;
                    }
                    const auto go = [&](bool ontoE, const std::vector<CuePoint> &cues) {
                        Track w = ontoE ? te : tr;
                        w.cues = cues;
                        ontoE ? self(self, tr, w, depth - 1, ind + "  ") : self(self, w, te, depth - 1, ind + "  ");
                    };
                    if (p.needsChoice) {
                        if (p.offersA) go(true, p.cuesIfAWins);
                        if (p.offersB) go(false, p.cuesIfBWins);
                    } else {
                        go(p.direction == SyncPlan::Direction::ToB, p.cuesToApply);
                    }
                };
                trace(trace, r, e, 5, "");
            }
            assert(settles(settles, r, e, 5) && "not offered again without end");
        }
        assert(unasked > 1000 && asked > 100);
        std::cout << "case (random tracks with cues in the first second: " << unasked << " unasked, " << asked << " asked) OK\n";
    }

    // An empty rekordbox pad never beats an Engine cue (Sebastian,
    // 2026-10-10: "if rb has no cue and engine 1, and rb was synched,
    // engine wins!"; engineCuesOverEmptyPads). rekordbox holding nothing
    // of a kind on a pad Engine holds one on is not a choice but a write of
    // Engine's onto rekordbox. A loop on one side and a cue on the other is
    // still a choice.
    {
        const auto now = std::chrono::system_clock::now();
        const auto loopAt = [&](int pad, double ms, double endMs) {
            CuePoint loop = hot(pad, ms);
            loop.isLoop = true;
            loop.loopEndMs = endMs;
            return loop;
        };
        struct Case
        {
            std::vector<CuePoint> rekordbox;
            std::vector<CuePoint> engine;
            std::string text;
        };
        const std::vector<Case> cases = {
            {{hot(1, 10000.0)}, {hot(1, 10000.0), hot(3, 67751.0)},
             "rekordbox has nothing on pad 3; Engine DJ's cue at 1:07.751 goes back"},
            {{hot(1, 10000.0)}, {hot(1, 10000.0), loopAt(3, 67751.0, 69686.0)},
             "rekordbox has nothing on pad 3; Engine DJ's loop at 1:07.751 goes back"},
            {{hot(1, 10000.0), loopAt(3, 67751.0, 69686.0)}, {hot(1, 10000.0), hot(3, 67751.0), loopAt(3, 67751.0, 69686.0)},
             "rekordbox has no cue on pad 3; Engine DJ's cue at 1:07.751 goes back"},
            // Since #516 Engine's loop 3 does not land beside rekordbox's
            // hot cue 3 (a player shows one of the two) but on pad 2, the
            // first pad free in both.
            {{hot(1, 10000.0), hot(3, 67751.0)}, {hot(1, 10000.0), hot(3, 67751.0), loopAt(3, 67751.0, 69686.0)},
             "rekordbox has nothing on pad 2; Engine DJ's loop at 1:07.751 goes back"},
        };
        for (const Case &c : cases) {
            const Track r = side("rekordbox", 124.0, c.rekordbox);
            const Track e = side("engine", 124.0, c.engine);
            const auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToA);
            assert(plan.reason == SyncPlan::Reason::EngineOverEmptyPad);
            assert(plan.reasonText == c.text);
            Track written = r;
            written.cues = plan.cuesToApply;
            assert(SyncPlanner::plan(SyncMatch{written, e}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
            // Engine named first: the same, toward B.
            const auto reversed = SyncPlanner::plan(SyncMatch{e, r}, now, now);
            assert(!reversed.needsChoice && reversed.direction == SyncPlan::Direction::ToB);
            assert(reversed.reason == SyncPlan::Reason::EngineOverEmptyPad && reversed.reasonText == c.text);
        }

        // A real difference on another pad stays a choice, and neither of
        // its writes takes Engine's pad 3 off.
        const Track moved = side("rekordbox", 124.0, {hot(1, 20000.0)});
        const Track e = side("engine", 124.0, {hot(1, 10000.0), hot(3, 67751.0)});
        const auto choice = SyncPlanner::plan(SyncMatch{moved, e}, now, now);
        assert(choice.needsChoice && choice.reason == SyncPlan::Reason::PadsDiffer);
        assert(choice.reasonText == "Pad 1: rekordbox 0:20.000, Engine DJ 0:10.000");
        for (const auto *cues : {&choice.cuesIfAWins, &choice.cuesIfBWins}) {
            assert(std::any_of(cues->begin(), cues->end(),
                               [](const CuePoint &cue) { return cue.hotCueNumber == 3 && cue.positionMs == 67751.0; }));
        }

        // A loop on rekordbox and a cue on Engine, each alone on pad 6:
        // still the DJ's choice.
        const auto kinds = SyncPlanner::plan(
            SyncMatch{side("rekordbox", 124.0, {loopAt(6, 30251.0, 32186.0)}), side("engine", 124.0, {hot(6, 30251.0)})},
            now, now);
        assert(kinds.needsChoice && kinds.reason == SyncPlan::Reason::LoopVsCue);
        assert(engineCuesOverEmptyPads({loopAt(6, 30251.0, 32186.0)}, {hot(6, 30251.0)}, 250.0).empty());
        // Two cues on Engine's pad against one of them on rekordbox's is
        // not an empty pad: rekordbox holds a cue there.
        assert(engineCuesOverEmptyPads({hot(1, 10000.0)}, {hot(1, 10000.0), hot(1, 40000.0)}, 250.0).empty());
        assert(describeEngineCuesOverEmptyPads({}).empty());
        std::cout << "case (an empty rekordbox pad never beats an Engine DJ cue) OK\n";
    }

    // Cues Engine has no pad for are said, not silent.
    {
        std::vector<CuePoint> cues;
        for (int pad = 1; pad <= 8; ++pad) {
            cues.push_back(hot(pad, pad * 10000.0));
        }
        cues.push_back(memory(100000.0));
        cues.push_back(memory(130500.0));
        auto plan = SyncPlanner::plan(SyncMatch{side("rekordbox", 124.0, cues), side("engine", 124.0, {})}, now, now);
        assert(plan.cuesLeftOut.size() == 2);
        assert(describeCuesLeftOut(plan.cuesLeftOut)
               == "2 cues stay off Engine DJ: its eight pads are full (1:40.000, 2:10.500)");
        assert(describeCuesLeftOut({}).empty());
        std::cout << "case (cues left off Engine DJ are described) OK\n";
    }

    // #267, case 1: rekordbox has a memory loop at the place of a hot
    // loop with another length. One pad holds one loop, so Engine keeps
    // the pad's end and cannot hold the memory loop's: the hot loop at
    // the loop's start holds it, and the track is not offered again
    // after every save.
    {
        const auto hotLoop = [](int pad, double ms, double endMs) {
            CuePoint c{CuePoint::Kind::Hot, pad, ms, "", ""};
            c.isLoop = true;
            c.loopEndMs = endMs;
            return c;
        };
        const auto memLoop = [](double ms, double endMs) {
            CuePoint c{CuePoint::Kind::Memory, 0, ms, "", ""};
            c.isLoop = true;
            c.loopEndMs = endMs;
            return c;
        };
        Track r = side("rekordbox", 124.0, {hotLoop(2, 8421.0, 10000.0), memLoop(8421.0, 12000.0)});
        Track e = side("engine", 124.0, {hotLoop(2, 8421.0, 10000.0)});
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent
               && "a memory loop at a hot loop's start is held by the pad, whatever its end");
        // Engine not holding the hot loop yet: one save puts both loops on
        // pads, and the next plan is consistent.
        Track e0 = side("engine", 124.0, {});
        auto onto = SyncPlanner::plan(SyncMatch{r, e0}, now, now);
        assert(onto.direction == SyncPlan::Direction::ToB);
        e0.cues = onto.cuesToApply;
        assert(SyncPlanner::plan(SyncMatch{r, e0}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
        // A memory loop at the place of a hot loop on Engine alone, ending
        // elsewhere, is still asked about (the loop's length was changed on
        // one side), not silently held.
        Track r2 = side("rekordbox", 124.0, {memLoop(8421.0, 12000.0)});
        Track e2 = side("engine", 124.0, {hotLoop(2, 8421.0, 10000.0)});
        auto asked = SyncPlanner::plan(SyncMatch{r2, e2}, now, now);
        assert(asked.needsChoice && asked.reason == SyncPlan::Reason::LoopEndsDiffer);
        std::cout << "case (a memory loop at a hot loop's place is held by the pad) OK\n";
    }

    // #267, case 2: tracks without a tempo that both sides agree on (at
    // the widest half beat any tempo could mean). The DJ is asked, and
    // whichever side wins, a cue within that range takes the winner's
    // place, so the save settles it instead of offering the track again.
    {
        // One save: apply the plan's write (the chosen side for a choice,
        // the direction otherwise). True when the pair ends up consistent
        // within a few saves; a loop that never ends is the bug.
        const auto settles = [&](Track a, Track b, bool aWins) {
            for (int save = 0; save < 3; ++save) {
                auto plan = SyncPlanner::plan(SyncMatch{a, b}, now, now);
                if (plan.kind == SyncPlan::Kind::AlreadyConsistent) {
                    return true;
                }
                if (plan.needsChoice) {
                    if (aWins) {
                        b.cues = plan.cuesIfAWins;
                    } else {
                        a.cues = plan.cuesIfBWins;
                    }
                } else if (plan.direction == SyncPlan::Direction::ToB) {
                    b.cues = plan.cuesToApply;
                } else if (plan.direction == SyncPlan::Direction::ToA) {
                    a.cues = plan.cuesToApply;
                } else {
                    return false;
                }
            }
            return SyncPlanner::plan(SyncMatch{a, b}, now, now).kind == SyncPlan::Kind::AlreadyConsistent;
        };
        Track r = side("rekordbox", 0.0, {memory(10000.0)});
        Track e = side("engine", 0.0, {memory(10100.0)});
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.needsChoice && plan.reason == SyncPlan::Reason::TempoUnsure);
        assert(settles(r, e, true) && settles(r, e, false) && "the cue point variant settles either way");
        // Engine holding the cue on a pad instead of as its cue point:
        // the same.
        Track r2 = side("rekordbox", 0.0, {memory(10000.0)});
        Track e2 = side("engine", 0.0, {hot(1, 10100.0)});
        auto pad = SyncPlanner::plan(SyncMatch{r2, e2}, now, now);
        assert(pad.needsChoice && pad.reason == SyncPlan::Reason::TempoUnsure);
        assert(settles(r2, e2, true) && settles(r2, e2, false) && "the pad variant settles either way");
        std::cout << "case (a no-tempo choice's writes both settle the track) OK\n";
    }

    // #267, case 3: with "Treat cues in the first second as accidental"
    // off, a memory cue at 0:00 on a hot cue. Engine cannot hold a cue
    // point at 0, so the hot cue at the place is all it can hold of the
    // memory cue, and the track is not offered again after every save.
    {
        MatchingPolicy::set(MatchingPolicy::DefaultExactMatchSeconds, MatchingPolicy::DefaultCompareAudioSeconds,
                            false);
        Track r = side("rekordbox", 124.0, {hot(1, 0.0), memory(0.0), hot(2, 30000.0)});
        Track e = side("engine", 124.0, {hot(1, 0.0), hot(2, 30000.0)});
        auto plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.kind == SyncPlan::Kind::AlreadyConsistent
               && "a memory cue at 0:00 on a hot cue is held by the hot cue");
        // Engine empty: one save puts the hot cues on pads, and the next
        // plan is consistent.
        Track e2 = side("engine", 124.0, {});
        auto onto = SyncPlanner::plan(SyncMatch{r, e2}, now, now);
        assert(onto.direction == SyncPlan::Direction::ToB);
        e2.cues = onto.cuesToApply;
        assert(SyncPlanner::plan(SyncMatch{r, e2}, now, now).kind == SyncPlan::Kind::AlreadyConsistent);
        MatchingPolicy::reset();
        std::cout << "case (a memory cue at 0:00 on a hot cue is held by the hot cue) OK\n";
    }

    // #267: a TempoUnsure choice's write. The wide plan says both sides
    // hold the same cues, only a rounding apart: whichever side the DJ
    // picks, the write leaves the loser with the winner's cues, each once,
    // so the next plan is consistent. The winner's own cues never move,
    // drop or merge; a loser cue matched to a winner cue the write already
    // carries goes, one matched to a winner cue it lacks takes its place.
    {
        const auto loop = [](CuePoint c, double endMs) {
            c.isLoop = true;
            c.loopEndMs = endMs;
            return c;
        };
        const auto describe = [](const std::vector<CuePoint> &cues) {
            std::string out;
            for (const CuePoint &c : cues) {
                out += std::string(c.kind == CuePoint::Kind::Hot ? " hot" + std::to_string(c.hotCueNumber) : " mem") + "@"
                    + std::to_string(static_cast<long>(c.positionMs))
                    + (c.isLoop ? "-" + std::to_string(static_cast<long>(c.loopEndMs)) : "");
            }
            return out;
        };
        const auto hasDuplicates = [](const std::vector<CuePoint> &cues) {
            for (std::size_t i = 0; i < cues.size(); ++i) {
                for (std::size_t j = i + 1; j < cues.size(); ++j) {
                    const CuePoint &x = cues[i];
                    const CuePoint &y = cues[j];
                    if (x.kind == y.kind && x.isLoop == y.isLoop && std::abs(x.positionMs - y.positionMs) < 1.0
                        && (x.kind == CuePoint::Kind::Memory || x.hotCueNumber == y.hotCueNumber)) {
                        return true;
                    }
                }
            }
            return false;
        };
        const auto memoryPositions = [](const std::vector<CuePoint> &cues) {
            std::vector<double> out;
            for (const CuePoint &c : cues) {
                if (c.kind == CuePoint::Kind::Memory) {
                    out.push_back(c.positionMs);
                }
            }
            std::sort(out.begin(), out.end());
            return out;
        };
        const auto hasCueAt = [](const std::vector<CuePoint> &cues, CuePoint::Kind kind, int pad, double ms) {
            return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
                return c.kind == kind && c.hotCueNumber == pad && c.positionMs == ms;
            });
        };
        // Two cue lists hold exactly the same cues (kind, pad, place, end).
        const auto sameCues = [](const std::vector<CuePoint> &x, const std::vector<CuePoint> &y) {
            if (x.size() != y.size()) {
                return false;
            }
            std::vector<bool> used(y.size(), false);
            for (const CuePoint &c : x) {
                bool found = false;
                for (std::size_t i = 0; i < y.size() && !found; ++i) {
                    const CuePoint &d = y[i];
                    if (!used[i] && c.kind == d.kind && c.isLoop == d.isLoop
                        && (c.kind == CuePoint::Kind::Memory || c.hotCueNumber == d.hotCueNumber)
                        && std::abs(c.positionMs - d.positionMs) < 0.5
                        && (!c.isLoop || std::abs(c.loopEndMs - d.loopEndMs) < 0.5)) {
                        used[i] = found = true;
                    }
                }
                if (!found) {
                    return false;
                }
            }
            return true;
        };
        // Two cues at the same place, whatever their kind.
        const auto samePlaceExactly = [](const CuePoint &x, const CuePoint &y) {
            return x.isLoop == y.isLoop && std::abs(x.positionMs - y.positionMs) < 0.5
                && (!x.isLoop || std::abs(x.loopEndMs - y.loopEndMs) < 0.5);
        };
        // Engine's cue point beside its own pad at the same place, on a pad
        // number the other side holds no hot cue on, is one memory cue held
        // twice: counted once, as the pad.
        const auto collapse = [&](const Track &t, const Track &other) {
            std::vector<CuePoint> out;
            for (const CuePoint &c : t.cues) {
                const bool cuePointBesidePad = t.format == "engine" && c.kind == CuePoint::Kind::Memory && !c.isLoop
                    && std::any_of(t.cues.begin(), t.cues.end(), [&](const CuePoint &pad) {
                           return pad.kind == CuePoint::Kind::Hot && samePlaceExactly(pad, c)
                               && std::none_of(other.cues.begin(), other.cues.end(), [&](const CuePoint &o) {
                                      return o.kind == CuePoint::Kind::Hot && o.hotCueNumber == pad.hotCueNumber;
                                  });
                       });
                if (!cuePointBesidePad) {
                    out.push_back(c);
                }
            }
            return out;
        };
        // Two cues that may stand for each other: the same kind (a hot cue
        // on the same pad), or a memory cue and an Engine pad (Engine holds
        // a memory cue on a pad); a loop only for a loop.
        const auto mayBe = [](const CuePoint &x, bool xEngine, const CuePoint &y, bool yEngine) {
            if (x.isLoop != y.isLoop) {
                return false;
            }
            if (x.kind == y.kind) {
                return x.kind == CuePoint::Kind::Memory || x.hotCueNumber == y.hotCueNumber;
            }
            const bool xPad = x.kind == CuePoint::Kind::Hot;
            return xPad ? xEngine : yEngine;
        };
        // What one save loses, empty if nothing: a cue of the loser's
        // (the side written) that neither the write nor the winner holds at
        // its place any more, and that is matched one to one to none of the
        // winner's cues of a kind that may be it (mayBe), within withinMs
        // (start and end). A winner cue the loser still holds at its place
        // is that cue's match already, so it takes no lost cue.
        // Whether a question's text names rekordbox's pad `pad` among those
        // that go ("Pad 2: ...", "rekordbox's pads 2 and 5 go", "on pad 2"),
        // or counts it ("and 2 more").
        const auto padNamed = [](const std::string &said, int pad) {
            const std::string n = std::to_string(pad);
            const auto followedByNumber = [&](std::size_t at) {
                return at < said.size() && std::isdigit(static_cast<unsigned char>(said[at]));
            };
            for (const std::string &head : {"Pad " + n + ":", "on pad " + n}) {
                for (std::size_t at = said.find(head); at != std::string::npos; at = said.find(head, at + 1)) {
                    if (!followedByNumber(at + head.size())) {
                        return true;
                    }
                }
            }
            for (const std::string &head : {std::string("'s pad "), std::string("'s pads ")}) {
                for (std::size_t at = said.find(head); at != std::string::npos; at = said.find(head, at + 1)) {
                    const std::size_t end = said.find(" go", at);
                    if (end == std::string::npos) {
                        continue;
                    }
                    // "2 (0:10.000), 5 (0:20.000) and 2 more": the places
                    // are not pads, and "N more" counts the pads above the
                    // last one named.
                    std::string list = said.substr(at + head.size(), end - at - head.size());
                    std::string pads;
                    for (bool inPlace = false; const char c : list) {
                        inPlace = c == '(' ? true : (c == ')' ? false : inPlace);
                        pads += inPlace || c == ')' ? ' ' : c;
                    }
                    const std::size_t more = pads.find(" more");
                    if (more != std::string::npos) {
                        std::size_t last = 0;
                        for (std::size_t i = 0; i < more; ++i) {
                            if (std::isdigit(static_cast<unsigned char>(pads[i]))) {
                                const std::size_t j = pads.find_first_not_of("0123456789", i);
                                last = std::max<std::size_t>(last, std::stoul(pads.substr(i, j - i)));
                                i = j == std::string::npos ? more : j;
                            }
                        }
                        if (static_cast<std::size_t>(std::stoi(n)) > last) {
                            return true;
                        }
                    }
                    list = pads;
                    std::size_t i = 0;
                    while (i < list.size()) {
                        if (std::isdigit(static_cast<unsigned char>(list[i]))) {
                            std::size_t j = i;
                            while (j < list.size() && std::isdigit(static_cast<unsigned char>(list[j]))) {
                                ++j;
                            }
                            if (list.substr(i, j - i) == n) {
                                return true;
                            }
                            i = j;
                        } else {
                            ++i;
                        }
                    }
                }
            }
            return false;
        };
        const auto lostCue = [&](const Track &winnerSide, const Track &loserSide, const std::vector<CuePoint> &written,
                                 double withinMs, bool chosen, const std::string &said) -> std::string {
            const bool winnerEngine = winnerSide.format == "engine";
            const bool loserEngine = loserSide.format == "engine";
            const std::vector<CuePoint> winner = collapse(winnerSide, loserSide);
            const std::vector<CuePoint> loser = collapse(loserSide, winnerSide);
            const auto kept = [&](const CuePoint &c) {
                return std::any_of(written.begin(), written.end(),
                                   [&](const CuePoint &d) {
                                       return samePlaceExactly(c, d) && mayBe(c, loserEngine, d, loserEngine);
                                   })
                    || std::any_of(winnerSide.cues.begin(), winnerSide.cues.end(), [&](const CuePoint &d) {
                           return samePlaceExactly(c, d) && mayBe(c, loserEngine, d, winnerEngine);
                       });
            };
            // A memory cue is matched to an Engine pad only where its own
            // side holds no hot cue on that pad: that one is the pad's match.
            const auto holdsPad = [](const Track &t, int pad) {
                return std::any_of(t.cues.begin(), t.cues.end(), [&](const CuePoint &c) {
                    return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad;
                });
            };
            const auto pairs = [&](const CuePoint &l, const CuePoint &w) {
                if (!mayBe(l, loserEngine, w, winnerEngine)) {
                    return false;
                }
                if (l.kind == w.kind) {
                    return true;
                }
                return l.kind == CuePoint::Kind::Memory ? !holdsPad(loserSide, w.hotCueNumber)
                                                        : !holdsPad(winnerSide, l.hotCueNumber);
            };
            std::vector<int> owner(winner.size(), -1);  // the loser cue matched to each winner cue
            std::vector<std::size_t> gone;
            for (std::size_t i = 0; i < loser.size(); ++i) {
                if (!kept(loser[i])) {
                    gone.push_back(i);
                    continue;
                }
                // Its own kind first, then a memory cue for a pad.
                for (const bool sameKind : {true, false}) {
                    const auto j = std::find_if(winner.begin(), winner.end(), [&](const CuePoint &w) {
                        return owner[static_cast<std::size_t>(&w - winner.data())] < 0 && samePlaceExactly(loser[i], w)
                            && (w.kind == loser[i].kind) == sameKind && pairs(loser[i], w);
                    });
                    if (j != winner.end()) {
                        owner[static_cast<std::size_t>(j - winner.begin())] = static_cast<int>(i);
                        break;
                    }
                }
            }
            const auto nearOne = [&](const CuePoint &x, const CuePoint &y) {
                return std::abs(x.positionMs - y.positionMs) < withinMs
                    && (!x.isLoop || std::abs(x.loopEndMs - y.loopEndMs) < withinMs);
            };
            // One to one: augmenting paths over the few cues there are; a
            // winner cue a kept loser cue owns stays its own.
            std::function<bool(std::size_t, std::vector<bool> &)> assign = [&](std::size_t i, std::vector<bool> &seen) {
                for (std::size_t j = 0; j < winner.size(); ++j) {
                    if (seen[j] || !pairs(loser[i], winner[j]) || !nearOne(loser[i], winner[j])) {
                        continue;
                    }
                    seen[j] = true;
                    const int had = owner[j];
                    const bool movable = had < 0
                        || (std::find(gone.begin(), gone.end(), static_cast<std::size_t>(had)) != gone.end()
                            && assign(static_cast<std::size_t>(had), seen));
                    if (movable) {
                        owner[j] = static_cast<int>(i);
                        return true;
                    }
                }
                return false;
            };
            for (const std::size_t i : gone) {
                // A choice writes the winner's pads. Two cases lose a pad by
                // design:
                // - Engine wins and rekordbox's pad goes where Engine holds
                //   none (only an Engine cue outlasts an empty pad), and
                //   the question names or counts that pad (#333).
                // - rekordbox wins and holds that pad itself, or its write
                //   puts a cue of the same kind there within reach (a
                //   memory cue the import numbers onto the pad, the answer
                //   saying the two are one cue). Anything else on a pad
                //   only the write holds is no excuse (a memory loop over
                //   Engine's cue, say): an empty pad never beats an Engine
                //   cue (#332).
                const int pad = loser[i].hotCueNumber;
                const bool replaced = holdsPad(winnerSide, pad)
                    || std::any_of(written.begin(), written.end(), [&](const CuePoint &c) {
                           return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad && c.isLoop == loser[i].isLoop
                               && nearOne(loser[i], c);
                       });
                if (chosen && loser[i].kind == CuePoint::Kind::Hot && (loserEngine ? replaced : padNamed(said, pad))) {
                    continue;
                }
                std::vector<bool> seen(winner.size(), false);
                if (!assign(i, seen)) {
                    return catalogDisplayName(loserSide.format) + "'s" + describe({loser[i]})
                        + " is gone, matched to nothing of " + catalogDisplayName(winnerSide.format) + "'s";
                }
            }
            return {};
        };
        // How the losses of a run are checked. EngineMemoryOrHotCue questions
        // are not: their two answers differ by design (a translated memory
        // cue or a new hot cue), so what each drops has no single rule to
        // check against; the pads they take off the other side are named in
        // the question (describePadsGone), tested in (r).
        enum class Losses {
            // Every save but a plain choice's: its write is the winner's
            // cues, whatever the loser held.
            Checked,
            // The same, where the first plan is a TempoUnsure choice.
            IfTempoUnsure,
        };
        // The DJ picks one side (or the plan's own direction decides) and
        // saves up to `saves` times. Empty when all holds:
        // - every save changes the side it writes,
        // - no write carries a cue twice,
        // - no save loses a cue (lostCue), each checked against its own
        //   winner, the side it writes from,
        // - the track is consistent after the saves (or, with
        //   plainConflictEnds, the plan is a conflict that writes nothing:
        //   the DJ is asked, nothing loops).
        const auto runSaves = [&](const Track &a, const Track &b, bool aWins, int saves, bool plainConflictEnds,
                                  Losses losses) -> std::string {
            Track ontoA = a;
            Track ontoB = b;
            SyncPlan plan = SyncPlanner::plan(SyncMatch{a, b}, now, now);
            const double withinMs = cueToleranceFor(a.bpm, b.bpm).unsureUpToMs;
            const bool checkLosses = losses == Losses::Checked
                || (plan.needsChoice && plan.reason == SyncPlan::Reason::TempoUnsure);
            for (int save = 0; plan.kind != SyncPlan::Kind::AlreadyConsistent; ++save) {
                if (!plan.needsChoice && plan.direction == SyncPlan::Direction::None) {
                    if (plainConflictEnds) {
                        break;
                    }
                    return "a conflict that writes nothing: " + plan.reasonText;
                }
                if (save == saves) {
                    return "still planned after " + std::to_string(saves) + " saves: " + plan.reasonText;
                }
                // An answer the last check (#516) does not offer cannot be
                // picked: that way ends here, nothing written.
                if (plan.needsChoice && !(aWins ? plan.offersA : plan.offersB)) {
                    break;
                }
                const bool toB = plan.needsChoice ? aWins : plan.direction == SyncPlan::Direction::ToB;
                const std::vector<CuePoint> &written =
                    plan.needsChoice ? (aWins ? plan.cuesIfAWins : plan.cuesIfBWins) : plan.cuesToApply;
                Track &target = toB ? ontoB : ontoA;
                const std::string saveName = "save " + std::to_string(save + 1);
                if (hasDuplicates(written)) {
                    return saveName + " wrote a cue twice:" + describe(written);
                }
                if (sameCues(written, target.cues)) {
                    return saveName + " changes nothing (" + plan.reasonText + ")";
                }
                if (checkLosses && (!plan.needsChoice || plan.reason == SyncPlan::Reason::TempoUnsure)) {
                    const std::string lost = lostCue(toB ? ontoA : ontoB, target, written, withinMs, plan.needsChoice,
                                                      plan.reasonText);
                    if (!lost.empty()) {
                        return saveName + (plan.needsChoice ? "" : " (no choice)") + ": " + lost;
                    }
                }
                target.cues = written;
                plan = SyncPlanner::plan(SyncMatch{ontoA, ontoB}, now, now);
            }
            return {};
        };
        // Either answer settles the track within `saves` saves (one, but
        // for a plan that also has a write the other way; never more than
        // two): see runSaves. Returns the first plan for further checks.
        const auto settlesEitherWay = [&](const char *name, const Track &a, const Track &b, bool mustAsk,
                                          int saves = 1) {
            assert(saves <= 2);
            const SyncPlan first = SyncPlanner::plan(SyncMatch{a, b}, now, now);
            if (mustAsk && !(first.needsChoice && first.reason == SyncPlan::Reason::TempoUnsure)) {
                std::cerr << name << ": not a TempoUnsure choice: " << first.reasonText << "\n";
                assert(false && "the shape is a TempoUnsure choice");
            }
            for (const bool aWins : {true, false}) {
                const std::string failure = runSaves(a, b, aWins, saves, false, Losses::Checked);
                if (!failure.empty()) {
                    std::cerr << name << (aWins ? ": A wins, " : ": B wins, ") << failure << "\n";
                }
                assert(failure.empty() && "every save changes its side, settles the track and loses no cue");
            }
            return first;
        };

        // (a) The winner holds a hot cue and a memory cue 300 ms apart, the
        // loser the same two the other way round: the write is the winner's
        // two cues, each where it is (the memory cue must not jump onto the
        // hot cue, and the loser's memory cue does not stay beside it).
        {
            Track a = side("rekordbox", 0.0, {hot(1, 10000.0), memory(10300.0)});
            Track b = side("onelibrary", 0.0, {hot(1, 10300.0), memory(10000.0)});
            const SyncPlan plan = settlesEitherWay("(a)", a, b, true);
            assert(hasCueAt(plan.cuesIfAWins, CuePoint::Kind::Hot, 1, 10000.0)
                   && "the winner's hot cue stays where it is");
            assert(memoryPositions(plan.cuesIfAWins) == std::vector<double>{10300.0}
                   && "the winner's memory cue stays where it is, and only it");
            std::cout << "case (a TempoUnsure write keeps a winner's hot and memory cue apart) OK\n";
        }
        // (b) The winner holds two memory cues 500 ms apart: both stay,
        // neither merges into the other, and the loser's two go.
        {
            Track a = side("rekordbox", 0.0, {memory(10000.0), memory(10500.0)});
            Track b = side("onelibrary", 0.0, {memory(10100.0), memory(10400.0)});
            const SyncPlan plan = settlesEitherWay("(b)", a, b, true);
            assert(memoryPositions(plan.cuesIfAWins) == (std::vector<double>{10000.0, 10500.0})
                   && "the winner's two memory cues 500 ms apart both stay");
            assert(memoryPositions(plan.cuesIfBWins) == (std::vector<double>{10100.0, 10400.0})
                   && "the other way round the same");
            std::cout << "case (a TempoUnsure write keeps a winner's two memory cues apart) OK\n";
        }
        // (c) Two loser cues near two winner cues 500 ms apart: each is
        // matched to its own nearest winner cue, one to one, and the write
        // holds each winner cue once.
        {
            Track a = side("rekordbox", 0.0, {hot(1, 20000.0), memory(10000.0), memory(10500.0)});
            Track b = side("onelibrary", 0.0, {hot(1, 20300.0), memory(10100.0), memory(10600.0)});
            const SyncPlan plan = settlesEitherWay("(c)", a, b, true);
            assert(memoryPositions(plan.cuesIfAWins) == (std::vector<double>{10000.0, 10500.0})
                   && "each loser cue is matched to its own nearest winner cue, one to one");
            std::cout << "case (a TempoUnsure write matches each loser cue to its nearest winner cue) OK\n";
        }
        // (d) Loser cues that lie nearer the other winner cue than their
        // own: matched by distance overall, still one to one.
        {
            Track a = side("rekordbox", 0.0, {memory(10000.0), memory(10500.0)});
            Track b = side("onelibrary", 0.0, {memory(10260.0), memory(10700.0)});
            settlesEitherWay("(d)", a, b, false);
            std::cout << "case (a TempoUnsure write matches crossing cues one to one) OK\n";
        }
        // (e) Memory loops a rounding apart, start and end.
        {
            Track a = side("rekordbox", 0.0, {loop(memory(10000.0), 14000.0), memory(30000.0)});
            Track b = side("onelibrary", 0.0, {loop(memory(10100.0), 14100.0), memory(30200.0)});
            settlesEitherWay("(e)", a, b, false);
            std::cout << "case (a TempoUnsure write settles memory loops) OK\n";
        }
        // (f) A memory cue and a memory loop at nearly the same place: a
        // cue is never matched to a loop.
        {
            Track a = side("rekordbox", 0.0, {memory(10000.0), loop(memory(10050.0), 12000.0)});
            Track b = side("onelibrary", 0.0, {memory(10150.0), loop(memory(10200.0), 12150.0)});
            settlesEitherWay("(f)", a, b, false);
            std::cout << "case (a TempoUnsure write keeps a cue and a loop apart) OK\n";
        }
        // (g) Cues 0 or 1 ms off on one pair (a rounding, own cues) and
        // 300 ms off on the other.
        {
            Track a = side("rekordbox", 0.0, {memory(10000.0), memory(10600.0), hot(1, 30000.0)});
            Track b = side("onelibrary", 0.0, {memory(10001.0), memory(10300.0), hot(1, 30000.0)});
            settlesEitherWay("(g)", a, b, false);
            Track a0 = side("rekordbox", 0.0, {memory(10000.0), memory(10600.0), hot(1, 30000.0)});
            Track b0 = side("onelibrary", 0.0, {memory(10000.0), memory(10300.0), hot(1, 30000.0)});
            settlesEitherWay("(g0)", a0, b0, false);
            std::cout << "case (a TempoUnsure write with cues 0 or 1 ms off) OK\n";
        }
        // (h) Hot cues and hot loops on pads a rounding apart, memory cues
        // beside them.
        {
            Track a = side("rekordbox", 0.0,
                           {hot(1, 10000.0), loop(hot(2, 20000.0), 24000.0), memory(10000.0), memory(40000.0)});
            Track b = side("onelibrary", 0.0,
                           {hot(1, 10200.0), loop(hot(2, 20300.0), 24300.0), memory(10200.0), memory(40300.0)});
            settlesEitherWay("(h)", a, b, false);
            std::cout << "case (a TempoUnsure write settles pads and loops) OK\n";
        }
        // (i) Against Engine: memory cues as its cue point and on pads,
        // hot cues and a hot loop.
        {
            Track r = side("rekordbox", 0.0, {hot(1, 10000.0), memory(10000.0)});
            Track e = side("engine", 0.0, {hot(1, 10200.0), memory(10200.0)});
            settlesEitherWay("(i)", r, e, true);
            settlesEitherWay("(i reversed)", e, r, true);
            // With a pad on Engine alone, which goes back to rekordbox: a
            // plan has one direction, so the second save takes it.
            Track r1 = side("rekordbox", 0.0, {hot(1, 10000.0), memory(10000.0), memory(50000.0)});
            Track e1 = side("engine", 0.0, {hot(1, 10200.0), memory(10200.0), hot(2, 50300.0)});
            settlesEitherWay("(i pad)", r1, e1, false, 2);
            Track r2 = side("rekordbox", 0.0, {loop(hot(1, 10000.0), 12000.0), memory(30000.0)});
            Track e2 = side("engine", 0.0, {loop(hot(1, 10250.0), 12250.0), memory(30100.0)});
            settlesEitherWay("(i loop)", r2, e2, true);
            Track r3 = side("rekordbox", 0.0, {memory(10000.0), memory(10400.0)});
            Track e3 = side("engine", 0.0, {memory(10100.0), hot(1, 10500.0)});
            settlesEitherWay("(i two)", r3, e3, true);
            std::cout << "case (a TempoUnsure write against Engine DJ settles) OK\n";
        }
        // (j) Review of #267: two memory cues 300 ms apart against Engine's
        // pad at the first. Both match the pad; the nearer takes it and the
        // other stays. Engine winning wrote rekordbox's own cues back, so
        // the track was offered again after every save: a choice whose write
        // changes nothing is no choice, Engine gains a pad and it settles.
        {
            Track r = side("rekordbox", 0.0, {memory(10000.0), memory(10300.0)});
            Track e = side("engine", 0.0, {hot(1, 10000.0)});
            const SyncPlan pj = settlesEitherWay("(j)", r, e, false);
            assert(!pj.needsChoice && pj.direction == SyncPlan::Direction::ToB
                   && hasCueAt(pj.cuesToApply, CuePoint::Kind::Hot, 2, 10300.0)
                   && "Engine DJ gains a pad for the second memory cue");
            assert(pj.reasonText.find("both kept") != std::string::npos
                   && "the write says why: without a tempo both cues are kept");
            settlesEitherWay("(j reversed)", e, r, false);
            std::cout << "case (a TempoUnsure choice that changes nothing is not offered) OK\n";
        }
        // (k) The same with Engine's cue point beside the pad: rekordbox's
        // memory cue at 10000 is that cue point, so the one at 10300 is
        // rekordbox's alone and stays whoever wins. It was erased when
        // Engine won.
        {
            Track r = side("rekordbox", 0.0, {memory(10000.0), memory(10300.0)});
            Track e = side("engine", 0.0, {hot(1, 10000.0), memory(10000.0)});
            const SyncPlan plan = settlesEitherWay("(k)", r, e, false);
            assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToB
                   && hasCueAt(plan.cuesToApply, CuePoint::Kind::Hot, 2, 10300.0)
                   && "Engine DJ gains a pad for the memory cue only rekordbox holds");
            settlesEitherWay("(k reversed)", e, r, false);
            std::cout << "case (a TempoUnsure write keeps a cue the winner never held) OK\n";
        }
        // (l) Two saves, not a loop: Engine's pad 3 and cue point 300 ms
        // after rekordbox's memory cue. A plan has one direction, so the
        // second save takes what goes the other way.
        {
            Track e = side("engine", 0.0, {hot(3, 10300.0), memory(10300.0)});
            Track r = side("rekordbox", 0.0, {memory(10000.0)});
            settlesEitherWay("(l)", e, r, false, 2);
            settlesEitherWay("(l reversed)", r, e, false, 2);
            std::cout << "case (a TempoUnsure write onto a pad settles in two saves) OK\n";
        }
        // (m) A memory loop under Engine's pad 2 hot loop, where rekordbox's
        // own pad 2 holds a hot loop elsewhere (300 ms on): the pad does not
        // hold the memory loop, so the widest half beat does not call the
        // two sides the same and Engine's cue point keeps its place when
        // rekordbox wins. Held by pad number alone, the write moved it.
        {
            Track r = side("rekordbox", 0.0, {loop(hot(2, 10300.0), 14300.0), loop(memory(10000.0), 14000.0),
                                              memory(10000.0)});
            Track e = side("engine", 0.0, {loop(hot(2, 10000.0), 14000.0), memory(10300.0)});
            const SyncPlan plan = settlesEitherWay("(m)", r, e, true, 2);
            assert(memoryPositions(plan.cuesIfAWins) == std::vector<double>{10300.0}
                   && "Engine DJ's cue point keeps its place: the memory loop is not held by pad 2");
            std::cout << "case (a memory loop is held only by a hot loop on the catalog's own pad, no tempo) OK\n";
        }
        // (n) Found by the enumeration below: rekordbox's pad 1 with a memory
        // cue beside it, 1 ms after another memory cue; Engine's pad 1 is
        // 299 ms later. If Engine wins, rekordbox's pad is matched to
        // Engine's pad, so its memory cue beside it is not matched to that
        // pad as well: it stays.
        {
            Track r = side("rekordbox", 0.0, {memory(10000.0), memory(10001.0), hot(1, 10001.0)});
            Track e = side("engine", 0.0, {memory(10000.0), hot(1, 10300.0)});
            const SyncPlan plan = settlesEitherWay("(n)", r, e, true, 2);
            assert(memoryPositions(plan.cuesIfBWins) == (std::vector<double>{10000.0, 10001.0})
                   && "rekordbox's memory cue beside its own pad stays where it is");
            std::cout << "case (a memory cue beside the loser's own pad stays, no tempo) OK\n";
        }
        // (o) #332: rekordbox holds one memory cue; Engine holds it (cue
        // point and pad 1), a hot loop on pad 4 and pad 2 300 ms later, all
        // without a tempo. rekordbox holds nothing on pads 2 and 4, and an
        // empty pad never beats an Engine cue: whichever side wins, Engine
        // keeps both.
        {
            Track r = side("rekordbox", 0.0, {memory(10000.0)});
            Track e = side("engine", 0.0, {memory(10000.0), loop(hot(4, 10000.0), 14000.0), hot(2, 10300.0)});
            const SyncPlan plan = settlesEitherWay("(o)", r, e, true, 2);
            for (const auto *onto : {&plan.cuesIfAWins, &plan.cuesIfBWins}) {
                assert(hasCueAt(*onto, CuePoint::Kind::Hot, 2, 10300.0) && "Engine DJ's pad 2 stays");
                assert(std::any_of(onto->begin(), onto->end(),
                                   [](const CuePoint &c) {
                                       return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == 4 && c.isLoop
                                           && c.positionMs == 10000.0 && c.loopEndMs == 14000.0;
                                   })
                       && "Engine DJ's hot loop on pad 4 stays");
            }
            std::cout << "case (Engine DJ's pads stay where rekordbox holds none, whoever wins, no tempo) OK\n";
        }
        // (p) #332 review: rekordbox holds a memory cue and a memory loop
        // at one place; Engine holds the cue (cue point and pad 1) and pad
        // 2 300 ms later, without a tempo. rekordbox holds nothing on pad
        // 2, so Engine's pad 2 stays whoever wins; rekordbox's memory loop
        // takes another pad, not that one.
        {
            Track r = side("rekordbox", 0.0, {memory(10000.0), loop(memory(10000.0), 14000.0)});
            Track e = side("engine", 0.0, {memory(10000.0), hot(1, 10000.0), hot(2, 10300.0)});
            const SyncPlan plan = settlesEitherWay("(p)", r, e, true, 2);
            for (const auto *onto : {&plan.cuesIfAWins, &plan.cuesIfBWins}) {
                assert(hasCueAt(*onto, CuePoint::Kind::Hot, 2, 10300.0) && "Engine DJ's pad 2 stays");
            }
            assert(std::any_of(plan.cuesIfAWins.begin(), plan.cuesIfAWins.end(),
                               [](const CuePoint &c) {
                                   return c.kind == CuePoint::Kind::Hot && c.hotCueNumber != 2 && c.isLoop
                                       && c.positionMs == 10000.0 && c.loopEndMs == 14000.0;
                               })
                   && "rekordbox's memory loop goes onto a free pad");
            std::cout << "case (an imported memory loop takes a free pad, not Engine DJ's, no tempo) OK\n";
        }
        // (q) As (p), with pads 3 to 8 on both sides, 200 ms apart: no pad is
        // left for rekordbox's memory loop. Engine's pad 2 still stays; the
        // loop stays off Engine and the question names it, never a silent
        // loss.
        {
            std::vector<CuePoint> rc{memory(10000.0), loop(memory(10000.0), 14000.0)};
            std::vector<CuePoint> ec{memory(10000.0), hot(1, 10000.0), hot(2, 10300.0)};
            for (int pad = 3; pad <= 8; ++pad) {
                rc.push_back(hot(pad, 20000.0 + 1000.0 * pad));
                ec.push_back(hot(pad, 20200.0 + 1000.0 * pad));
            }
            const SyncPlan plan = SyncPlanner::plan(SyncMatch{side("rekordbox", 0.0, rc), side("engine", 0.0, ec)},
                                                    std::chrono::system_clock::now(), std::chrono::system_clock::now());
            assert(plan.needsChoice && "the DJ is asked");
            assert(hasCueAt(plan.cuesIfAWins, CuePoint::Kind::Hot, 2, 10300.0) && "Engine DJ's pad 2 stays");
            assert(std::none_of(plan.cuesIfAWins.begin(), plan.cuesIfAWins.end(),
                                [](const CuePoint &c) { return c.kind == CuePoint::Kind::Hot && c.isLoop; })
                   && "no pad is taken from Engine DJ for the loop");
            assert(plan.reasonText.find("no pad is left for rekordbox's memory loop at 0:10.000") != std::string::npos
                   && "the question names the loop that stays off Engine DJ");
            assert(plan.reasonText.find("If rekordbox wins, Engine DJ pad 2 stays, and no pad is left") != std::string::npos);
            // What the page shows, once: the page adds the left-out cues only
            // where the question does not name them.
            assert(describeCuesLeftOut(plan.cuesLeftOut, plan.reasonText).empty()
                   && "the cue is said once, in the question");
            std::cout << "case (no pad left for an imported memory loop: said, no tempo) OK\n";
        }
        // (r) #333: rekordbox holds pads 1 and 2 at one place and a memory
        // cue 300 ms later; Engine holds pad 1 there and a loop on pad 4,
        // without a tempo. Engine winning takes rekordbox's pad 2 off: the
        // question names it.
        {
            Track r = side("rekordbox", 0.0, {hot(1, 10000.0), hot(2, 10000.0), memory(10300.0)});
            Track e = side("engine", 0.0, {hot(1, 10300.0), loop(hot(4, 10300.0), 14300.0)});
            const SyncPlan plan = settlesEitherWay("(r)", r, e, true, 2);
            assert(plan.reason == SyncPlan::Reason::TempoUnsure);
            assert(plan.reasonText.find("If Engine DJ wins, rekordbox's pad 2 (0:10.000) goes.") != std::string::npos
                   && "the question names the pad Engine DJ's answer takes off");
            std::cout << "case (the pad Engine DJ's answer takes off rekordbox: said, no tempo) OK\n";
        }
        // (s) The no-free-pad path of keeping Engine's pads: Engine holds all
        // eight pads, rekordbox holds a memory cue, a memory loop and pads 1 to 6
        // only, so pads 7 and 8 are Engine's over an empty pad, and no pad is
        // left for the memory cue and loop. Said once: pads 7 and 8 stay,
        // the two do not fit.
        {
            std::vector<CuePoint> rc{memory(10000.0), loop(memory(10000.0), 14000.0)};
            std::vector<CuePoint> ec{memory(10000.0)};
            for (int pad = 1; pad <= 8; ++pad) {
                ec.push_back(hot(pad, 20200.0 + 1000.0 * pad));
                if (pad <= 6) {
                    rc.push_back(hot(pad, 20000.0 + 1000.0 * pad));
                }
            }
            const SyncPlan plan = SyncPlanner::plan(SyncMatch{side("rekordbox", 0.0, rc), side("engine", 0.0, ec)},
                                                    std::chrono::system_clock::now(), std::chrono::system_clock::now());
            assert(plan.needsChoice && plan.reason == SyncPlan::Reason::TempoUnsure);
            for (const int pad : {7, 8}) {
                assert(hasCueAt(plan.cuesIfAWins, CuePoint::Kind::Hot, pad, 20200.0 + 1000.0 * pad)
                       && "Engine DJ's pad stays over the empty one");
            }
            assert(plan.cuesLeftOut.size() == 2 && "the memory cue and the memory loop have no pad");
            assert(plan.reasonText.find("If rekordbox wins, Engine DJ pads 7 and 8 stay, and no pad is left for "
                                        "2 of rekordbox's memory cues and loops.")
                       != std::string::npos
                   && "said with its pads");
            std::cout << "case (all eight Engine DJ pads taken: no pad left, said, no tempo) OK\n";
        }
        // Every shape of up to three cues a side (a memory cue, pads 1 and 2
        // and a loop, at 10000 and 10300 ms; Engine with at most its
        // one cue point and its loop on a pad), without a tempo (TempoUnsure
        // needs that): whoever wins, every save changes its side, no write
        // carries a cue twice, and the track settles within three saves, or
        // the plan is a conflict that writes nothing (the DJ is asked).
        // Some shapes take three saves: a second plain choice after the
        // first (a loop only Engine holds, say), as on master. Where the
        // first plan is a TempoUnsure choice, no save loses a cue
        // (lostCue); after a plain choice the winner's cues stand by design.
        // Kept small for a Debug build; the same check over 10000, 10001 and
        // 10300 ms, pads 1 to 3 and both tempos (342912 shapes) held too.
        if (enumerate) {
            const std::vector<double> places{10000.0, 10300.0};
            const auto atoms = [&](bool engine) {
                std::vector<CuePoint> out;
                for (const double at : places) {
                    out.push_back(memory(at));
                    for (int pad = 1; pad <= 2; ++pad) {
                        out.push_back(hot(pad, at));
                    }
                    out.push_back(engine ? loop(hot(4, at), at + 4000.0) : loop(memory(at), at + 4000.0));
                }
                return out;
            };
            const auto shapes = [&](bool engine) {
                const std::vector<CuePoint> all = atoms(engine);
                std::vector<std::vector<CuePoint>> out{{}};
                const auto fits = [&](const std::vector<CuePoint> &cues) {
                    int cuePoints = 0;
                    for (std::size_t i = 0; i < cues.size(); ++i) {
                        cuePoints += cues[i].kind == CuePoint::Kind::Memory && !cues[i].isLoop;
                        for (std::size_t j = 0; j < i; ++j) {
                            if (cues[i].kind == CuePoint::Kind::Hot && cues[j].kind == CuePoint::Kind::Hot
                                && cues[i].hotCueNumber == cues[j].hotCueNumber) {
                                return false;
                            }
                        }
                    }
                    return !engine || cuePoints <= 1;
                };
                for (std::size_t i = 0; i < all.size(); ++i) {
                    out.push_back({all[i]});
                    for (std::size_t j = i + 1; j < all.size(); ++j) {
                        if (fits({all[i], all[j]})) {
                            out.push_back({all[i], all[j]});
                        }
                        for (std::size_t k = j + 1; k < all.size(); ++k) {
                            if (fits({all[i], all[j], all[k]})) {
                                out.push_back({all[i], all[j], all[k]});
                            }
                        }
                    }
                }
                return out;
            };
            const auto rekordboxShapes = shapes(false);
            const auto engineShapes = shapes(true);
            std::size_t count = 0;
            std::size_t failures = 0;
            std::size_t losses = 0;
            std::size_t noOps = 0;
            std::size_t unsettled = 0;
            for (const auto &rc : rekordboxShapes) {
                for (const auto &ec : engineShapes) {
                    const Track r = side("rekordbox", 0.0, rc);
                    const Track e = side("engine", 0.0, ec);
                    ++count;
                    for (const bool aWins : {true, false}) {
                        const std::string failure = runSaves(r, e, aWins, 3, true, Losses::IfTempoUnsure);
                        if (failure.empty()) {
                            continue;
                        }
                        ++failures;
                        losses += failure.find(" is gone") != std::string::npos;
                        noOps += failure.find(" changes nothing") != std::string::npos;
                        unsettled += failure.find("still planned") != std::string::npos;
                        if (failures <= 20) {
                            std::cerr << "enumerated rekordbox{" << describe(rc) << "} engine{" << describe(ec) << "} "
                                      << (aWins ? "rekordbox" : "Engine DJ") << " wins: " << failure << "\n";
                        }
                    }
                }
            }
            std::cerr << "enumerated " << count << " shapes, " << failures << " failures: " << losses << " losses, "
                      << noOps << " saves that change nothing, " << unsettled << " unsettled\n";
            assert(failures == 0 && "every enumerated shape settles within three saves, each a change, losing nothing");
            std::cout << "case (every small shape without a tempo settles, each save a change) OK\n";
            // The enumeration has a ctest of its own; the plain cases run
            // in sync_planning_test.
            return 0;
        }
    }

    // #267 rework: a memory loop is held by a hot loop at its start only
    // when that hot loop sits on the catalog's own pad. On another pad the
    // loop's differing length is still asked about (LoopEndsDiffer).
    {
        const auto hotLoop = [](int pad, double ms, double endMs) {
            CuePoint c{CuePoint::Kind::Hot, pad, ms, "", ""};
            c.isLoop = true;
            c.loopEndMs = endMs;
            return c;
        };
        const auto memLoop = [](double ms, double endMs) {
            CuePoint c{CuePoint::Kind::Memory, 0, ms, "", ""};
            c.isLoop = true;
            c.loopEndMs = endMs;
            return c;
        };
        // The hot loop on the catalog's own pad (pad 2): held.
        Track own = side("rekordbox", 124.0, {hotLoop(2, 8421.0, 10000.0), memLoop(8421.0, 12000.0)});
        Track ownE = side("engine", 124.0, {hotLoop(2, 8421.0, 10000.0)});
        auto held = SyncPlanner::plan(SyncMatch{own, ownE}, now, now);
        assert(held.kind == SyncPlan::Kind::AlreadyConsistent
               && "a hot loop on the catalog's own pad holds the memory loop");
        // The hot loop on another pad (pad 3, the catalog holds pad 2): the
        // loop's other length is asked about, not silently held.
        Track other = side("rekordbox", 124.0, {hotLoop(2, 8421.0, 10000.0), memLoop(8421.0, 12000.0)});
        Track otherE = side("engine", 124.0, {hotLoop(3, 8421.0, 10000.0)});
        auto asked = SyncPlanner::plan(SyncMatch{other, otherE}, now, now);
        assert(asked.needsChoice && asked.reason == SyncPlan::Reason::LoopEndsDiffer
               && "a hot loop on another pad does not hold the memory loop");
        std::cout << "case (a memory loop is held by a hot loop only on the catalog's own pad) OK\n";
    }

    // Engine gives a pad it was handed no colour for its own default (pad 1
    // yellow, 2 orange, 3 purple, 4 red), so that colour coming back onto
    // rekordbox or OneLibrary is nobody's choice: the pad keeps what it has,
    // no colour included. Any other colour comes across, a pad the target
    // holds nothing on takes Engine's, and Engine is written as before.
    for (const std::string &format : {std::string("rekordbox"), std::string("onelibrary")}) {
        for (const bool engineFirst : {false, true}) {
            const auto cue = [](int pad, double ms, const std::string &colour, double endMs = 0.0) {
                CuePoint c{CuePoint::Kind::Hot, pad, ms, colour, ""};
                c.isLoop = endMs > 0.0;
                c.loopEndMs = endMs;
                return c;
            };
            Track r = makeTrack("r1", "song.mp3", 200.0,
                                {cue(1, 10000.0, "#00FF00"), cue(2, 20000.0, ""), cue(3, 30000.0, "#000000"),
                                 cue(4, 40000.0, "#24FF8C"), cue(6, 60000.0, "", 62000.0), cue(7, 70000.0, "")});
            Track e = makeTrack("e1", "song.mp3", 200.0,
                                {cue(1, 11000.0, "#F4D338"), cue(2, 20000.0, "#EF8130"), cue(3, 30000.0, "#AA55C4"),
                                 cue(4, 40000.0, "#CE3239"), cue(5, 50000.0, "#F4D338"),
                                 cue(6, 60000.0, "#EF8130", 62000.0), cue(7, 70000.0, "#112233")});
            r.format = format;
            e.format = "engine";
            const SyncPlan plan = SyncPlanner::plan(engineFirst ? SyncMatch{e, r} : SyncMatch{r, e}, now, now);
            assert(plan.needsChoice && "pad 1 is in two places");
            const auto colourOn = [](const std::vector<CuePoint> &cues, int pad) {
                for (const CuePoint &c : cues) {
                    if (c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad) {
                        return c.color;
                    }
                }
                assert(false && "the pad is written");
                return std::string();
            };
            const auto &fromEngine = engineFirst ? plan.cuesIfAWins : plan.cuesIfBWins;
            assert(colourOn(fromEngine, 1) == "#00FF00" && "moved in Engine, still rekordbox's green");
            assert(colourOn(fromEngine, 2).empty() && "no colour stays none");
            assert(colourOn(fromEngine, 3).empty() && "black is rekordbox's none");
            assert(colourOn(fromEngine, 4) == "#24FF8C" && "pad 4's default over a colour");
            assert(colourOn(fromEngine, 5) == "#F4D338" && "a new pad takes Engine's colour");
            assert(colourOn(fromEngine, 6).empty() && "a hot loop as a hot cue");
            assert(colourOn(fromEngine, 7) == "#112233" && "a colour that is not the default is a choice");
            const auto &ontoEngine = engineFirst ? plan.cuesIfBWins : plan.cuesIfAWins;
            assert(colourOn(ontoEngine, 1) == "#00FF00");
            assert(colourOn(ontoEngine, 4) == "#24FF8C");
        }
    }
    std::cout << "case (Engine's default pad colour is not carried back) OK\n";

    // Pads 5 to 8: the player's own defaults, and pads 1 to 4 over again,
    // which Seabass wrote there before it knew the player's.
    {
        const std::string player[] = {"#86C64B", "#20C670", "#00A8A9", "#1571E2"};
        const std::string repeated[] = {"#F4D338", "#EF8130", "#AA55C4", "#CE3239"};
        for (const auto *set : {player, repeated}) {
            std::vector<CuePoint> rekordbox{CuePoint{CuePoint::Kind::Hot, 1, 10000.0, "#00FF00", ""}};
            std::vector<CuePoint> engine{CuePoint{CuePoint::Kind::Hot, 1, 11000.0, "#F4D338", ""}};
            for (int pad = 5; pad <= 8; ++pad) {
                rekordbox.push_back({CuePoint::Kind::Hot, pad, pad * 10000.0, "", ""});
                engine.push_back({CuePoint::Kind::Hot, pad, pad * 10000.0, set[pad - 5], ""});
            }
            Track r = makeTrack("r1", "song.mp3", 200.0, rekordbox);
            Track e = makeTrack("e1", "song.mp3", 200.0, engine);
            r.format = "rekordbox";
            e.format = "engine";
            const SyncPlan plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.needsChoice);
            int seen = 0;
            for (const CuePoint &c : plan.cuesIfBWins) {
                if (c.hotCueNumber >= 5) {
                    ++seen;
                    assert(c.color.empty() && "a default on pads 5 to 8 leaves no colour");
                }
            }
            assert(seen == 4);
        }
    }
    std::cout << "case (Engine's defaults on pads 5 to 8, both sets) OK\n";

    // A loop Engine adds beside the pad's cue is new and keeps its own
    // colour. One that takes the cue's place takes its colour, both ways round.
    {
        const auto cue = [](int pad, double ms, const std::string &colour, double endMs = 0.0) {
            CuePoint c{CuePoint::Kind::Hot, pad, ms, colour, ""};
            c.isLoop = endMs > 0.0;
            c.loopEndMs = endMs;
            return c;
        };
        Track r = makeTrack("r1", "song.mp3", 200.0,
                            {cue(1, 10000.0, ""), cue(2, 20000.0, "#00FF00"), cue(3, 30000.0, "#00FF00"),
                             cue(4, 40000.0, "#24FF8C", 42000.0)});
        Track e = makeTrack("e1", "song.mp3", 200.0,
                            {cue(1, 11000.0, "#F4D338"), cue(2, 20000.0, "#EF8130"), cue(2, 25000.0, "#EF8130", 27000.0),
                             cue(3, 30000.0, "#AA55C4", 32000.0), cue(4, 40000.0, "#CE3239")});
        r.format = "rekordbox";
        e.format = "engine";
        const SyncPlan plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(plan.needsChoice);
        const auto colourOf = [&](int pad, bool loop) {
            for (const CuePoint &c : plan.cuesIfBWins) {
                if (c.hotCueNumber == pad && c.isLoop == loop) {
                    return c.color;
                }
            }
            assert(false && "the pad is written");
            return std::string();
        };
        assert(colourOf(2, false) == "#00FF00");
        // Since #516 not beside rekordbox's hot cue 2 but on pad 5, the
        // first pad free in both.
        assert(colourOf(5, true) == "#EF8130" && "an added loop keeps its own colour");
        assert(colourOf(3, true) == "#00FF00" && "a loop in the cue's place takes its colour");
        assert(colourOf(4, false) == "#24FF8C" && "a cue in the loop's place takes its colour");
    }
    std::cout << "case (a loop added beside a cue keeps its own colour) OK\n";

    // The same without a question: Engine's cue goes onto a 0:00 cue
    // rekordbox's export left on the pad, which keeps having no colour.
    {
        Track r = makeTrack("r1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 0.0, "", ""}});
        Track e = makeTrack("e1", "song.mp3", 200.0, {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "#F4D338", ""}});
        r.format = "rekordbox";
        e.format = "engine";
        const SyncPlan plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
        assert(!plan.needsChoice && plan.direction == SyncPlan::Direction::ToA);
        assert(plan.cuesToApply.size() == 1 && plan.cuesToApply[0].positionMs == 30000.0);
        assert(plan.cuesToApply[0].color.empty());
        std::cout << "case (a plain sync onto a pad keeps its lack of colour) OK\n";
    }

    // Engine's rekordbox import gives each palette colour a shade of its own.
    // That shade coming back is nobody's choice: the pad keeps rekordbox's
    // colour. Another pad's shade, a cue without a code and a code whose
    // shade was not measured take Engine's colour, as before.
    {
        struct Pad
        {
            std::uint8_t code;
            const char *own;
            const char *engine;
            const char *written;
        };
        const Pad pads[] = {{0x09, "#00E0FF", "#08E1FF", "#00E0FF"}, {0x16, "#1AFF00", "#2DFF15", "#1AFF00"},
                            {0x21, "#FFD100", "#FFD620", "#FFD100"}, {0x22, "#FFBA00", "#FFC321", "#FFBA00"},
                            {0x2A, "#FF0000", "#FF2929", "#FF0000"}, {0x34, "#FF00E6", "#FF33EB", "#FF00E6"},
                            {0x38, "#B300FF", "#C337FF", "#B300FF"}, {0x2A, "#FF0000", "#C337FF", "#C337FF"},
                            {0x00, "#FF0000", "#FF2929", "#FF2929"}, {0x15, "#00FF00", "#2DFF15", "#2DFF15"},
                            {0x13, "#00FF30", "#12FF3F", "#00FF30"}, {0x2B, "#FF0017", "#FF2A3E", "#FF0017"},
                            {0x08, "#00C4FF", "#07C5FF", "#00C4FF"}, {0x15, "#00FF00", "#14FF14", "#00FF00"},
                            {0x17, "#33FF00", "#45FF16", "#33FF00"}, {0x20, "#FFE800", "#FFEA1F", "#FFE800"},
                            {0x26, "#FF5E00", "#FF7525", "#FF5E00"}, {0x3C, "#4D00FF", "#763BFF", "#4D00FF"}};
        for (std::size_t i = 0; i < std::size(pads); i += 8) {
            std::vector<CuePoint> rekordbox;
            std::vector<CuePoint> engine;
            const std::size_t end = std::min(std::size(pads), i + 8);
            for (std::size_t k = i; k < end; ++k) {
                const int pad = static_cast<int>(k - i) + 1;
                CuePoint own{CuePoint::Kind::Hot, pad, pad * 10000.0, pads[k].own, ""};
                own.paletteCode = pads[k].code;
                rekordbox.push_back(own);
                engine.push_back({CuePoint::Kind::Hot, pad, pad * 10000.0 + 1000.0, pads[k].engine, ""});
            }
            Track r = makeTrack("r1", "song.mp3", 200.0, rekordbox);
            Track e = makeTrack("e1", "song.mp3", 200.0, engine);
            r.format = "rekordbox";
            e.format = "engine";
            const SyncPlan plan = SyncPlanner::plan(SyncMatch{r, e}, now, now);
            assert(plan.needsChoice);
            assert(plan.cuesIfBWins.size() == end - i);
            for (const CuePoint &c : plan.cuesIfBWins) {
                const Pad &want = pads[i + static_cast<std::size_t>(c.hotCueNumber) - 1];
                if (c.color != want.written) {
                    std::cerr << "code " << int(want.code) << " with Engine's " << want.engine << " wrote " << c.color << "\n";
                    assert(false);
                }
            }
        }
    }
    std::cout << "case (Engine's shade of the pad's colour is not carried back) OK\n";

    for (const bool engineIsA : {false, true}) {
        kept_labels::run(engineIsA);
    }
    if (moved_loop::failures > 0) {
        std::cerr << moved_loop::failures << " moved loop checks FAILED\n";
        return 1;
    }
    std::cout << "all cases passed\n";
    return 0;
}
