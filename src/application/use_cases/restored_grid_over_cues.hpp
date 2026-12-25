// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "application/ports/beat_grid_writer.hpp"
#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "domain/beat_grid.hpp"
#include "domain/track.hpp"

// #453: a restore puts an older beat grid back only where no cue point set
// on today's grid would end up off its beat. The rule is the shared one
// (gridOverCues(), #430): this only asks it for a restore, and counts.
namespace seabass::application
{

// How many of `cues` gridOverCues() objects to, each for itself: set on a
// beat of `cuesGridBeats` and left further off by `newBeats`. 0 where the
// first grid has fewer than two beats (that is CannotTell, not a count).
int cuesOffBeat(const std::vector<domain::CuePoint> &cues, const std::vector<double> &cuesGridBeats,
                const std::vector<double> &newBeats);

// What a restore's grid would do to the cue points of a row.
struct RestoredGridFinding
{
    GridOverCues over = GridOverCues::GoesIn;
    // OffTheBeat: how many cue points would end up off the beat.
    int cuesOffBeat = 0;
};

// gridOverRowsCues() with the restored grid's beats (on rekordbox's
// timeline, as the row's): GoesIn with no grid or no cue point on the row,
// CannotTell where they cannot be read (or the row throws). A cue point of
// the row at the stored place of one of `sourceCues` (the cue points that
// came with the restored grid) is the grid's own, and is not measured.
// `cuesNow`, where given, stands for the row's cue points (the ones the
// row will have once the caller's save is done).
RestoredGridFinding restoredGridFinding(EngineRowGridAndCues &row, const std::string &engineTrackId,
                                        const std::vector<domain::CuePoint> &sourceCues,
                                        const std::vector<domain::Beat> &restoredBeats,
                                        const std::optional<std::vector<domain::CuePoint>> &cuesNow = std::nullopt);

// The finding alone.
GridOverCues restoredGridOverCues(EngineRowGridAndCues &row, const std::string &engineTrackId,
                                  const std::vector<domain::CuePoint> &sourceCues,
                                  const std::vector<domain::Beat> &restoredBeats);

// gridOverCues() and cuesOffBeat() for two grids and cue points all in
// hand (the rekordbox and OneLibrary sets): the cue points set on
// `todaysBeats`, measured against `restoredBeats`, those at the stored
// place of one of `sourceCues` left out. GoesIn where today's grid has
// fewer than two beats: no cue point was set against one (a grid that
// cannot be read is the caller's CannotTell). Never throws.
RestoredGridFinding restoredGridFinding(const std::vector<domain::CuePoint> &cuesNow,
                                        const std::vector<domain::CuePoint> &sourceCues,
                                        const std::vector<double> &todaysBeats,
                                        const std::vector<double> &restoredBeats);

// What a row or a log says of a finding that leaves the grid: "would move
// the beat under N cue point(s) set on today's grid", or "it could not be
// compared with the cue points on the track". `whose` names the grid
// ("the player's grid", "the backup's beat grid"). Empty for GoesIn.
std::string gridOverCuesReason(const RestoredGridFinding &finding, const std::string &whose);

}  // namespace seabass::application
