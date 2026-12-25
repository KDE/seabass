// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #453, plan test 1: restoredGridOverCues(), the restores' question to the
// shared check (#430's gridOverRowsCues()), with a fake row. A cue point
// counts as on today's beat up to 20 ms beside it, and objects when the
// restored grid would leave it more than 5 ms further from a beat than
// today.
//
// 1. The same grid under cues: GoesIn.
// 2. The grid 40 ms later under a hot cue on today's beat: OffTheBeat.
// 3. At the edges: 19 ms beside today's beat objects, 21 ms does not;
//    4 ms further on the restored grid goes in, 6 ms does not.
// 4. A cue an old copy stranded (on the restored grid's beat, a quarter
//    beat off today's): GoesIn.
// 5. A cue the source has at the same place (restored with the grid):
//    excused, GoesIn.
// 6. Another tempo: OffTheBeat, as the shared rule says it (#430 measures
//    each cue point for itself; it no longer calls another tempo "cannot
//    tell"). Cues that cannot be read: CannotTell. The row cannot be read
//    (throws): CannotTell.
// 7. No grid on the row: GoesIn. Only the untouched main cue: GoesIn.
// 8. The count of cue points off the beat (cuesOffBeat(), shared with
//    #454), and the reason a row and a log give.
// 9. anywayCovers() and addFinding(), the worst of several.

#include <cmath>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "application/ports/beat_grid_writer.hpp"
#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "application/use_cases/restored_grid_over_cues.hpp"
#include "restore_over_cues_453.hpp"

using namespace seabass;
using application::EngineGridAndCues;
using application::GridOverCues;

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

class FakeRow : public application::EngineRowGridAndCues
{
public:
    EngineGridAndCues answer;
    bool throws = false;
    EngineGridAndCues gridAndCuesOf(const std::string &) override
    {
        if (throws) {
            throw std::runtime_error("the row cannot be read");
        }
        return answer;
    }
};

constexpr double BeatMs = 500.0;  // 120 BPM

std::vector<double> beatsFrom(double firstMs, double beatMs = BeatMs)
{
    std::vector<double> beats;
    for (int i = 0; i < 480; ++i) {
        beats.push_back(firstMs + beatMs * i);
    }
    return beats;
}

std::vector<domain::Beat> asBeats(const std::vector<double> &ms)
{
    std::vector<domain::Beat> beats;
    for (std::size_t i = 0; i < ms.size(); ++i) {
        beats.push_back({ms[i], static_cast<int>(i % 4 + 1)});
    }
    return beats;
}

domain::CuePoint hotAt(double ms, int number = 1)
{
    domain::CuePoint cue;
    cue.kind = domain::CuePoint::Kind::Hot;
    cue.hotCueNumber = number;
    cue.positionMs = ms;
    return cue;
}

// Today's grid from 37 ms; a hot cue at `cueMs`; the restored grid from
// `restoredFirstMs`.
GridOverCues ask(double cueMs, double restoredFirstMs, const std::vector<domain::CuePoint> &source = {},
                 double restoredBeatMs = BeatMs)
{
    FakeRow row;
    row.answer.hasGrid = true;
    row.answer.beatsMs = beatsFrom(37.0);
    row.answer.cues = std::vector<domain::CuePoint>{hotAt(cueMs)};
    return testing::restore453::restoredGridOverCues(row, "1", source, asBeats(beatsFrom(restoredFirstMs, restoredBeatMs)));
}

const char *name(GridOverCues g)
{
    switch (g) {
    case GridOverCues::GoesIn:
        return "GoesIn";
    case GridOverCues::OffTheBeat:
        return "OffTheBeat";
    case GridOverCues::CannotTell:
        return "CannotTell";
    }
    return "?";
}

void expect(GridOverCues got, GridOverCues wanted, const std::string &what)
{
    check(got == wanted, what + ": " + name(got) + ", expected " + name(wanted));
}

}  // namespace

int main()
{
    using namespace testing::restore453;
    const double beat = 37.0 + 40 * BeatMs;  // a beat of today's grid, 20 s in

    // 1.
    expect(ask(beat, 37.0), GridOverCues::GoesIn, "1: the same grid");
    // 2.
    expect(ask(beat, 77.0), GridOverCues::OffTheBeat, "2: the grid 40 ms later under a cue on today's beat");
    // 3. The edges. A quarter beat later, every cue near today's beat is
    // far from the restored grid's.
    expect(ask(beat - (OnTodaysBeatMs - 1.0), 37.0 + 125.0), GridOverCues::OffTheBeat, "3: 19 ms beside today's beat");
    expect(ask(beat - (OnTodaysBeatMs + 1.0), 37.0 + 125.0), GridOverCues::GoesIn,
           "3: 21 ms beside today's beat is not on it");
    expect(ask(beat, 37.0 + (FurtherOffMs - 1.0)), GridOverCues::GoesIn, "3: 4 ms further on the restored grid");
    expect(ask(beat, 37.0 + (FurtherOffMs + 1.0)), GridOverCues::OffTheBeat, "3: 6 ms further on the restored grid");
    // 4.
    expect(ask(beat - 125.0, 37.0 - 125.0), GridOverCues::GoesIn,
           "4: a cue an old copy stranded, put on its beat again");
    // 5.
    expect(ask(beat, 77.0, {hotAt(beat)}), GridOverCues::GoesIn, "5: a cue restored with the grid is the grid's own");
    // 6.
    expect(ask(beat, 37.0, {}, 60000.0 / 127.0), GridOverCues::OffTheBeat, "6: another tempo");
    {
        FakeRow row;
        row.answer.hasGrid = true;
        row.answer.beatsMs = beatsFrom(37.0);
        row.answer.cues = std::nullopt;
        expect(testing::restore453::restoredGridOverCues(row, "1", {}, asBeats(beatsFrom(77.0))), GridOverCues::CannotTell,
               "6: cues that cannot be read");
        row.throws = true;
        expect(testing::restore453::restoredGridOverCues(row, "1", {}, asBeats(beatsFrom(77.0))), GridOverCues::CannotTell,
               "6: a row that cannot be read");
    }
    // 7.
    {
        FakeRow row;
        row.answer.hasGrid = false;
        row.answer.cues = std::vector<domain::CuePoint>{hotAt(beat)};
        expect(testing::restore453::restoredGridOverCues(row, "1", {}, asBeats(beatsFrom(77.0))), GridOverCues::GoesIn,
               "7: no grid on the row");
        row.answer.hasGrid = true;
        row.answer.beatsMs = beatsFrom(37.0);
        domain::CuePoint main;
        main.kind = domain::CuePoint::Kind::Memory;
        main.positionMs = beat;
        row.answer.cues = std::vector<domain::CuePoint>{main};
        row.answer.untouchedMainCueMs = beat;
        expect(testing::restore453::restoredGridOverCues(row, "1", {}, asBeats(beatsFrom(77.0))), GridOverCues::GoesIn,
               "7: only the untouched main cue");
    }

    // 8.
    {
        const std::vector<double> today = beatsFrom(37.0);
        const std::vector<double> later = beatsFrom(77.0);
        const std::vector<domain::CuePoint> cues = {hotAt(beat, 1), hotAt(beat + BeatMs, 2), hotAt(beat + 250.0, 3)};
        check(application::cuesOffBeat(cues, today, later) == 2, "8: two of three on today's beat, both off it");
        check(application::cuesOffBeat(cues, today, today) == 0, "8: the same grid moves none");
        check(application::cuesOffBeat(cues, {}, later) == 0, "8: no grid today, nothing to count");
        const auto two = application::restoredGridFinding(cues, {}, today, later);
        check(two.over == GridOverCues::OffTheBeat && two.cuesOffBeat == 2, "8: the finding counts them");
        check(application::restoredGridFinding(cues, {cues[0], cues[1]}, today, later).over == GridOverCues::GoesIn,
              "8: the grid's own cue points are not measured");
        check(application::restoredGridFinding(cues, {}, {}, later).over == GridOverCues::GoesIn,
              "8: no grid today: goes in");
        check(application::gridOverCuesReason(two, "the backup's beat grid")
                  == "the backup's beat grid would move the beat under 2 cue points set on today's grid",
              "8: the reason, counted");
        check(application::gridOverCuesReason({GridOverCues::OffTheBeat, 1}, "the player's grid")
                  == "the player's grid would move the beat under 1 cue point set on today's grid",
              "8: one cue point");
        check(application::gridOverCuesReason({GridOverCues::CannotTell, 0}, "x") == std::string("it ") + NotCompared,
              "8: cannot tell");
        check(application::gridOverCuesReason({GridOverCues::GoesIn, 0}, "x").empty(), "8: nothing to say");
        FakeRow row;
        row.answer.hasGrid = true;
        row.answer.beatsMs = today;
        row.answer.cues = cues;
        const auto ofRow = application::restoredGridFinding(row, "1", {}, asBeats(later));
        check(ofRow.over == GridOverCues::OffTheBeat && ofRow.cuesOffBeat == 2, "8: a row's finding counts them");
        const auto after = application::restoredGridFinding(row, "1", {}, asBeats(later),
                                                            std::vector<domain::CuePoint>{hotAt(beat + 40.0)});
        check(after.over == GridOverCues::GoesIn, "8: measured where the cue points will be, not where they are");
    }

    // 9. "Restore the grid anyway" covers what it was said for, and the
    // worst of several findings keeps "no grid" only where every one off
    // the beat has none (round 3 of #453).
    {
        constexpr int Any = std::numeric_limits<int>::max();
        check(application::anywayCovers({GridOverCues::OffTheBeat, 2}, 2), "9: as many as told of");
        check(!application::anywayCovers({GridOverCues::OffTheBeat, 3}, 2), "9: more than told of");
        check(application::anywayCovers({GridOverCues::CannotTell, 0}, Any), "9: cannot be told, as told");
        check(!application::anywayCovers({GridOverCues::CannotTell, 0}, 2),
              "9: cannot be told after a count is another question");
        check(application::gridOverCuesReason({GridOverCues::CannotTell, 0}, "x", 2) == std::string("it ") + NotCompared,
              "9: and says so without a count");
        application::RestoredGridFinding worst;
        application::RestoredGridFinding noGrid{GridOverCues::OffTheBeat, 2, true};
        application::addFinding(worst, noGrid);
        check(worst.over == GridOverCues::OffTheBeat && worst.cuesOffBeat == 2 && worst.restoredHasNoGrid,
              "9: one set without a grid: said so");
        application::RestoredGridFinding withGrid{GridOverCues::OffTheBeat, 1, false};
        application::addFinding(worst, withGrid);
        check(worst.cuesOffBeat == 2 && !worst.restoredHasNoGrid, "9: one with a grid beside it: not said");
        application::RestoredGridFinding both;
        application::addFinding(both, {GridOverCues::GoesIn, 0, false});
        application::addFinding(both, noGrid);
        application::addFinding(both, {GridOverCues::OffTheBeat, 1, true});
        check(both.restoredHasNoGrid && both.cuesOffBeat == 2, "9: every one off the beat without a grid: said");
        application::addFinding(both, {GridOverCues::CannotTell, 0});
        check(both.over == GridOverCues::CannotTell && both.cuesOffBeat == 0 && !both.restoredHasNoGrid,
              "9: cannot be told above all");
    }

    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "restored_grid_over_cues_test: all cases passed\n";
    return 0;
}
