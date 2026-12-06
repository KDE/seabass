// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "domain/cue_origins.hpp"
#include "domain/track.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

class SaveContext;

// The cue origins record (domain/cue_origins.hpp,
// local/cue_origins_file.hpp) as a save writes it.

// What a move does with a record that cannot be read (#192 Q8, Sebastian
// decides; one switch): with it on, the damaged record is moved aside
// (backed up with the save, so Undo puts it back) and a new one started,
// which the save's summary says; off, the move is refused. One bad record
// never stops a whole playlist either way: a refused move leaves only its
// own track alone. Restore original analysis never waits on the record
// (CueOriginLines::ContinueOnly): it goes on without it, logging why.
inline constexpr bool CueOriginsDamagedMovedAside = true;

// The key of a catalog row's record on the stick of the catalog at
// `catalogPath` (a PIONEER folder or an Engine Library folder): its audio
// file's (analysisLedgerKeyOf()), or for a rekordbox row whose audio file
// is not there, "anlz:" and the key of the analysis file it names, which is
// where its cues are. Empty when it has neither.
std::string cueOriginsKeyOf(const std::string &catalogPath, const domain::Track &row);

// The library a row's lines are of: "engine" for an Engine row; for a
// rekordbox ("rekordbox", export.pdb) or OneLibrary ("onelibrary") row,
// the format, ":" and the key of the analysis file the row names
// (normalizedPathKey, from the stick's root), since two rows of one audio
// file naming two analysis files are two cue lists. The format alone for a
// row naming none.
std::string cueOriginsLibraryOf(const std::string &format, const std::string &analysisFile);

// The OneLibrary rows (their analysis files) whose cues a DeviceLibrary
// write moves through the mirror into rows sharing `written` files
// (mirrorCuesToSharingRowsOrExplain()) although no DeviceLibrary row names
// their file: a cue list of their own, so lines of their own
// ("onelibrary:<file>"). Each file once; a row naming a DeviceLibrary
// row's file is that row's list, recorded as "rekordbox:<file>".
std::vector<std::string> oneLibraryFilesMovedAlong(const std::vector<std::string> &oneLibraryFiles,
                                                   const std::vector<std::string> &deviceLibraryFiles,
                                                   const std::vector<std::string> &written);

// The record's file of a catalog row (above); empty without a key. A change
// that moves cues declares it in filesToBackup(), noted absent where it is
// not there, so Undo Last Save takes a new one away and puts an older one
// back.
std::string cueOriginsFileOf(const std::string &catalogPath, const domain::Track &row);

// The record's file as a change declares it in filesToBackup() (above):
// nothing without a key, nor where something other than a file stands in
// its place (a folder), which the save would refuse to back up and so stop
// every track's change; the change itself finds it and leaves only its own
// track alone (recordCueMoves() throws).
std::optional<BackupTarget> cueOriginsBackupTarget(const std::string &catalogPath, const domain::Track &row,
                                                   const std::string &label);

// Before a change writes `after` over `before` (one library's whole cue
// list as the stick holds it, on its own timeline) for the catalog row
// `row`: the row's record brought up to date (domain::withCueMoves) and
// written, backed up first. Nothing is written when no cue moves.
//
// A damaged record: see CueOriginsDamagedMovedAside. With
// CueOriginLines::ContinueOnly a record that cannot be read or written is
// logged and passed over, never thrown for. Otherwise throws, so the
// change writes no cue, when the row has no key, something other than a
// file is where the record goes, or the record cannot be written.
void recordCueMoves(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    const std::string &library, const std::vector<domain::CuePoint> &before,
                    const std::vector<domain::CuePoint> &after, const std::string &movedBy,
                    domain::CueOriginLines lines = domain::CueOriginLines::StartNew);

// Engine's cues as a writer is given them (rekordbox's timeline) moved onto
// Engine's own, as the record keeps them: `shiftMs` (the writer's
// cueTimelineShiftMs()) taken off every start and loop end.
std::vector<domain::CuePoint> onEngineTimeline(std::vector<domain::CuePoint> cues, double shiftMs);

}  // namespace seabass::gui
