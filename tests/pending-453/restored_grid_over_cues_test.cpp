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
// 6. Another tempo: CannotTell. Cues that cannot be read: CannotTell. The
//    row cannot be read (throws): CannotTell.
// 7. No grid on the row: GoesIn. Only the untouched main cue: GoesIn.
//
// Pending (tests/pending-453/README.md): needs #430's EngineRowGridAndCues
// and gridOverRowsCues(), and #453's restoredGridOverCues().

#include <cmath>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "application/ports/beat_grid_writer.hpp"
#include "application/use_cases/carry_cues_to_new_grid.hpp"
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
    expect(ask(beat, 37.0, {}, 60000.0 / 127.0), GridOverCues::CannotTell, "6: another tempo");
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

    if (failures) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "restored_grid_over_cues_test: all cases passed\n";
    return 0;
}
