// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Analyse again's save compares each library's own plan for a track's
// cues with the plan the review showed
// (gui/edit/changes/reanalyse_track_change.hpp: cuesMatchTheReview(),
// engineCuesOntoNewGrid()). rekordbox keeps whole ms and Engine samples,
// so near the track's start the hold at 0 meets each library's copy of a
// cue differently. The grid moves by -2.2 ms, its first beat at 2.2 ms:
//
// 1. An intro loop at 2 ms in rekordbox, 2.4 ms in Engine: rekordbox's
//    start is held at 0, Engine's is not; both are the same loop, and
//    Engine's moves.
// 2. A cue at 1.1 ms in one library and 0.8 ms in the other: one a move
//    of 1.1 ms, the other under the minimum; the same cue, either way
//    round, in rekordbox's comparison and in Engine's.
// 3. A cue on another beat, or another pad, is still another cue.
// 4. Engine's main cue follows a memory cue by the grid's move at its
//    beat and is never put before the track's start.
// 5. The grids start on different beats (#247): the main cue follows by
//    the move of the beat the review found, not by the beat of the same
//    number in the new grid, which is a whole beat away.

#include <algorithm>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "domain/cue_tolerance.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"

using namespace seabass;
using application::CueGridPlan;
using gui::ReanalyseTrackChange;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

std::vector<double> grid(double first, double spacing, int count)
{
    std::vector<double> beats;
    for (int i = 0; i < count; ++i) {
        beats.push_back(first + i * spacing);
    }
    return beats;
}

domain::CuePoint hot(int pad, double ms)
{
    domain::CuePoint cue;
    cue.kind = domain::CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    return cue;
}

domain::CuePoint hotLoop(int pad, double from, double to)
{
    domain::CuePoint cue = hot(pad, from);
    cue.isLoop = true;
    cue.loopEndMs = to;
    return cue;
}

domain::CuePoint memory(double ms)
{
    domain::CuePoint cue;
    cue.positionMs = ms;
    return cue;
}

bool closeTo(double a, double b)
{
    return std::abs(a - b) < 1e-6;
}

}  // namespace

int main()
{
    const std::vector<double> oldBeats = grid(2.2, 500.0, 40);
    const std::vector<double> newBeats = grid(0.0, 500.0, 40);
    const double tolerance = domain::cueToleranceMsFor(120.0, 120.0);
    const auto plan = [&](const std::vector<domain::CuePoint> &cues) {
        return application::planCueGridMoves(cues, oldBeats, newBeats);
    };

    // 1.
    {
        const std::vector<domain::CuePoint> rekordbox{hotLoop(1, 2.0, 2002.0)};
        const std::vector<domain::CuePoint> engine{hotLoop(1, 2.4, 2002.4)};
        const CueGridPlan review = plan(rekordbox);
        check(review.moves.size() == 1, "the review moves the intro loop");
        check(ReanalyseTrackChange::cuesMatchTheReview(review, plan(rekordbox), tolerance),
              "rekordbox's own plan is the review's");
        check(ReanalyseTrackChange::cuesMatchTheReview(plan(engine), plan(rekordbox), tolerance),
              "the loop held at 0 and the one not held are one loop");
        check(ReanalyseTrackChange::cuesMatchTheReview(review, plan(engine), tolerance),
              "and the other way round");
        const auto moved = ReanalyseTrackChange::engineCuesOntoNewGrid(review, engine, oldBeats, newBeats, tolerance);
        check(moved.has_value(), "Engine's loop is the review's");
        if (moved) {
            check(closeTo(moved->at(0).positionMs, 0.2) && closeTo(moved->at(0).loopEndMs, 2000.2),
                  "Engine's loop moves by the grid's -2.2 ms, its end on its beat, got "
                      + std::to_string(moved->at(0).positionMs) + " to " + std::to_string(moved->at(0).loopEndMs));
        }
        std::cout << "case 1 (an intro loop at 2 ms and 2.4 ms: one loop, and Engine's moves) done\n";
    }

    // 2.
    {
        for (const bool rekordboxMoves : {true, false}) {
            const std::string way = rekordboxMoves ? "1.1 ms in the review, 0.8 ms in the library"
                                                   : "0.8 ms in the review, 1.1 ms in the library";
            const double shown = rekordboxMoves ? 1.1 : 0.8;
            const double held = rekordboxMoves ? 0.8 : 1.1;
            const CueGridPlan review = plan({hot(2, shown), hotLoop(1, 2.0, 2002.0)});
            check(ReanalyseTrackChange::cuesMatchTheReview(review, plan({hot(2, held), hotLoop(1, 2.0, 2002.0)}),
                                                           tolerance),
                  way + ": rekordbox's comparison takes them for one cue");
            check(ReanalyseTrackChange::cuesMatchTheReview(review, plan({memory(held), hotLoop(1, 2.0, 2002.0)}),
                                                           tolerance)
                      == false,
                  way + ": a memory cue is not a hot cue");
            const auto moved = ReanalyseTrackChange::engineCuesOntoNewGrid(
                review, {hot(2, held), hotLoop(1, 2.4, 2002.4)}, oldBeats, newBeats, tolerance);
            check(moved.has_value(), way + ": Engine's comparison takes them for one cue");
            if (moved) {
                check(moved->at(0).positionMs >= 0.0 && moved->at(0).positionMs < 1.0,
                      way + ": Engine's cue is at the start or within a millisecond of it");
                check(closeTo(moved->at(1).positionMs, 0.2), way + ": and its loop moves");
            }
            // Memory cues, as rekordbox holds them.
            check(ReanalyseTrackChange::cuesMatchTheReview(plan({memory(shown)}), plan({memory(held)}), tolerance),
                  way + ": a memory cue the same way");
        }
        std::cout << "case 2 (a cue at 1.1 ms and its copy at 0.8 ms: one cue, either way round) done\n";
    }

    // 3.
    {
        const CueGridPlan review = plan({hot(2, 1.1)});
        check(!ReanalyseTrackChange::cuesMatchTheReview(review, plan({hot(3, 0.8)}), tolerance),
              "another pad is another cue");
        check(!ReanalyseTrackChange::engineCuesOntoNewGrid(review, {hot(3, 0.8)}, oldBeats, newBeats, tolerance),
              "Engine's cue on another pad is another cue");
        check(!ReanalyseTrackChange::cuesMatchTheReview(review, plan({hot(2, 502.0)}), tolerance),
              "a cue on another beat is another cue");
        check(!ReanalyseTrackChange::cuesMatchTheReview(review, plan({}), tolerance), "no cue is not the review's cue");
        check(!ReanalyseTrackChange::cuesMatchTheReview(plan({}), review, tolerance),
              "a library moving a cue the review does not hold is not the review");
        // A loop whose end is on a beat in one library and not in the
        // other is another loop.
        check(!ReanalyseTrackChange::cuesMatchTheReview(plan({hotLoop(1, 2.0, 2002.0)}), plan({hotLoop(1, 2.0, 1802.0)}),
                                                        tolerance),
              "a loop ending on another beat is another loop");
        std::cout << "case 3 (another pad, another beat, no cue: another cue) done\n";
    }

    // 4.
    {
        // The review moves a memory cue from 3.0 ms by the grid's -2.2 ms
        // (not held); Engine's main cue at 1.5 ms is that cue, and goes
        // to the start, not to -0.7 ms.
        const CueGridPlan review = plan({memory(3.0)});
        check(review.moves.size() == 1 && closeTo(review.moves[0].newMs, 0.8), "the review moves the memory cue");
        const auto moved =
            ReanalyseTrackChange::engineCuesOntoNewGrid(review, {memory(1.5), hot(1, 2.4)}, oldBeats, newBeats, tolerance);
        check(moved.has_value(), "Engine's cues are the review's");
        if (moved) {
            check(closeTo(moved->at(0).positionMs, 0.0),
                  "the main cue goes to the start and never before it, got " + std::to_string(moved->at(0).positionMs));
        }
        // Not near the start: by the grid's move at its beat.
        const CueGridPlan later = plan({memory(1003.0)});
        const auto follows =
            ReanalyseTrackChange::engineCuesOntoNewGrid(later, {memory(1001.5)}, oldBeats, newBeats, tolerance);
        check(follows && closeTo(follows->at(0).positionMs, 999.3), "the main cue follows by the grid's move");
        std::cout << "case 4 (Engine's main cue follows by the grid's move, never before the start) done\n";
    }

    // 5.
    {
        // 500 ms a beat: the old grid from 1100, the new one from 604, so
        // old beat 2 (2100) is new beat 3 (2104). A memory cue at 2101
        // moves by +4 in the review; Engine's main cue at 2101 is that
        // cue and goes to 2105. By the beat of the same number it would
        // have gone to 1605.
        std::vector<double> oldGrid;
        std::vector<double> newGrid;
        for (int i = 0; i < 40; ++i) {
            oldGrid.push_back(1100.0 + 500.0 * i);
            newGrid.push_back(604.0 + 500.0 * i);
        }
        newGrid.push_back(604.0 + 500.0 * 40);
        const CueGridPlan review = application::planCueGridMoves({memory(2101.0), hot(1, 3100.0)}, oldGrid, newGrid);
        check(review.moves.size() == 2 && review.moves[0].beat == 2 && review.moves[0].newBeat == 3
                  && closeTo(review.moves[0].newMs, 2105.0),
              "the review moves the memory cue to the same beat, numbered 3 in the new grid");
        const auto moved =
            ReanalyseTrackChange::engineCuesOntoNewGrid(review, {memory(2101.0), hot(1, 3100.0)}, oldGrid, newGrid, tolerance);
        check(moved.has_value(), "Engine's cues are the review's");
        if (moved) {
            check(closeTo(moved->at(0).positionMs, 2105.0),
                  "the main cue follows the beat the review found, got " + std::to_string(moved->at(0).positionMs));
            check(closeTo(moved->at(1).positionMs, 3104.0), "the pad moves to its beat too");
        }
        std::cout << "case 5 (the grids start on different beats: the main cue follows the beat the review found) done\n";
    }

    // 6. An Engine row on its own (#260): what is a cue of the review does
    // what that one does, the rest follows its own beat or stays.
    {
        using Cues = std::vector<domain::CuePoint>;
        const std::vector<double> was = grid(40.0, 500.0, 40);
        const std::vector<double> now = grid(52.0, 500.0, 40);
        const Cues shown{hot(1, 1040.0), hotLoop(2, 2040.0, 4040.0), hot(3, 3180.0), memory(5040.0), memory(6040.0)};
        const CueGridPlan review = application::planCueGridMoves(shown, was, now);
        const auto in = [&](const Cues &cues) {
            return ReanalyseTrackChange::engineRowOntoNewGrid(review, shown, cues, was, now, tolerance, 0.0);
        };
        const auto places = [&](const Cues &cues, const std::vector<double> &wanted, const std::string &what) {
            const auto row = in(cues);
            check(row.moved.size() == wanted.size(), what + ": no cue added or gone");
            for (std::size_t i = 0; i < wanted.size() && i < row.moved.size(); ++i) {
                check(closeTo(row.moved[i].positionMs, wanted[i]),
                      what + ": cue " + std::to_string(i) + " at " + std::to_string(row.moved[i].positionMs));
            }
            return row;
        };
        // All of the review's, a memory cue on a pad and one as the main cue.
        auto row = places({hot(1, 1040.4), hotLoop(2, 2040.0, 4040.0), hot(3, 3180.0), hot(4, 5040.0), memory(5040.0)},
                          {1052.4, 2052.0, 3180.0, 5052.0, 5052.0}, "the review's");
        check(row.own.empty() && row.ownStay.empty() && closeTo(row.moved[1].loopEndMs, 4052.0), "nothing is Engine's own");
        // Pad 1 missing, pad 2 on another beat, pad 6 Engine's, pad 7 off a beat.
        row = places({hotLoop(2, 2540.0, 4540.0), hot(6, 9041.0), hot(7, 9200.0)}, {2552.0, 9053.0, 9200.0}, "Engine's own");
        check(row.own.size() == 2 && row.ownStay.size() == 1 && row.ownStay[0].hotCueNumber == 7,
              "two of its own move, one stays and is named");
        // Either side of the 5 ms that are on a beat: the same cue still.
        row = places({hot(1, 1036.0), hot(3, 3182.0)}, {1048.0, 3182.0}, "a little apart");
        check(row.own.empty() && row.ownStay.empty(), "a little apart is the same cue");
        // The same pad half a beat off: not on a beat, so it stays.
        row = places({hot(1, 1200.0)}, {1200.0}, "off the beat");
        check(row.ownStay.size() == 1, "and is named");
        // The main cue away from every memory cue: its own beat, or it stays unnamed.
        row = places({memory(9040.0)}, {9052.0}, "the main cue");
        check(row.own.size() == 1 && row.own[0].kind == domain::CuePoint::Kind::Memory, "the main cue is Engine's own");
        row = places({memory(9200.0)}, {9200.0}, "a main cue off the beat");
        check(row.own.empty() && row.ownStay.empty(), "a main cue off the beat is not named");
        // Earlier by 40 ms: never onto the very start, which Engine reads as no cue.
        const auto start = ReanalyseTrackChange::engineRowOntoNewGrid(
            application::planCueGridMoves({hot(1, 40.0)}, was, grid(0.0, 500.0, 41)), {hot(1, 40.0)},
            {memory(40.0), hot(5, 40.0)}, was, grid(0.0, 500.0, 41), tolerance, 0.0);
        check(closeTo(start.moved[0].positionMs, 40.0) && closeTo(start.moved[1].positionMs, 40.0), "not onto the track's start");
        // Two grids too different: nothing moves, Engine's own is named.
        CueGridPlan tooMuch;
        tooMuch.verdict = CueGridPlan::Verdict::GridChangedTooMuch;
        const auto left = ReanalyseTrackChange::engineRowOntoNewGrid(tooMuch, shown, {hot(1, 1040.0), hot(6, 9040.0)}, was,
                                                                     now, tolerance, 0.0);
        check(closeTo(left.moved[1].positionMs, 9040.0) && left.own.empty() && left.ownStay.size() == 1, "too different: all stay");
        // An MP3: Engine's 0:00 is at 51 ms here. The first beat goes from
        // 90 to 51 (or 30, before it): the main cue stays, a memory cue's
        // or Engine's own; a pad goes to 0:00 and no further; a loop that
        // would have nothing left stays.
        for (const double first : {51.0, 51.6, 30.0}) {
            const std::vector<double> from = grid(90.0, 500.0, 40);
            const std::vector<double> to = grid(first, 500.0, 40);
            const Cues cues{memory(90.0), hot(1, 90.0), hotLoop(2, 90.0, 100.0), hot(5, 90.0), hot(6, 590.0)};
            for (const Cues &rekordbox : {Cues{hot(1, 90.0), hotLoop(2, 90.0, 100.0), memory(90.0)},
                                          Cues{hot(1, 90.0), hotLoop(2, 90.0, 100.0)}}) {
                const auto mp3 = ReanalyseTrackChange::engineRowOntoNewGrid(
                    application::planCueGridMoves(rekordbox, from, to), rekordbox, cues, from, to, tolerance, 51.0);
                const std::string at = "MP3, first beat at " + std::to_string(first);
                check(closeTo(mp3.moved[0].positionMs, 90.0), at + ": the main cue stays");
                check(closeTo(mp3.moved[1].positionMs, std::max(51.0, first)), at + ": the pad is not before Engine's 0:00");
                check(mp3.moved[2].loopEndMs - mp3.moved[2].positionMs >= 1.0, at + ": the loop is still one");
                check(closeTo(mp3.moved[4].positionMs, 500.0 + first), at + ": a later cue follows");
            }
        }
        // Only Engine holds cues, and the grids differ too much: said so.
        ReanalyseTrackChange::CueReview only;
        only.oldBeats = was;
        only.newBeats = grid(40.0, 430.0, 40);
        only.oldBpm = 120.0;
        only.setEngineRows({{"1", {hot(1, 9040.0)}}});
        check(only.gridTooDifferent() && only.following().moves.empty(), "Engine's cue cannot follow: too different");
        only.newBeats = now;
        only.setEngineRows({{"1", {hot(1, 9200.0)}}});
        check(!only.gridTooDifferent() && only.engineOwnStay.size() == 1, "one off the beat is not");
        std::cout << "case 6 (an Engine row on its own) done\n";
    }

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "reanalyse_cue_comparison_test: all passed\n";
    return 0;
}
