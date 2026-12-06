// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <vector>

#include "domain/cue_origins.hpp"
#include "domain/track.hpp"

namespace seabass::gui
{

class SaveContext;

// The cue origins record (domain/cue_origins.hpp,
// local/cue_origins_file.hpp) as a save writes it.

// The key of a catalog row's record on the stick of the catalog at
// `catalogPath` (a PIONEER folder or an Engine Library folder): its audio
// file's (analysisLedgerKeyOf()), or for a rekordbox row whose audio file
// is not there, "anlz:" and the key of the analysis file it names, which is
// where its cues are. Empty when it has neither.
std::string cueOriginsKeyOf(const std::string &catalogPath, const domain::Track &row);

// The record's file of a catalog row (above); empty without a key. A change
// that moves cues declares it in filesToBackup(), noted absent where it is
// not there, so Undo Last Save takes a new one away and puts an older one
// back.
std::string cueOriginsFileOf(const std::string &catalogPath, const domain::Track &row);

// Before a change writes `after` over `before` (one library's whole cue
// list, on its own timeline) for the catalog row `row`: the row's record
// brought up to date (domain::withCueMoves) and written, backed up first.
// Nothing is written when no cue moves. Throws, so the change fails and
// writes no cue, when the row has no key, or the record cannot be read or
// cannot be written.
void recordCueMoves(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    const std::string &library, const std::vector<domain::CuePoint> &before,
                    const std::vector<domain::CuePoint> &after, const std::string &movedBy,
                    domain::CueOriginLines lines = domain::CueOriginLines::StartNew);

// Engine's cues as a writer is given them (rekordbox's timeline) moved onto
// Engine's own, as the record keeps them: `shiftMs` (the writer's
// cueTimelineShiftMs()) taken off every start and loop end.
std::vector<domain::CuePoint> onEngineTimeline(std::vector<domain::CuePoint> cues, double shiftMs);

}  // namespace seabass::gui
