// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Cues and loops on a beat of a track's old grid, carried to the same
// beat of its new one (Analyse again), whatever beat each grid starts on:
//
// 1. A cue on a beat moves with it; one off every beat stays; one within
//    5 ms of a beat moves and keeps its offset from it.
// 2. A loop keeps its length in beats: an end on a beat follows its own
//    beat, an end off the beats moves by the start's amount.
// 3. A move under 1 ms is no move.
// 4. A grid at another tempo, one shifted by half a beat, one shorter
//    than the cue's beat: GridChangedTooMuch, nothing moves.
// 5. No old grid: nothing moves.
// 6. cuesMovedOntoNewGrid() moves exactly the planned cues, colour, name
//    and pad kept.
// 7. The track whose cues follow on their own: its largest move, a loop's
//    end counted, earlier moves by their amount, under the threshold (at
//    it is not under); a threshold of 0 asks always; a plan that moves
//    nothing, or whose grid changed too much, never follows.
// 8. A move counts as stored too: rekordbox keeps whole ms, each position
//    cut, so 1100.0 to 1090.7 is a move of 10, not of 9.3.
// 9. A start that would come out before 0 lands on 0; a loop held there
//    ends on its beat when its end was on one, and keeps its length when
//    not; the amounts counted are the moves as made; a cue whose held
//    move is under 1 ms stays, kept in the plan as the move it would make.
// 10. The reviewer's two tracks near the start: an intro loop at 2 ms in
//    rekordbox and 2.4 ms in Engine, a cue at 1.1 ms and its copy at
//    0.8 ms, the grid moving by -2.2 ms: the same beats either way.
// 11. The new grid starts a beat earlier, a beat later, or several beats
//    off, the beats otherwise a few ms apart (#247): cues and both ends
//    of loops move along, each beat found by its time, not its number.
// 12. Still changed too much: half a beat out, double or half the tempo,
//    another tempo, a drift past the quarter later in the track, and a
//    beat the new grid no longer has.
// 13. A cue before the old grid's first beat or after its last is on no
//    beat and stays, however the new grid starts.
// 14. The grids are lined up by most of their beats, not by the first: an
//    old first beat 180 or 300 ms late (as rekordbox's grids have) still
//    moves the cues on the other beats; a cue on that late beat itself
//    makes the track changed too much.
// 15. A lone cue on the first beat at half or double the tempo stays:
//    one beat cannot line two grids up.
// 16. A beat missing in the middle of the old grid: the stretch before
//    it is lined up and its cues move; a cue past the gap is on a beat
//    the new grid has a whole beat away, and the track is changed too
//    much.
// 17. Fewer than eight beats in the stretch both grids cover: every one
//    has to agree. A beat the new grid no longer has at the start (a
//    number below 0 once lined up) is changed too much.

#include <cassert>
#include <cmath>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "application/use_cases/carry_cues_to_new_grid.hpp"

using namespace seabass;
using application::CueGridPlan;

namespace
{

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
    cue.color = "#FF0000";
    cue.comment = "pad " + std::to_string(pad);
    return cue;
}

domain::CuePoint memory(double ms)
{
    domain::CuePoint cue;
    cue.positionMs = ms;
    return cue;
}

domain::CuePoint loop(double from, double to)
{
    domain::CuePoint cue = hot(4, from);
    cue.isLoop = true;
    cue.loopEndMs = to;
    return cue;
}

bool closeTo(double a, double b)
{
    return std::abs(a - b) < 1e-6;
}

}  // namespace

int main()
{
    // 500 ms a beat from 100 ms; the new grid the same, 40 ms later.
    const std::vector<double> oldGrid = grid(100.0, 500.0, 40);
    const std::vector<double> later = grid(140.0, 500.0, 40);

    // 1.
    {
        const std::vector<domain::CuePoint> cues{hot(1, 1100.0), memory(1350.0), hot(2, 2103.0), memory(2096.0)};
        const CueGridPlan plan = application::planCueGridMoves(cues, oldGrid, later);
        assert(plan.verdict == CueGridPlan::Verdict::Moves);
        assert(plan.moves.size() == 3 && plan.offBeat == 1 && plan.alreadyThere == 0);
        assert(plan.moves[0].cueIndex == 0 && plan.moves[0].beat == 2 && closeTo(plan.moves[0].newMs, 1140.0));
        assert(plan.moves[1].cueIndex == 2 && plan.moves[1].beat == 4 && closeTo(plan.moves[1].newMs, 2143.0));
        assert(plan.moves[2].cueIndex == 3 && closeTo(plan.moves[2].newMs, 2136.0));
        std::cout << "case 1 (on a beat moves with it, off every beat stays, within 5 ms keeps its offset) OK\n";
    }

    // 1b. More than 5 and up to 20 ms off: follows its beat only where
    //     staying would leave it further from a new beat than it is today.
    {
        using application::GridAtCues;
        const std::vector<double> old = grid(1100.0, 500.0, 40);
        const std::vector<double> by8 = grid(1108.0, 500.0, 40);
        const std::vector<double> by12 = grid(1112.0, 500.0, 40);
        const std::vector<double> by40 = grid(1140.0, 500.0, 40);

        const CueGridPlan stays = application::planCueGridMoves({memory(2112.0)}, old, by12);
        assert(stays.verdict == CueGridPlan::Verdict::NothingMoves && stays.offBeat == 0 && stays.alreadyThere == 1);
        assert(application::gridAtCues({memory(2112.0)}, old, by12) == GridAtCues::Same);

        const CueGridPlan moves = application::planCueGridMoves({memory(2112.0)}, old, by40);
        assert(moves.moves.size() == 1 && closeTo(moves.moves[0].newMs, 2152.0) && moves.moves[0].beat == 2);
        assert(application::gridAtCues({memory(2112.0)}, old, by40) == GridAtCues::Moves);

        // Up to 5 ms it goes along even where staying would be nearer.
        assert(closeTo(application::planCueGridMoves({memory(2105.0)}, old, by8).moves.at(0).newMs, 2113.0));
        assert(application::planCueGridMoves({memory(2105.1)}, old, by8).moves.empty());
        // 20 ms is on a beat, 20.1 on none.
        assert(application::planCueGridMoves({memory(2120.0)}, old, by40).offBeat == 0);
        assert(application::planCueGridMoves({memory(2120.1)}, old, by40).offBeat == 1);

        // Grids that do not line up keep no cue point either.
        assert(application::planCueGridMoves({memory(2112.0)}, old, grid(1112.0, 250.0, 80)).verdict
               == CueGridPlan::Verdict::GridChangedTooMuch);

        // A loop's end by itself, both ways round.
        const CueGridPlan endStays = application::planCueGridMoves({loop(2100.0, 4112.0)}, old, by12);
        assert(endStays.moves.size() == 1 && closeTo(endStays.moves[0].newMs, 2112.0)
               && closeTo(endStays.moves[0].newEndMs, 4112.0) && endStays.moves[0].endStays);
        const CueGridPlan endMoves = application::planCueGridMoves({loop(2100.0, 4112.0)}, old, by40);
        assert(endMoves.moves.size() == 1 && closeTo(endMoves.moves[0].newEndMs, 4152.0));
        const CueGridPlan startStays = application::planCueGridMoves({loop(2112.0, 4100.0)}, old, by12);
        assert(startStays.moves.size() == 1 && closeTo(startStays.moves[0].newMs, 2112.0)
               && closeTo(startStays.moves[0].newEndMs, 4112.0) && startStays.moves[0].startStays);
        // Both ends about as far beside their beats: the start decides, and
        // the loop keeps its length (a millisecond would split them).
        struct Pair
        {
            double start, end, firstBeat;
        };
        for (const Pair &p : {Pair{2115.0, 4116.0, 1131.0}, Pair{2110.0, 4111.0, 1121.0}, Pair{2105.0, 4106.0, 1110.0}}) {
            const double by = p.firstBeat - 1100.0;
            const CueGridPlan both = application::planCueGridMoves({loop(p.start, p.end)}, old, grid(p.firstBeat, 500.0, 40));
            assert(both.moves.size() == 1 && !both.moves[0].startStays && !both.moves[0].endStays);
            assert(closeTo(both.moves[0].newMs, p.start + by) && closeTo(both.moves[0].newEndMs, p.end + by));
        }
        const std::vector<double> by31 = grid(1131.0, 500.0, 40);
        const CueGridPlan neither = application::planCueGridMoves({loop(2116.0, 4115.0)}, old, by31);
        assert(neither.verdict == CueGridPlan::Verdict::NothingMoves && neither.alreadyThere == 1);
        assert(application::gridAtCues({loop(2116.0, 4115.0)}, old, by31) == GridAtCues::Same);
        // A loop shorter than that keeps its length.
        const CueGridPlan tiny = application::planCueGridMoves({loop(2100.0, 2112.0)}, old, by12);
        assert(tiny.moves.size() == 1 && closeTo(tiny.moves[0].newMs, 2112.0)
               && closeTo(tiny.moves[0].newEndMs, 2124.0));
        std::cout << "case 1b (a little off its beat: follows only where staying would be worse) OK\n";
    }

    // 2.
    {
        // On beats 2 and 6: both ends follow their beats.
        const std::vector<double> slower = [] {
            std::vector<double> beats = grid(140.0, 500.0, 40);
            for (std::size_t i = 0; i < beats.size(); ++i) {
                beats[i] += static_cast<double>(i) * 2.0;  // 2 ms longer a beat
            }
            return beats;
        }();
        CueGridPlan plan = application::planCueGridMoves({loop(1100.0, 3100.0)}, oldGrid, slower);
        assert(plan.moves.size() == 1 && plan.moves[0].isLoop && plan.moves[0].endBeat == 6u);
        assert(closeTo(plan.moves[0].newMs, 1144.0) && closeTo(plan.moves[0].newEndMs, 3152.0));
        // An end off the beats moves by the start's amount.
        plan = application::planCueGridMoves({loop(1100.0, 1350.0)}, oldGrid, slower);
        assert(plan.moves.size() == 1 && !plan.moves[0].endBeat && closeTo(plan.moves[0].newEndMs, 1394.0));
        // A loop whose start is off the beats stays, however its end lies.
        plan = application::planCueGridMoves({loop(1350.0, 2100.0)}, oldGrid, slower);
        assert(plan.moves.empty() && plan.offBeat == 1);
        std::cout << "case 2 (a loop keeps its length in beats) OK\n";
    }

    // 3.
    {
        const CueGridPlan plan = application::planCueGridMoves({hot(1, 1100.0)}, oldGrid, grid(100.6, 500.0, 40));
        assert(plan.moves.empty() && plan.alreadyThere == 1 && plan.verdict == CueGridPlan::Verdict::NothingMoves);
        assert(application::planCueGridMoves({hot(1, 1100.0)}, oldGrid, grid(101.2, 500.0, 40)).moves.size() == 1);
        std::cout << "case 3 (under 1 ms is no move) OK\n";
    }

    // 4.
    {
        const std::vector<domain::CuePoint> cues{hot(1, 1100.0), hot(2, 12100.0)};
        // At 3% another tempo, beat 24 is 360 ms off: more than 125.
        CueGridPlan plan = application::planCueGridMoves(cues, oldGrid, grid(100.0, 485.0, 40));
        assert(plan.verdict == CueGridPlan::Verdict::GridChangedTooMuch && plan.moves.empty());
        plan = application::planCueGridMoves(cues, oldGrid, grid(350.0, 500.0, 40));
        assert(plan.verdict == CueGridPlan::Verdict::GridChangedTooMuch && plan.moves.empty());
        plan = application::planCueGridMoves(cues, oldGrid, grid(140.0, 500.0, 10));
        assert(plan.verdict == CueGridPlan::Verdict::GridChangedTooMuch && plan.moves.empty());
        // A quarter of a beat is still the same beat.
        plan = application::planCueGridMoves(cues, oldGrid, grid(224.0, 500.0, 40));
        assert(plan.verdict == CueGridPlan::Verdict::Moves && plan.moves.size() == 2);
        // A loop whose end beat cannot be trusted: too much as well.
        plan = application::planCueGridMoves({loop(1100.0, 18100.0)}, oldGrid, grid(100.0, 496.0, 40));
        assert(plan.verdict == CueGridPlan::Verdict::GridChangedTooMuch);
        std::cout << "case 4 (another tempo, half a beat off, a shorter grid: nothing moves) OK\n";
    }

    // 5.
    {
        const CueGridPlan plan = application::planCueGridMoves({hot(1, 1100.0)}, {}, later);
        assert(plan.verdict == CueGridPlan::Verdict::NoOldGrid && plan.moves.empty());
        assert(application::planCueGridMoves({hot(1, 100.0)}, {100.0}, later).verdict == CueGridPlan::Verdict::NoOldGrid);
        std::cout << "case 5 (no old grid: nothing moves) OK\n";
    }

    // 6.
    {
        const std::vector<domain::CuePoint> cues{hot(1, 1100.0), memory(1350.0), loop(2100.0, 3100.0)};
        const CueGridPlan plan = application::planCueGridMoves(cues, oldGrid, later);
        const std::vector<domain::CuePoint> moved = application::cuesMovedOntoNewGrid(cues, plan);
        assert(moved.size() == 3);
        assert(closeTo(moved[0].positionMs, 1140.0) && moved[0].color == "#FF0000" && moved[0].comment == "pad 1"
               && moved[0].hotCueNumber == 1 && moved[0].kind == domain::CuePoint::Kind::Hot);
        assert(closeTo(moved[1].positionMs, 1350.0));
        assert(closeTo(moved[2].positionMs, 2140.0) && closeTo(moved[2].loopEndMs, 3140.0) && moved[2].hotCueNumber == 4);
        std::cout << "case 6 (the planned cues moved, the rest of each cue kept) OK\n";
    }

    // 7.
    {
        // Each beat 1 ms further than the one before, beat 0 by 4 ms: a
        // loop from beat 2 (6 ms) to beat 8 (12 ms).
        const std::vector<double> stretched = [] {
            std::vector<double> beats = grid(104.0, 500.0, 40);
            for (std::size_t i = 0; i < beats.size(); ++i) {
                beats[i] += static_cast<double>(i);
            }
            return beats;
        }();
        const CueGridPlan withLoop =
            application::planCueGridMoves({hot(1, 1100.0), loop(1100.0, 4100.0)}, oldGrid, stretched);
        assert(withLoop.verdict == CueGridPlan::Verdict::Moves && withLoop.moves.size() == 2);
        assert(closeTo(application::largestCueMoveMs(withLoop), 12.0));
        // The start alone (6 ms) is under 10; the loop's end is not.
        assert(!application::cuesFollowOnTheirOwn(withLoop, 10.0));
        assert(!application::cuesFollowOnTheirOwn(withLoop, 12.0));
        assert(application::cuesFollowOnTheirOwn(withLoop, 12.5));
        // Earlier by 8 ms is a move of 8.
        const CueGridPlan earlier = application::planCueGridMoves({hot(1, 1100.0)}, oldGrid, grid(92.0, 500.0, 40));
        assert(closeTo(application::largestCueMoveMs(earlier), 8.0));
        assert(application::cuesFollowOnTheirOwn(earlier, 10.0));
        assert(!application::cuesFollowOnTheirOwn(earlier, 8.0));
        assert(!application::cuesFollowOnTheirOwn(earlier, 0.0));
        // Nothing to move, or a grid not to be trusted: never.
        const CueGridPlan nothing = application::planCueGridMoves({memory(1350.0)}, oldGrid, later);
        assert(nothing.verdict == CueGridPlan::Verdict::NothingMoves && application::largestCueMoveMs(nothing) == 0.0);
        assert(!application::cuesFollowOnTheirOwn(nothing, 100.0));
        const CueGridPlan tooMuch = application::planCueGridMoves({hot(1, 1100.0)}, oldGrid, grid(350.0, 500.0, 40));
        assert(!application::cuesFollowOnTheirOwn(tooMuch, 100.0));
        std::cout << "case 7 (the largest move, a loop's end too, under the threshold follows on its own; at it, or "
                     "at 0, asks) OK\n";
    }

    // 8.
    {
        // The new grid 9.3 ms earlier. A cue at 1100.0 lands at 1090.7,
        // stored as 1090: a move of 10 whole ms, not under 10.
        const std::vector<double> earlier = grid(90.7, 500.0, 40);
        const CueGridPlan whole = application::planCueGridMoves({hot(1, 1100.0)}, oldGrid, earlier);
        assert(whole.verdict == CueGridPlan::Verdict::Moves && whole.moves.size() == 1);
        assert(closeTo(whole.moves[0].newMs - whole.moves[0].oldMs, -9.3));
        assert(closeTo(application::cueMoveMs(1100.0, 1090.7), 10.0));
        assert(closeTo(application::largestCueMoveMs(whole), 10.0));
        assert(!application::cuesFollowOnTheirOwn(whole, 10.0));
        assert(application::cuesFollowOnTheirOwn(whole, 11.0));
        // From 1100.5 to 1091.2 is stored as 1100 to 1091: 9 whole ms, and
        // the move itself, 9.3, is the larger.
        const CueGridPlan under = application::planCueGridMoves({hot(1, 1100.5)}, oldGrid, earlier);
        assert(closeTo(application::largestCueMoveMs(under), 9.3));
        assert(application::cuesFollowOnTheirOwn(under, 10.0));
        // A loop whose start is stored 9 ms earlier and whose end 10: the
        // end decides.
        const CueGridPlan withLoop = application::planCueGridMoves({loop(2100.5, 3100.0)}, oldGrid, earlier);
        assert(withLoop.moves.size() == 1 && withLoop.moves[0].isLoop);
        assert(closeTo(application::largestCueMoveMs(withLoop), 10.0));
        assert(!application::cuesFollowOnTheirOwn(withLoop, 10.0));
        std::cout << "case 8 (a move just under the threshold that is stored as a whole ms at it does not follow on "
                     "its own; a loop's stored end counts) OK\n";
    }

    // 9.
    {
        // The old grid's first beat at 4 ms, the new one's at 0: a cue on
        // that beat at 1 ms would land at -3 ms, and lands on 0 instead.
        const std::vector<double> late = grid(4.0, 500.0, 40);
        const std::vector<double> early = grid(0.0, 500.0, 40);
        const CueGridPlan plan =
            application::planCueGridMoves({memory(1.0), loop(2.0, 504.0), hot(2, 0.5), hot(3, 6.0)}, late, early);
        assert(plan.verdict == CueGridPlan::Verdict::Moves);
        // 0.5 ms would move by -0.5 ms once held at 0: no move.
        assert(plan.alreadyThere == 1);
        assert(plan.moves.size() == 3);
        for (const auto &move : plan.moves) {
            assert(move.newMs >= 0.0 && (!move.isLoop || move.newEndMs >= 0.0));
        }
        assert(plan.moves[0].cueIndex == 0 && closeTo(plan.moves[0].newMs, 0.0));
        // The loop's start held at 0 moved by 2 ms; its end, on beat 1,
        // still follows its beat: 504 to 500, the loop's beat of the new
        // grid, not 502 as the length in ms would have it.
        const auto &held = plan.moves[1];
        assert(held.isLoop && closeTo(held.newMs, 0.0) && closeTo(held.newEndMs, 500.0));
        assert(held.endBeat == 1u);
        // Not held: 6.0 moves by the full -4 ms.
        assert(plan.moves[2].cueIndex == 3 && closeTo(plan.moves[2].newMs, 2.0));
        // The amounts are the moves as made: the held cue moved 1 ms, the
        // held loop's start 2 ms and its end 4 ms, where the grid moved 4.
        const CueGridPlan heldOnly = application::planCueGridMoves({memory(1.0), loop(2.0, 504.0)}, late, early);
        assert(closeTo(application::largestCueMoveMs(heldOnly), 4.0));
        assert(application::cuesFollowOnTheirOwn(heldOnly, 5.0));
        // A held loop whose end is on no beat keeps its length in ms.
        const CueGridPlan offBeatEnd = application::planCueGridMoves({loop(2.0, 254.0)}, late, early);
        assert(offBeatEnd.moves.size() == 1 && !offBeatEnd.moves[0].endBeat);
        assert(closeTo(offBeatEnd.moves[0].newMs, 0.0) && closeTo(offBeatEnd.moves[0].newEndMs, 252.0));
        // The cue under a millisecond once held is kept as the move it
        // would have made, for a comparison of two plans.
        assert(plan.stayed.size() == 1 && plan.stayed[0].cueIndex == 2 && plan.stayed[0].beat == 0
               && closeTo(plan.stayed[0].newMs, 0.0));
        const std::vector<domain::CuePoint> moved = application::cuesMovedOntoNewGrid(
            {memory(1.0), loop(2.0, 504.0), hot(2, 0.5), hot(3, 6.0)}, plan);
        for (const auto &cue : moved) {
            assert(cue.positionMs >= 0.0 && (!cue.isLoop || cue.loopEndMs >= 0.0));
        }
        assert(closeTo(moved[2].positionMs, 0.5) && "a cue that stayed is not moved");
        std::cout << "case 9 (a start that would come out before 0 lands on 0; a loop held there ends on its beat, "
                     "or keeps its length when its end is on none) OK\n";
    }

    // 10. One track in two libraries near its start, the grid moving by
    //     -2.2 ms: rekordbox keeps whole ms, Engine samples, so the hold
    //     at 0 meets each copy differently. Neither changes which beat a
    //     cue or a loop's end belongs to.
    {
        const std::vector<double> oldBeats = grid(2.2, 500.0, 40);
        const std::vector<double> newBeats = grid(0.0, 500.0, 40);
        // An intro loop over four beats at 2 ms in rekordbox, 2.4 ms in
        // Engine: rekordbox's start is held at 0, Engine's is not. Both
        // end on beat 4 of the new grid, the offset from it kept.
        const CueGridPlan rekordbox = application::planCueGridMoves({loop(2.0, 2002.0)}, oldBeats, newBeats);
        const CueGridPlan engine = application::planCueGridMoves({loop(2.4, 2002.4)}, oldBeats, newBeats);
        assert(rekordbox.moves.size() == 1 && engine.moves.size() == 1);
        assert(closeTo(rekordbox.moves[0].newMs, 0.0) && closeTo(engine.moves[0].newMs, 0.2));
        assert(rekordbox.moves[0].endBeat == 4u && engine.moves[0].endBeat == 4u);
        assert(closeTo(rekordbox.moves[0].newEndMs, 1999.8) && closeTo(engine.moves[0].newEndMs, 2000.2));
        // A cue at 1.1 ms and its copy at 0.8 ms: both land on 0, one a
        // move of 1.1 ms, the other under the minimum. The second stays,
        // on the same beat going to the same place.
        const CueGridPlan moves = application::planCueGridMoves({hot(2, 1.1)}, oldBeats, newBeats);
        const CueGridPlan stays = application::planCueGridMoves({hot(2, 0.8)}, oldBeats, newBeats);
        assert(moves.moves.size() == 1 && moves.stayed.empty() && closeTo(moves.moves[0].newMs, 0.0));
        assert(stays.moves.empty() && stays.alreadyThere == 1 && stays.stayed.size() == 1);
        assert(stays.stayed[0].beat == moves.moves[0].beat && closeTo(stays.stayed[0].newMs, moves.moves[0].newMs));
        std::cout << "case 10 (near the start, the hold at 0 changes amounts only: a loop's end keeps its beat, "
                     "a cue under a millisecond is kept as the move it would make) OK\n";
    }

    // 11. (#247) rekordbox's grid and Seabass's start on different beats:
    //     the first of one is the second of the other, or several on.
    //     Counted from each grid's first, the same beat has two numbers.
    {
        // 500 ms a beat from 1100 ms; the new grid 4 ms later and one beat
        // earlier: its beat 3 is the old grid's beat 2.
        const std::vector<double> old = grid(1100.0, 500.0, 40);
        const std::vector<domain::CuePoint> cues{hot(1, 2100.0), loop(2100.0, 4100.0), memory(2350.0),
                                                 hot(2, 12103.0)};
        CueGridPlan plan = application::planCueGridMoves(cues, old, grid(604.0, 500.0, 41));
        assert(plan.verdict == CueGridPlan::Verdict::Moves);
        assert(plan.moves.size() == 3 && plan.offBeat == 1);
        assert(plan.moves[0].beat == 2 && plan.moves[0].newBeat == 3 && closeTo(plan.moves[0].newMs, 2104.0));
        assert(plan.moves[1].isLoop && plan.moves[1].endBeat == 6u && closeTo(plan.moves[1].newMs, 2104.0)
               && closeTo(plan.moves[1].newEndMs, 4104.0));
        assert(plan.moves[2].beat == 22 && plan.moves[2].newBeat == 23 && closeTo(plan.moves[2].newMs, 12107.0));
        assert(closeTo(application::largestCueMoveMs(plan), 4.0));
        // One beat later and 3 ms earlier: its beat 1 is the old grid's 2.
        plan = application::planCueGridMoves(cues, old, grid(1597.0, 500.0, 39));
        assert(plan.verdict == CueGridPlan::Verdict::Moves && plan.moves.size() == 3);
        assert(plan.moves[0].beat == 2 && plan.moves[0].newBeat == 1 && closeTo(plan.moves[0].newMs, 2097.0));
        assert(closeTo(plan.moves[1].newEndMs, 4097.0) && closeTo(plan.moves[2].newMs, 12100.0));
        // Five beats earlier and 2 ms later.
        plan = application::planCueGridMoves(cues, old, grid(1102.0 - 2500.0, 500.0, 45));
        assert(plan.verdict == CueGridPlan::Verdict::Moves && plan.moves.size() == 3);
        assert(plan.moves[0].newBeat == 7 && closeTo(plan.moves[0].newMs, 2102.0));
        assert(plan.moves[1].endBeat == 6u && closeTo(plan.moves[1].newEndMs, 4102.0));
        // Three beats later and 2 ms earlier, the cues from beat 4 on.
        const std::vector<domain::CuePoint> fromFour{hot(1, 3100.0), loop(3100.0, 5100.0), memory(2350.0),
                                                     hot(2, 12103.0)};
        plan = application::planCueGridMoves(fromFour, old, grid(1098.0 + 1500.0, 500.0, 37));
        assert(plan.verdict == CueGridPlan::Verdict::Moves && plan.moves.size() == 3 && plan.offBeat == 1);
        assert(plan.moves[0].beat == 4 && plan.moves[0].newBeat == 1 && closeTo(plan.moves[0].newMs, 3098.0));
        assert(plan.moves[1].endBeat == 8u && closeTo(plan.moves[1].newEndMs, 5098.0));
        assert(plan.moves[2].newBeat == 19 && closeTo(plan.moves[2].newMs, 12101.0));
        // Moved: the cues on a beat; the one off the beats where it was.
        const std::vector<domain::CuePoint> moved = application::cuesMovedOntoNewGrid(fromFour, plan);
        assert(closeTo(moved[0].positionMs, 3098.0) && closeTo(moved[1].positionMs, 3098.0)
               && closeTo(moved[1].loopEndMs, 5098.0) && closeTo(moved[2].positionMs, 2350.0)
               && closeTo(moved[3].positionMs, 12101.0));
        std::cout << "case 11 (a grid starting a beat earlier, a beat later, or several beats off: the same beats "
                     "under other numbers, cues and loops along) OK\n";
    }

    // 12. Lined up by their first beats or not, the beats must still be
    //     the same beats at every cue.
    {
        const std::vector<double> old = grid(1100.0, 500.0, 40);
        const std::vector<domain::CuePoint> cues{hot(1, 2100.0), hot(2, 12100.0)};
        const auto tooMuch = [&](const std::vector<double> &newGrid) {
            const CueGridPlan plan = application::planCueGridMoves(cues, old, newGrid);
            return plan.verdict == CueGridPlan::Verdict::GridChangedTooMuch && plan.moves.empty();
        };
        assert(tooMuch(grid(1350.0, 500.0, 40)) && "half a beat out");
        assert(tooMuch(grid(854.0, 500.0, 41)) && "a beat earlier and half a beat out");
        assert(tooMuch(grid(1100.0, 250.0, 80)) && "double tempo");
        assert(tooMuch(grid(600.0, 250.0, 82)) && "double tempo, started two of its beats earlier");
        assert(tooMuch(grid(1100.0, 1000.0, 20)) && "half tempo");
        assert(tooMuch(grid(1100.0, 430.0, 40)) && "another tempo");
        // 3% faster: beat 2 is 30 ms off, beat 22 is 330 ms off, past the
        // quarter. That the new grid has a beat nearer in time to the old
        // beat 22 makes it no more beat 22.
        assert(tooMuch(grid(1100.0, 485.0, 40)) && "a drift past the quarter later in the track");
        assert(tooMuch(grid(604.0, 485.0, 41)) && "the drift, from a beat earlier");
        // Started three beats later, beat 2 is gone: nothing moves. The
        // cue on a beat that is still there would, 2 ms earlier.
        assert(tooMuch(grid(2598.0, 500.0, 37)) && "a beat the new grid no longer has");
        const CueGridPlan later = application::planCueGridMoves({hot(2, 12100.0)}, old, grid(2598.0, 500.0, 37));
        assert(later.verdict == CueGridPlan::Verdict::Moves && later.moves.size() == 1);
        assert(later.moves[0].beat == 22 && later.moves[0].newBeat == 19 && closeTo(later.moves[0].newMs, 12098.0));
        std::cout << "case 12 (half a beat out, double, half or another tempo, a drift, a beat no longer there: "
                     "nothing moves) OK\n";
    }

    // 13. On no beat of the old grid, before its first or after its last:
    //     stays, however the new grid starts.
    {
        const std::vector<double> old = grid(1100.0, 500.0, 40);  // its last at 20600
        const std::vector<domain::CuePoint> cues{memory(600.0), memory(1079.0), memory(21100.0), memory(20621.0),
                                                 hot(1, 2100.0)};
        for (const auto &newGrid : {grid(604.0, 500.0, 41), grid(1597.0, 500.0, 39), grid(104.0, 500.0, 50)}) {
            const CueGridPlan plan = application::planCueGridMoves(cues, old, newGrid);
            assert(plan.verdict == CueGridPlan::Verdict::Moves && plan.moves.size() == 1 && plan.offBeat == 4);
            assert(plan.moves[0].cueIndex == 4);
            const std::vector<domain::CuePoint> moved = application::cuesMovedOntoNewGrid(cues, plan);
            assert(closeTo(moved[0].positionMs, 600.0) && closeTo(moved[1].positionMs, 1079.0)
                   && closeTo(moved[2].positionMs, 21100.0) && closeTo(moved[3].positionMs, 20621.0));
        }
        std::cout << "case 13 (before the old grid's first beat or after its last: on no beat, stays) OK\n";
    }

    // 14. rekordbox's grids often have a first beat that is not on the
    //     tempo: 180 or 300 ms late here, the rest 4 ms before the new grid.
    {
        for (const double late : {180.0, 300.0}) {
            std::vector<double> old = grid(1100.0, 500.0, 40);
            old[0] += late;
            const std::vector<double> newGrid = grid(1104.0, 500.0, 40);
            const CueGridPlan plan = application::planCueGridMoves({hot(1, 2100.0), loop(5100.0, 7100.0)}, old, newGrid);
            assert(plan.verdict == CueGridPlan::Verdict::Moves && plan.moves.size() == 2);
            assert(plan.moves[0].beat == 2 && plan.moves[0].newBeat == 2 && closeTo(plan.moves[0].newMs, 2104.0));
            assert(closeTo(plan.moves[1].newEndMs, 7104.0));
            // The late beat itself is on no beat of the new grid within a
            // quarter: a cue on it leaves the track alone.
            const CueGridPlan onIt = application::planCueGridMoves({hot(1, 2100.0), hot(2, old[0])}, old, newGrid);
            assert(onIt.verdict == CueGridPlan::Verdict::GridChangedTooMuch && onIt.moves.empty());
        }
        std::cout << "case 14 (an old first beat 180 or 300 ms late: the other beats line the grids up; a cue on it "
                     "stays, and so does the track) OK\n";
    }

    // 15. A grid at half the tempo (60 BPM against 120) lines its first
    //     beat up with one of the other's, and every other beat with
    //     another number: no agreement. A lone cue on that first beat used
    //     to move by the first beats' distance; it stays. Double tempo too.
    {
        const CueGridPlan half = application::planCueGridMoves({hot(1, 350.0)}, grid(350.0, 1000.0, 20), grid(100.0, 500.0, 40));
        assert(half.verdict == CueGridPlan::Verdict::GridChangedTooMuch && half.moves.empty());
        const CueGridPlan twice = application::planCueGridMoves({hot(1, 350.0)}, grid(350.0, 500.0, 40), grid(100.0, 1000.0, 20));
        assert(twice.verdict == CueGridPlan::Verdict::GridChangedTooMuch && twice.moves.empty());
        // The same first beats, the same tempo: the cue moves by the 250 ms.
        const CueGridPlan same = application::planCueGridMoves({hot(1, 350.0)}, grid(350.0, 1000.0, 20), grid(100.0, 1000.0, 20));
        assert(same.verdict == CueGridPlan::Verdict::Moves && closeTo(same.moves[0].newMs, 100.0));
        std::cout << "case 15 (a lone first-beat cue at half or double the tempo stays) OK\n";
    }

    // 16. The old grid lacks beat 20: before the gap the beats agree on
    //     the numbering (20 of 39), after it every beat is one number off.
    {
        std::vector<double> old = grid(1100.0, 500.0, 40);
        old.erase(old.begin() + 20);
        const std::vector<double> newGrid = grid(1104.0, 500.0, 40);
        const CueGridPlan before = application::planCueGridMoves({hot(1, 2100.0), loop(5100.0, 7100.0)}, old, newGrid);
        assert(before.verdict == CueGridPlan::Verdict::Moves && before.moves.size() == 2);
        assert(closeTo(before.moves[0].newMs, 2104.0) && closeTo(before.moves[1].newEndMs, 7104.0));
        // Old beat 25 is at 14100, a whole beat from new beat 25 at 13604.
        const CueGridPlan past = application::planCueGridMoves({hot(1, 2100.0), hot(2, 14100.0)}, old, newGrid);
        assert(past.verdict == CueGridPlan::Verdict::GridChangedTooMuch && past.moves.empty());
        std::cout << "case 16 (a beat missing in the middle: cues before it move, one past it leaves the track alone) OK\n";
    }

    // 17. Six beats: all six have to agree; one astray and the track is
    //     changed too much. And the lined-up number can fall below 0.
    {
        const std::vector<double> six = grid(1100.0, 500.0, 6);
        const CueGridPlan agree = application::planCueGridMoves({hot(1, 2100.0)}, six, grid(1104.0, 500.0, 6));
        assert(agree.verdict == CueGridPlan::Verdict::Moves && closeTo(agree.moves[0].newMs, 2104.0));
        std::vector<double> astray = grid(1104.0, 500.0, 6);
        astray[5] += 200.0;
        const CueGridPlan one = application::planCueGridMoves({hot(1, 2100.0)}, six, astray);
        assert(one.verdict == CueGridPlan::Verdict::GridChangedTooMuch);
        // A new grid starting one beat later: old beat 0 would be new beat
        // -1, which is no beat.
        const CueGridPlan below = application::planCueGridMoves({hot(1, 1100.0)}, grid(1100.0, 500.0, 40), grid(1597.0, 500.0, 39));
        assert(below.verdict == CueGridPlan::Verdict::GridChangedTooMuch && below.moves.empty());
        const CueGridPlan next = application::planCueGridMoves({hot(1, 1600.0)}, grid(1100.0, 500.0, 40), grid(1597.0, 500.0, 39));
        assert(next.verdict == CueGridPlan::Verdict::Moves && next.moves[0].newBeat == 0 && closeTo(next.moves[0].newMs, 1597.0));
        std::cout << "case 17 (fewer than eight beats agree on every one; a number below 0 is no beat) OK\n";
    }

    // 18. What a grid means for the cues (#236), on a beat or between two:
    //     the same only where no beat beside any of them, a loop's end
    //     included, moves by a millisecond.
    {
        using application::GridAtCues;
        using application::gridAtCues;
        const std::vector<double> old = grid(1100.0, 500.0, 40);
        std::vector<double> tail = old;
        for (std::size_t i = 20; i < tail.size(); ++i) {
            tail[i] += 6.0;  // beats 20 on, from 11100
        }
        assert(gridAtCues({hot(1, 2100.0), hot(2, 2300.0)}, old, tail) == GridAtCues::Same);
        assert(gridAtCues({hot(1, 11100.0)}, old, tail) == GridAtCues::Moves);
        assert(gridAtCues({hot(1, 10800.0)}, old, tail) == GridAtCues::Moves);  // between beats 19 and 20
        assert(gridAtCues({loop(5100.0, 7100.0)}, old, tail) == GridAtCues::Same);
        assert(gridAtCues({loop(5100.0, 13100.0)}, old, tail) == GridAtCues::Moves);
        assert(gridAtCues({hot(1, 2300.0)}, old, grid(1100.9, 500.0, 40)) == GridAtCues::Same);
        assert(gridAtCues({hot(1, 2300.0)}, old, grid(1101.1, 500.0, 40)) == GridAtCues::Moves);
        // Before the first beat and after the last, the one there is.
        assert(gridAtCues({hot(1, 200.0)}, old, tail) == GridAtCues::Same);
        assert(gridAtCues({hot(1, 30000.0)}, old, tail) == GridAtCues::Moves);
        // Another tempo a little out: the same at the start, not later.
        std::vector<double> drifting;
        for (std::size_t i = 0; i < old.size(); ++i) {
            drifting.push_back(old[i] + 0.2 * static_cast<double>(i));
        }
        assert(gridAtCues({hot(1, 2100.0)}, old, drifting) == GridAtCues::Same);
        assert(gridAtCues({hot(1, 2100.0), hot(2, 16100.0)}, old, drifting) == GridAtCues::Moves);
        // Too different, with a cue 8 ms off the beat, on none, or without.
        const std::vector<double> apart = grid(1300.0, 500.0, 40);
        assert(gridAtCues({hot(1, 2108.0)}, old, apart) == GridAtCues::TooDifferent);
        assert(gridAtCues({hot(1, 2300.0)}, old, apart) == GridAtCues::TooDifferent);
        assert(gridAtCues({}, old, apart) == GridAtCues::TooDifferent);
        // The grids line up, but not at this cue's beat.
        std::vector<double> astray = old;
        astray[4] += 200.0;
        assert(gridAtCues({hot(1, 3320.0)}, astray, old) == GridAtCues::TooDifferent);  // beside beat 4, at 3300
        assert(gridAtCues({hot(1, 9100.0)}, astray, old) == GridAtCues::Same);
        assert(gridAtCues({hot(1, 2100.0)}, {}, old) == GridAtCues::NoOldGrid);
        std::cout << "case 18 (a grid the same, moved or too different at each cue, on a beat or not) OK\n";
    }

    // 19. rekordbox's own cues against what a plan leaves on Engine (#236).
    //     The beats go from 1100 + n * 500 to 4 ms later.
    {
        using seabass::application::counterpartsLeft;
        using seabass::domain::CuePoint;
        const std::vector<double> old = grid(1100.0, 500.0, 40);
        const std::vector<double> later = grid(1104.0, 500.0, 40);
        const auto memory = [&](double at) {
            CuePoint cue = hot(0, at);
            cue.kind = CuePoint::Kind::Memory;
            return cue;
        };
        const auto left = [&](const std::vector<CuePoint> &engine, const std::vector<CuePoint> &rekordbox) {
            const auto result =
                counterpartsLeft(engine, application::planCueGridMoves(engine, old, later), 0.0, rekordbox, 250.0);
            return std::pair<int, int>{result.level, result.apart};
        };
        using P = std::pair<int, int>;
        assert((left({hot(1, 2100.0)}, {}) == P{0, 0}));                 // no counterpart
        assert((left({hot(1, 2100.0)}, {hot(1, 2104.0)}) == P{0, 0}));   // where it goes
        assert((left({hot(1, 2100.0)}, {hot(1, 2105.0)}) == P{0, 0}));   // a millisecond from there
        assert((left({hot(1, 2100.0)}, {hot(1, 2106.0)}) == P{0, 1}));
        assert((left({hot(1, 2104.0)}, {hot(1, 2104.0)}) == P{1, 0}));   // level, 4 ms from the old beat
        assert((left({hot(1, 2100.0)}, {hot(1, 2140.0)}) == P{0, 1}));   // in neither place
        assert((left({hot(1, 2100.0)}, {hot(1, 9100.0)}) == P{0, 1}));   // the pad's own, however far
        assert((left({hot(1, 2100.0)}, {hot(2, 9100.0)}) == P{0, 0}));   // another pad's, far away
        // On a pad in Engine, a memory cue in rekordbox; and the other way.
        assert((left({hot(1, 2100.0)}, {memory(2104.0)}) == P{0, 0}));
        assert((left({hot(1, 2100.0)}, {memory(2100.0)}) == P{1, 0}));
        assert((left({memory(2100.0)}, {memory(2140.0)}) == P{0, 1}));
        assert((left({memory(2100.0)}, {memory(9100.0)}) == P{0, 0}));
        // A cue that stays, on no beat: level is fine, apart is not.
        assert((left({hot(1, 2100.0), hot(2, 3300.0)}, {hot(2, 3300.0)}) == P{0, 0}));
        assert((left({hot(1, 2100.0), hot(2, 3300.0)}, {hot(2, 3340.0)}) == P{0, 1}));
        // Loops, with their ends.
        assert((left({loop(5100.0, 7100.0)}, {loop(5104.0, 7104.0)}) == P{0, 0}));
        assert((left({loop(5100.0, 7100.0)}, {loop(5104.0, 7150.0)}) == P{0, 1}));
        assert((left({loop(5100.0, 7100.0)}, {loop(5100.0, 7100.0)}) == P{1, 0}));
        // A main cue in the first second is junk to the planners: one that
        // stays asks nothing. On a loop, or past it, it does.
        assert((left({hot(1, 2100.0), memory(300.0)}, {memory(340.0)}) == P{0, 0}));
        assert((left({hot(1, 2100.0), loop(300.0, 800.0)}, {loop(340.0, 840.0)}) == P{0, 1}));
        assert((left({hot(1, 2100.0), memory(1300.0)}, {memory(1340.0)}) == P{0, 1}));

        // Held at Engine's 0:00, here at 50 ms on rekordbox's timeline: what
        // counts is where a cue is written, not where the beat went.
        const std::vector<double> early = grid(60.0, 500.0, 40);
        const std::vector<double> earlier = grid(20.0, 500.0, 40);
        const std::vector<CuePoint> starts{hot(1, 60.0), memory(60.0), loop(60.0, 560.0)};
        const auto held = application::cuesWrittenWithGrid(starts, application::planCueGridMoves(starts, early, earlier), 50.0);
        assert(held.at(0).positionMs == 50.0);                                     // a pad: at 0:00
        assert(held.at(1).positionMs == 60.0);                                     // the main cue stays
        assert(held.at(2).positionMs == 50.0 && held.at(2).loopEndMs == 520.0);    // a loop: its start at 0:00
        const auto loopLeft = [&](double at) {
            const std::vector<CuePoint> one{starts[2]};
            return counterpartsLeft(one, application::planCueGridMoves(one, early, earlier), 50.0, {loop(at, 520.0)}, 250.0);
        };
        assert(loopLeft(20.0).apart == 1);
        assert(loopLeft(50.0).none());
        std::cout << "case 19 (rekordbox's own cues: a plan that lands on them, or takes the two apart) OK\n";
    }

    // 20. Whether a grid may go in under cues that stay, and which of the
    //     cues a save leaves on Engine are not rekordbox's (#414).
    {
        using application::GridOverCues;
        using application::cueSyncLetsGridIn;
        using application::gridOverCues;
        using domain::CuePoint;
        const std::vector<double> old = grid(1100.0, 500.0, 40);
        const std::vector<double> later = grid(1200.0, 500.0, 40);
        std::vector<double> tail = old;
        for (std::size_t i = 20; i < tail.size(); ++i) {
            tail[i] += 200.0;  // beats 20 on, from 11100
        }
        tail.resize(24);  // most beats as they were
        assert(gridOverCues({hot(1, 2100.0), loop(5100.0, 7100.0)}, old, tail) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 11100.0)}, old, tail) == GridOverCues::OffTheBeat);
        assert(gridOverCues({loop(5100.0, 11100.0)}, old, tail) == GridOverCues::OffTheBeat);  // its end alone
        assert(gridOverCues({}, old, later) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 2100.0)}, old, later) == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 2100.0)}, old, {}) == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 2100.0)}, {}, old) == GridOverCues::CannotTell);
        assert(gridOverCues({}, {}, old) == GridOverCues::GoesIn);

        // Only a cue on a beat of Engine's grid loses something: one that is
        // off it already, on either side of the move, is no reason.
        assert(gridOverCues({hot(1, 2250.0)}, old, later) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 2150.0)}, old, later) == GridOverCues::GoesIn);
        assert(gridOverCues({loop(2250.0, 2850.0)}, old, later) == GridOverCues::GoesIn);
        assert(gridOverCues({loop(2250.0, 4100.0)}, old, later) == GridOverCues::OffTheBeat);  // its end is on one

        // On today's beat up to 20 ms beside it, on either side.
        assert(gridOverCues({hot(1, 2108.0)}, old, later) == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 2092.0)}, old, later) == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 2120.0)}, old, later) == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 2121.0)}, old, later) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 2080.0)}, old, later) == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 2079.0)}, old, later) == GridOverCues::GoesIn);

        // It objects when the new grid leaves it more than 5 ms further from
        // a beat than it is today: equally far off, or better, does not.
        assert(gridOverCues({hot(1, 2100.0)}, old, grid(1105.0, 500.0, 40)) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 2100.0)}, old, grid(1106.0, 500.0, 40)) == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 2108.0)}, old, grid(1116.0, 500.0, 40)) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 2108.0)}, old, grid(1108.0, 500.0, 40)) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 2108.0)}, old, grid(1121.0, 500.0, 40)) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 2108.0)}, old, grid(1122.0, 500.0, 40)) == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 2104.0)}, old, grid(1097.0, 500.0, 40)) == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 2104.0)}, old, grid(1094.0, 500.0, 40)) == GridOverCues::OffTheBeat);

        // The first second counts; at or before 0 is no place anyone chose.
        assert(gridOverCues({hot(1, 600.0)}, grid(100.0, 500.0, 40), grid(200.0, 500.0, 40))
               == GridOverCues::OffTheBeat);
        assert(gridOverCues({hot(1, 0.0), memory(-500.0)}, grid(0.0, 500.0, 40), grid(100.0, 500.0, 40))
               == GridOverCues::GoesIn);
        assert(gridOverCues({hot(1, 0.0)}, {}, later) == GridOverCues::GoesIn);

        // Whether syncing rekordbox's cue points first would let the grid in:
        // only where each cue in the way is a pad it replaces with one on a
        // beat that stays.
        assert(cueSyncLetsGridIn({hot(1, 2100.0)}, {hot(1, 2200.0)}, old, later));
        assert(!cueSyncLetsGridIn({hot(1, 2100.0)}, {hot(1, 2100.0)}, old, later));  // the same cue there
        assert(!cueSyncLetsGridIn({hot(1, 2100.0)}, {hot(2, 2200.0)}, old, later));
        assert(!cueSyncLetsGridIn({hot(1, 2100.0)}, {memory(2200.0)}, old, later));
        assert(!cueSyncLetsGridIn({memory(2100.0)}, {memory(2200.0)}, old, later));
        assert(!cueSyncLetsGridIn({hot(4, 2100.0)}, {loop(2200.0, 4200.0)}, old, later));
        assert(!cueSyncLetsGridIn({hot(1, 2100.0), hot(2, 3100.0)}, {hot(1, 2200.0)}, old, later));

        // A row of its own: what it holds decides, and why it could not be
        // compared is logged.
        struct Row : application::EngineRowGridAndCues
        {
            application::EngineGridAndCues row;
            application::EngineGridAndCues gridAndCuesOf(const std::string &) override
            {
                return row;
            }
        };
        std::vector<domain::Beat> beats;
        for (const double at : later) {
            beats.push_back({at, 1});
        }
        std::ostringstream log;
        std::streambuf *const cerrWas = std::cerr.rdbuf(log.rdbuf());
        Row row;
        row.row.cues = std::vector<CuePoint>{hot(1, 2100.0)};
        bool helps = false;
        const auto over = [&] {
            return application::gridOverRowsCues(row, "7", {hot(1, 2200.0)}, beats, std::nullopt, &helps);
        };
        assert(over() == GridOverCues::GoesIn);  // no grid: nothing was set against one
        row.row.hasGrid = true;
        row.row.beatsMs = old;
        assert(over() == GridOverCues::OffTheBeat && helps);
        assert(log.str().empty());
        row.row.beatsMs.clear();
        assert(over() == GridOverCues::CannotTell);
        row.row.cues.reset();
        assert(over() == GridOverCues::CannotTell);
        std::cerr.rdbuf(cerrWas);
        assert(log.str().find("id=7: rekordbox's beat grid could not be compared at its cue points: Engine's beat grid "
                              "cannot be read")
               != std::string::npos);
        assert(log.str().find("its cue points cannot be read") != std::string::npos);

        // The player's own main cue, and only that.
        const std::vector<CuePoint> mixed{memory(1224.0), hot(1, 1224.0), memory(2100.0)};
        assert(application::withoutMainCueAt(mixed, 1224.4).size() == 2);
        assert(application::withoutMainCueAt(mixed, 1224.4).front().kind == CuePoint::Kind::Hot);
        assert(application::withoutMainCueAt(mixed, std::nullopt).size() == 3);
        std::cout << "case 20 (a grid under cues that stay, and those that are not rekordbox's) OK\n";
    }

    std::cout << "carry_cues_to_new_grid_test: all cases passed\n";
    return 0;
}
