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

// What a move does with a record whose content is damaged (#192 Q8,
// Sebastian decides; one switch): with it on, the damaged record is set
// aside (backed up with the save, so Undo puts it back) and a new one
// started, which the save's summary says; off, the move is refused. A
// record that cannot be read at all (an I/O error) or has a folder in its
// place is never set aside: the move is refused. A refused move leaves
// only its own track alone, never the save. Restore original analysis
// never waits on the record (CueOriginLines::ContinueOnly): it goes on
// without it, logging why.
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

// An analysis file path as a writer spells it (absolute, under the stick)
// made the catalog's way, from the stick's root ("/PIONEER/..."); as it
// was when it is not under the stick.
std::string stickRelativeAnalysisFile(const std::string &stickRoot, const std::string &file);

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

// Just before a change writes `after` over `before` (one library's whole
// cue list as the stick holds it, on its own timeline) for the catalog row
// `row`, after every check that could still leave the track alone: the
// row's record brought up to date (domain::withCueMoves) and kept for the
// end of the save. Nothing when no cue moves.
//
// All of a change's lines or none: what a change records joins the save
// only when the change ends having done what it was for
// (SaveContext::onThisChangeEnd); a change skipped or left alone, by a
// check after it recorded or by a record that failed, leaves no line. The
// save writes each file it touched once, after the last change (a finish
// hook; a save that goes back writes none), read back and compared; a
// file that cannot be written fails the save, which puts everything
// back. Each file is backed up (Undo Last Save) and protected when a
// change first records into it.
//
// A damaged record: see CueOriginsDamagedMovedAside. With
// CueOriginLines::ContinueOnly a record that cannot be read is logged and
// passed over, never thrown for. Otherwise throws, so the change writes
// no cue, when the row has no key, the record cannot be read (an I/O
// error, a folder in its place) or is damaged with the switch off.
void recordCueMoves(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    const std::string &library, const std::vector<domain::CuePoint> &before,
                    const std::vector<domain::CuePoint> &after, const std::string &movedBy,
                    domain::CueOriginLines lines = domain::CueOriginLines::StartNew);

// Engine's cues as a writer is given them (rekordbox's timeline) moved onto
// Engine's own, as the record keeps them: `shiftMs` (the writer's
// cueTimelineShiftMs()) taken off every start and loop end.
std::vector<domain::CuePoint> onEngineTimeline(std::vector<domain::CuePoint> cues, double shiftMs);

}  // namespace seabass::gui
