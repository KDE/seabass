// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #454: whether the other stick's Engine grid may go in under cue points
// rekordbox set on its own grid, the two grids on one timeline.
// 1. No Engine grid: it goes in. A grid that gives fewer than two beats,
//    or no recorded rate: cannot tell.
// 2. Fewer than two beats of rekordbox's with a cue: cannot tell.
// 3. Engine's grid 30 ms off rekordbox's under a cue on a beat: off the
//    beat; 4 ms: goes in; a cue 21 ms off rekordbox's beat: goes in.
// 4. The shift (#50): an MP3 whose Engine grid sits a lead-in earlier than
//    rekordbox's, both signs. With the file's shift the grids agree and
//    Engine's goes in; without it, off the beat. The row's mark of Engine's
//    rekordbox import plays no part: the shift is the file's.
// 5. The count: each cue point for itself.

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "application/use_cases/grid_under_taken_cues.hpp"

using namespace seabass;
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

std::vector<double> beatsFrom(double firstMs, double periodMs, int count)
{
    std::vector<double> beats;
    for (int i = 0; i < count; ++i) {
        beats.push_back(firstMs + periodMs * i);
    }
    return beats;
}

std::vector<domain::Beat> asBeats(const std::vector<double> &ms)
{
    std::vector<domain::Beat> beats;
    for (const double at : ms) {
        domain::Beat beat;
        beat.timeMs = at;
        beats.push_back(beat);
    }
    return beats;
}

domain::CuePoint hot(int number, double ms)
{
    domain::CuePoint cue;
    cue.kind = domain::CuePoint::Kind::Hot;
    cue.hotCueNumber = number;
    cue.positionMs = ms;
    return cue;
}

application::EngineGridToCheck engineGrid(const std::vector<double> &ms, bool rateRecorded = true)
{
    application::EngineGridToCheck grid;
    grid.present = true;
    grid.beats = asBeats(ms);
    grid.rateRecorded = rateRecorded;
    return grid;
}

const char *nameOf(GridOverCues answer)
{
    switch (answer) {
    case GridOverCues::GoesIn:
        return "goes in";
    case GridOverCues::OffTheBeat:
        return "off the beat";
    case GridOverCues::CannotTell:
        return "cannot tell";
    }
    return "?";
}

void expectAnswer(GridOverCues got, GridOverCues wanted, const std::string &what)
{
    check(got == wanted, what + ": " + nameOf(wanted) + ", not " + nameOf(got));
}

}  // namespace

int main()
{
    constexpr double Period = 500.0;  // 120 BPM
    const std::vector<double> rekordbox = beatsFrom(120.0, Period, 200);
    const std::vector<domain::CuePoint> cues = {hot(1, rekordbox[16]), hot(2, rekordbox[48]), hot(3, rekordbox[80])};

    // 1.
    expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, {}, 0.0), GridOverCues::GoesIn,
                 "1: no Engine grid");
    application::EngineGridToCheck unreadable;
    unreadable.present = true;
    unreadable.rateRecorded = true;
    expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, unreadable, 0.0), GridOverCues::CannotTell,
                 "1: an Engine grid that does not decode");
    expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, engineGrid({120.0}), 0.0),
                 GridOverCues::CannotTell, "1: an Engine grid of one beat");
    expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, engineGrid(rekordbox, false), 0.0),
                 GridOverCues::CannotTell, "1: an Engine grid without a recorded rate");

    // 2.
    expectAnswer(application::engineGridUnderTakenCues(cues, {120.0}, engineGrid(rekordbox), 0.0),
                 GridOverCues::CannotTell, "2: rekordbox's grid of one beat");

    // 3.
    expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, engineGrid(beatsFrom(90.0, Period, 200)), 0.0),
                 GridOverCues::OffTheBeat, "3: Engine's grid 30 ms earlier");
    expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, engineGrid(beatsFrom(116.0, Period, 200)), 0.0),
                 GridOverCues::GoesIn, "3: Engine's grid 4 ms earlier");
    expectAnswer(application::engineGridUnderTakenCues({hot(1, rekordbox[16] + 21.0)}, rekordbox,
                                                       engineGrid(beatsFrom(90.0, Period, 200)), 0.0),
                 GridOverCues::GoesIn, "3: a cue 21 ms off rekordbox's beat");
    expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, engineGrid(rekordbox), 0.0),
                 GridOverCues::GoesIn, "3: the same grid");

    // 4. A LAME MP3 (rekordbox's timeline 51.18 ms ahead of Engine's), and
    //    the other sign: Engine's grid where the file's shift puts it.
    for (const double leadIn : {51.18, 26.12, -51.18, -26.12}) {
        const std::string at = std::to_string(leadIn) + " ms";
        const auto onEngine = engineGrid(beatsFrom(120.0 - leadIn, Period, 200));
        const std::vector<double> moved = application::engineBeatsOnRekordboxTimeline(onEngine.beats, leadIn);
        check(std::fabs(moved.front() - rekordbox.front()) < 1e-9 && std::fabs(moved.back() - rekordbox.back()) < 1e-9,
              "4: Engine's beats moved by the file's shift land on rekordbox's, " + at);
        expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, onEngine, leadIn), GridOverCues::GoesIn,
                     "4: grids that agree once on one timeline keep Engine's, " + at);
        expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, onEngine, 0.0), GridOverCues::OffTheBeat,
                     "4: without the shift they would not, " + at);
        // The row's mark of Engine's rekordbox import puts its cue points
        // on rekordbox's timeline, not its beats: the shift is the file's
        // either way, and the grids agree with it.
        for (const bool marked : {false, true}) {
            const double shift = application::engineBeatsShiftMs(leadIn, marked);
            const std::string mark = marked ? "with" : "without";
            check(shift == leadIn, "4: " + mark + " the mark, Engine's beats move by the file's shift, " + at);
            expectAnswer(application::engineGridUnderTakenCues(cues, rekordbox, onEngine, shift), GridOverCues::GoesIn,
                         "4: " + mark + " the mark, Engine's grid goes in, " + at);
        }
    }

    // 5.
    const std::vector<double> early = beatsFrom(90.0, Period, 200);
    check(application::cuesTakenOffTheBeat(cues, rekordbox, early) == 3, "5: three cues off the beat");
    check(application::cuesTakenOffTheBeat({hot(1, rekordbox[16]), hot(2, rekordbox[16] + 100.0)}, rekordbox, early)
              == 1,
          "5: one of two, the other on no beat");
    check(application::cuesTakenOffTheBeat(cues, rekordbox, rekordbox) == 0, "5: none on the same grid");

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "grid_under_taken_cues_test passed\n";
    return 0;
}
