// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "domain/cue_label.hpp"
#include "domain/cue_origins.hpp"
#include "domain/track.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/local/cue_origins_record.hpp"

namespace seabass::infrastructure::engine
{
class LibdjinteropEngineCueWriter;
}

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

// The record's key, its library and its file for a catalog row, and
// Engine's timeline: infrastructure/local/cue_origins_record.hpp, which
// the command line's sync records through too. A change that moves cues
// declares the file in filesToBackup(), noted absent where it is not
// there, so Undo Last Save takes a new one away and puts an older one
// back.
using infrastructure::local::cueOriginsFileOf;
using infrastructure::local::cueOriginsKeyOf;
using infrastructure::local::cueOriginsLibraryOf;
using infrastructure::local::onEngineTimeline;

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

// The record's file as a change declares it in filesToBackup() (above):
// nothing without a key, nor where something other than a file stands in
// its place (a folder), which the save would refuse to back up and so stop
// every track's change; the change itself finds it and leaves only its own
// track alone (recordCueMoves() throws).
std::optional<BackupTarget> cueOriginsBackupTarget(const std::string &catalogPath, const domain::Track &row,
                                                   const std::string &label);

// The same for a record's file, whatever names it.
std::optional<BackupTarget> cueOriginsBackupTargetAt(const std::string &file, const std::string &label);

// A track's file has another name on the stick (Library Health's relink):
// the lines of its record under `oldKey` go to `newKey`, after the ones
// there, those of Engine and of the rekordbox libraries each only when
// asked. Call before the rows are pointed: the lines are on the stick under
// the new name at once and leave the old one when the save ends, so a save
// that stops has them under both. Whether any went. Throws, with both
// records as they were, when either cannot be read or written.
bool carryCueOrigins(SaveContext &ctx, const std::string &stickRoot, const std::string &oldKey,
                     const std::string &newKey, const std::string &newStickPath, bool rekordbox, bool engine);

// The user sets, moves or clears hot cue `pad` of the catalog row `row` by
// hand (#102): where it is, is their choice, so nothing is recorded, and
// the lines of that pad in the row's record end, of every library, with
// Put Back's offer. An Engine loop on the pad is not the pad's cue and keeps
// its line. Written with the save's other records when it ends, backed up
// before, so Undo Last Save has the lines back. A record without such a line
// is not touched, nor one that cannot be read, which offers nothing.
void endCueOrigins(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row, int pad);

// The user gives hot cue `pad` of the row another name or colour by hand
// (#102), as `label` has them for its library: where the cue was first stays
// on offer, and the row's lines of the pad get them, so that Put Back does not
// bring back a name taken away. Which lines, how they are written and undone:
// as endCueOrigins(), but the row's own library's only. `label` as the
// library then reads: the colour in capitals, the name no longer than it keeps.
void labelCueOrigins(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row, int pad,
                     const domain::CueLabel &label);

// Just before a change writes `after` over `before` (one library's whole
// cue list as the stick holds it, on its own timeline) for the catalog row
// `row`, after every check that could still leave the track alone: the
// row's record brought up to date (domain::withCueMoves) and on the stick,
// written durably and read back, before the first moved cue is (#241): at
// once, or where Engine's cues go into a scratch copy of m.db, when the
// save ends and before that copy lands. Nothing when no cue moves.
//
// A save that stops at any moment leaves a line for the place each cue is
// at (domain::cueOriginsAhead()). One that ends tidies: each file is
// written once more only when it holds such a line, or one of a change
// that was left alone (SaveContext::onThisChangeEnd). A save that goes back
// puts the files back. Each file is backed up (Undo Last Save) and
// protected when a change first records into it.
//
// A damaged record: see CueOriginsDamagedMovedAside. With
// CueOriginLines::ContinueOnly a record that cannot be read or written is
// logged and passed over, never thrown for. Otherwise throws, so the change writes
// no cue, when the row has no key, the record cannot be written or read
// (an I/O error, a folder in its place) or is damaged with the switch off.
//
// `backedUp`, the track's record from a Metadata Backup, gives its lines
// for the cues no line of the stick's record left where they are, all of
// them where that is gone or damaged (domain::withBackedUpLines()). Where only those would be written and
// cannot be, that is logged and passed over.
void recordCueMoves(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    const std::string &library, const std::vector<domain::CuePoint> &before,
                    const std::vector<domain::CuePoint> &after, const std::string &movedBy,
                    domain::CueOriginLines lines = domain::CueOriginLines::StartNew,
                    const domain::BackedUpCueOrigins *backedUp = nullptr);

// The cues a catalog row holds on the stick now, on its library's own
// timeline, for a record: an Engine row's as Engine stores them, through
// `engine` when given (the save's writer, its scratch copy included), else
// read from the library at `catalogPath`; a rekordbox or OneLibrary row's
// from its analysis files, through a reader the save shares, so it sees
// what earlier changes of the save wrote. Throws when the row cannot be
// found or read.
std::vector<domain::CuePoint> cuesForRecord(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                                            infrastructure::engine::LibdjinteropEngineCueWriter *engine = nullptr);

// The analysis files `analyzePath` names ("/PIONEER/...") were put back by
// this save, cue lists of the backup's in them: the stick had `cues` there
// before (none where the .EXT was gone), and the next recordCueWrite() of
// that set goes by those. A place only the backup knows is no place the
// stick had.
// `onStick` is what cuesOnStickNow() gives for the set: `cues`, or those of
// the .DAT alone where the .EXT was gone (`extGone`).
void noteCuesBeforePutBack(SaveContext &ctx, const std::string &analyzePath, std::vector<domain::CuePoint> cues,
                           std::vector<domain::CuePoint> onStick, bool extGone = false);

// The cues `row` holds on the stick at this point of the save, on
// rekordbox's timeline, as a scan would read them: what earlier changes of
// the save wrote included, files a restore put back left out (the set's
// cues from before that count). An Engine row needs `engine`. nullopt where
// it cannot be told: the row names no analysis file, or the file is gone or
// damaged. That is not "no cues".
std::optional<std::vector<domain::CuePoint>> cuesOnStickNow(SaveContext &ctx, const std::string &catalogPath,
                                                            const domain::Track &row,
                                                            infrastructure::engine::LibdjinteropEngineCueWriter *engine);

// How a writer takes the cue list it is handed.
enum class CueListTimeline {
    // rekordbox's: what writeHotCues() takes; an Engine writer takes the
    // file's shift off (cueTimelineShiftMs()).
    Rekordbox,
    // As the library stores them (writeEngineStoredCues()).
    AsStored,
};

// recordCueMoves() for a change about to write `after` onto `row`
// (rekordbox, OneLibrary or Engine, row.format) through a cue writer: the
// cues the row holds now (cuesForRecord(); or noteCuesBeforePutBack()'s)
// against `after`, on the
// library's own timeline. For an Engine row `engine` is the writer that
// will write it. Throws as recordCueMoves() does, and when the row's cues
// cannot be read: the change then writes no cue of the track.
//
// `datAtBackup`: the .DAT's list a Metadata Backup kept beside `after`
// (#377). Onto a set this save put back where the .EXT was gone, the cues
// before are then those of domain::placesBeforeByDat(), so a hot cue the
// DJ moved since gets its line; without it, none were there. Only when
// `datAtBackupFile`, the analysis file that list was read from, is the
// one the row names: another file's .DAT says nothing of this one.
void recordCueWrite(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                    std::vector<domain::CuePoint> after, const std::string &movedBy,
                    infrastructure::engine::LibdjinteropEngineCueWriter *engine = nullptr,
                    CueListTimeline timeline = CueListTimeline::Rekordbox,
                    const domain::BackedUpCueOrigins *backedUp = nullptr,
                    const std::optional<std::vector<domain::CuePoint>> *datAtBackup = nullptr,
                    const std::string &datAtBackupFile = {});

// The summary note and the log line of a change that leaves a track alone
// because recordCueWrite() threw: "\"<title>\" was left alone: where its
// cue points were first could not be recorded."
void sayOriginsNotRecorded(SaveContext &ctx, const std::string &label, const domain::Track &row,
                           const std::exception &e);

}  // namespace seabass::gui
