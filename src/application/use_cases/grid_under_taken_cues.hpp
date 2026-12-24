// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <vector>

#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "domain/track.hpp"

// A track exported to another stick takes its cue points from one library
// and, in Engine DJ, the grid of the other stick's Engine row. Where the
// cue points are rekordbox's (or OneLibrary's), they were set on rekordbox's
// grid, and Engine's may put them off the beat (#454). This asks
// gridOverCues() with rekordbox's grid as the one the cue points were set on
// and Engine's as the one going in.
namespace seabass::application
{

// Engine's grid as the other stick's row stores it.
struct EngineGridToCheck
{
    // The row has a grid at all (beatData there and not empty).
    bool present = false;
    // Its beats, on Engine's timeline, as the row's columns give them;
    // empty where they would not decode.
    std::vector<domain::Beat> beats;
    // The rate the beats are placed at is recorded, not worked out from
    // the tempo.
    bool rateRecorded = false;
};

// Engine's beats on rekordbox's timeline: each plus `leadInShiftMs`, what
// the reader adds to an Engine position of the track's file to get
// rekordbox's (an MP3's lead-in, 0 for anything else; #50). The shift is
// the file's, so it holds for every row of it, whatever the row's own
// mark of Engine's rekordbox import says: that mark tells where the row's
// cue points sit, not its beats.
std::vector<double> engineBeatsOnRekordboxTimeline(const std::vector<domain::Beat> &engineBeats,
                                                   double leadInShiftMs);

// The shift to put Engine's beats of the other stick's row on rekordbox's
// timeline: `fileShiftMs`, the reader's for the track's file (an MP3's
// lead-in, 0 for anything else, 0 with the correction off). The row's mark
// of Engine's rekordbox import (`rowHasRekordboxImportMark`) says its cue
// points are on rekordbox's timeline already; its grid is Engine's own and
// on Engine's timeline either way, so the mark does not change the shift.
// One place for that choice, so that it can be tested.
double engineBeatsShiftMs(double fileShiftMs, bool rowHasRekordboxImportMark);

// Whether Engine's grid may go in under `cues` (on rekordbox's timeline)
// that were set on `cuesGridBeats` (rekordbox's beats). GoesIn where the
// row has no grid; CannotTell where it has one that gives fewer than two
// beats or no recorded rate; else gridOverCues(). Never throws.
GridOverCues engineGridUnderTakenCues(const std::vector<domain::CuePoint> &cues,
                                      const std::vector<double> &cuesGridBeats, const EngineGridToCheck &engine,
                                      double leadInShiftMs);

// How many of `cues` gridOverCues() objects to, each cue point (a loop with
// its end) asked for itself: the number a note can give.
int cuesTakenOffTheBeat(const std::vector<domain::CuePoint> &cues, const std::vector<double> &cuesGridBeats,
                        const std::vector<double> &newBeats);

}  // namespace seabass::application
