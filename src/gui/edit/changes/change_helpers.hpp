// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <cstdint>
#include <string>
#include <vector>

#include "domain/library_consistency.hpp"
#include "domain/track_scope.hpp"
#include "domain/track.hpp"
#include <optional>

#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "gui/edit/format_write_session.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"

namespace seabass::gui
{

class SaveContext;

// The few naming helpers a change class and its controller both need.
// Everything else a change needs lives in that change's own source file.
//
// The keys matter beyond cosmetics: staging is keyed on PendingChange::id(),
// so a key that is not stable across a re-scan would stage the same repair
// twice, and the controller derives the same key when it asks whether an
// issue is already staged. One definition, used by both, keeps those two
// answers from drifting apart.

// Which catalog an issue came from. Every reader sets Track::format, and a
// consistency check only ever runs against one catalog, so the survivor or
// the first broken row name it identically.
QString issueFormat(const domain::LibraryConsistencyIssue &issue);

// Identifies an issue across re-scans: its format plus every row id it
// covers, survivor first.
QString issueKeyFor(const domain::LibraryConsistencyIssue &issue);

// Identifies one track's stray-cue issue: format plus row id.
QString junkKeyFor(const domain::Track &track);

// The Device Library Plus half of a rekordbox cue write, and the one
// place that decides what a failed mirror means.
//
// export.pdb and exportLibrary.db are ONE library in two formats, so a
// cue written into one and not the other is a library that disagrees
// with itself -- and a player reading Device Library Plus shows the DJ
// something the page told them was already changed. AddCueChange was
// fixed for that and states the rule; this is that rule, factored out,
// because four other changes wrote the same mirror and reported success
// when it failed.
//
// Returns an empty string when the caller should carry on, which covers
// two cases that are NOT the same and are both fine:
//   - the write went through;
//   - OneLibrary does not list this file at all, so there is no Device
//     Library Plus copy to keep in step and nothing disagrees. Asked
//     before the write rather than inferred from an exception, because
//     635 of 1118 tracks on a real stick are in that position and none
//     of them is a failure.
// Otherwise the message the change must fail with. Failing also puts the
// DeviceLibrary half back: the save loop restores every file the change
// declared.
QString mirrorCuesOrExplain(infrastructure::onelibrary::OneLibraryCueWriter &mirror,
                            const std::string &filePath, const std::vector<domain::CuePoint> &cues,
                            SaveContext &ctx, const std::string &logTag, const QString &what);

// "3 hot, 1 memory (...)" -- the human summary of a cue set. Mirrors the
// command line's own wording so both report a sync identically.
QString describeCues(const std::vector<domain::CuePoint> &cues);

// What a write does, which decides which files it touches. rekordbox keeps
// cue data in per-track analysis files and rows in export.pdb, so a
// cue-only write never touches the catalog -- naming it anyway would put a
// file in the backup record that the save does not change, and Undo would
// then restore a file this save never touched.
struct WriteScope
{
    // Writes this track's cue data. Usually true; false for a change that
    // only rewrites catalog rows -- a Library Health repair with nothing
    // to merge onto the survivor removes rows without touching a single
    // analysis file, and naming one would be an over-declaration.
    bool cueData = true;
    // Also rewrites rows in the catalog itself (rekordbox's export.pdb).
    // A cue write does not: rekordbox keeps cue data in per-track analysis
    // files, so naming the catalog would put a file in the backup record
    // that the save never changes, and Undo would restore it.
    bool catalogRows = false;
    // Also writes the OneLibrary copy of the same library. Some workflows
    // mirror there and some do not, and it is not inferable from the
    // format -- Add Cue, Local Cue restore, stray-cue removal and
    // duplicate-cue consolidation mirror; Sync does not. Getting this wrong in
    // either direction is a real defect: too few leaves a file overwritten
    // with no backup, too many has Undo restore a file the save never
    // touched.
    bool oneLibraryMirror = false;
};

// Every file a write of `kind` to `track` under `root` would overwrite.
//
// Path resolution ONLY: no writers, no scratch copy, and no database opened
// but exportLibrary.db, to read, once a save (oneLibraryCueFiles()).
// That is the whole reason it exists apart from each change's own
// makeContext(), which resolves the same paths but also constructs
// everything -- calling that from filesToBackup() would open every
// database before the save had decided to proceed.
//
// Keyed on domain::TrackId (format + sourceId) rather than a bare id.
// A sourceId is not unique across formats, and this function decides which
// file gets overwritten; the pair exists precisely so that cannot be got
// wrong silently.
//
// Returns nothing for an unusable sourceId rather than guessing a path
// from it -- apply() reports the bad id, and a wrong path here would back
// up one file while the save overwrote another.
std::vector<std::string> filesWrittenFor(WriteScope scope, const domain::TrackId &track, const QString &root,
                                         SaveContext &ctx);

// The analysis files a cue write to OneLibrary's row `sourceId` can touch:
// the ones the row names, where they are on the stick. None for a row that
// names none, or whose file is not there: only its cue table is written then.
// Which file a row names is in the database alone. One query answers for all
// of its rows, for the whole save, asked before anything is written; a
// database that cannot be read answers nothing, and is said in the log.
std::vector<std::string> oneLibraryCueFiles(SaveContext &ctx, const std::string &pioneerRoot,
                                            const std::string &sourceId);

// The save's one analysis-path index for this catalog, built by whichever
// change asks first and shared by the rest.
//
// Without it a rekordbox save parses the whole 1.4 MB export.pdb twice per
// item -- once to find the file to back up, once inside the cue writer --
// so a 200-item save parsed it 400 times. This makes it once.
//
// Returns nullptr when the database cannot be read at all, which leaves
// every caller on the old per-call lookup rather than failing the save.
const infrastructure::rekordbox::AnlzPathIndex *sharedAnlzPathIndex(SaveContext &ctx, const QString &pioneerRoot);

// The save's one OneLibrary writer for this database, built by whichever
// change asks first and shared by the rest.
//
// Nine call sites used to construct one per item. Each construction is
// cheap, but the first write through it opens two SQLCipher connections,
// and each open derives the key from a passphrase: 115 ms of CPU that a
// scratch copy or a faster disk does nothing for. That derivation is the
// single largest per-item cost in a save against a real stick. One writer
// per save pays it once.
//
// realStickRoot matters when the database being written is a scratch copy:
// its parent is a temp directory, not the stick, and every content-path
// lookup resolves against the real stick's layout. Pass it explicitly
// there.
infrastructure::onelibrary::OneLibraryCueWriter &sharedOneLibraryWriter(
    SaveContext &ctx, const std::string &pioneerRoot,
    const std::optional<std::string> &realStickRoot = std::nullopt);

// The save's one Engine cue writer for this library, for the call sites
// that would otherwise build one per item. Opening an Engine library is a
// full SQLite open plus schema detection, about 151 ms against a stick.
infrastructure::engine::LibdjinteropEngineCueWriter &sharedEngineCueWriter(SaveContext &ctx,
                                                                           const std::string &engineLibraryPath);

// Gives `writer` the save's lead-in source for the stick that holds the
// Engine library at `realEngineLibraryPath` (the real folder, never a
// scratch copy) (#50): one metadata cache per stick and save, checked
// against each file and probed once when it does not know it, the same
// CachedSampleRates::leadInOf() the catalog's Cues stage reads cues
// through. So the writer takes off exactly the shift the reader added,
// from the same answer, rather than reading the file's start on its own.
// The cache is written back when the save finishes.
void useSaveLeadIns(SaveContext &ctx, infrastructure::engine::LibdjinteropEngineCueWriter &writer,
                    const std::string &realEngineLibraryPath);

// Gives `reader` the rates that save's writers go by, for the rows that
// hold none themselves (#433).
void useSaveRates(SaveContext &ctx, infrastructure::engine::LibdjinteropEngineReader &reader,
                        const std::string &realEngineLibraryPath);

// An entry Repair All cannot repair in OneLibrary (#444): into the stick's
// log, and named in the save's warning once the save has landed. For a
// change that has written nothing yet and is then skipped, so that one such
// entry does not stop a save of many.
void noteLeftUnrepaired(SaveContext &ctx, const std::string &title);
// Library Health's files looked at again at the save (#634), as its scan
// looks: whether each one `issue` calls missing still is, and the copy to
// keep has its file. Otherwise the answer is false, the entry stays, and the
// save's warning names it. Not being able to tell is false too, and so is a
// library folder that is gone: `catalog` is where it was scanned.
bool filesAreAsScanned(SaveContext &ctx, const domain::LibraryConsistencyIssue &issue, const QString &catalog);
// The same for a group Clean Up cannot clean up there.
void noteGroupLeft(SaveContext &ctx, const std::string &title);
// Its OneLibrary row for a copy to remove may be another file's (#479).
void noteGroupLeftForAnotherFile(SaveContext &ctx, const std::string &title);

// Why a change cannot add or remove rows in the Engine library at
// `enginePath` (the Engine Library folder), or an empty string when it
// can. Refused: no path, no library there, and Engine 1.x, whose m.db
// sits at the library's root and keeps its performance data in p.db, a
// layout the row writers (engine_track_rows, engine_playlists) do not
// know. Asked before anything is opened, so a refusal writes nothing.
QString engineRowWriteRefusal(const QString &enginePath);

// An Engine track id from a row's sourceId: the whole string as a
// positive id, or nothing ("12x" is not track 12).
std::optional<std::int64_t> engineId(const std::string &sourceId);

// A playlist path in a change's description or error, in double quotes.
QString quotedPath(const std::string &path);

// The save's one write target for a catalog database -- the scratch
// decision, the backup and the commit -- for every change that writes it,
// whichever feature staged that change.
//
// Keyed on the database file, deliberately, and not on the feature.
// FormatWriteSession's own class comment has always promised that "every
// change of one save that writes the same catalog uses the same copy",
// but each feature kept a session inside its own per-feature context, so
// the promise held only within a feature. Two features writing one
// database in one save is not hypothetical: Clean Up scratches
// export.pdb while Restore Metadata writes a rating into it, and whoever
// commits second wins -- either the ratings vanish while the page reports
// them applied, or a save that landed reports failure. Sharing the
// session means there is one copy, one commit, and nothing to race.
//
// itemCountHint and label come from whichever change asks first, since
// the scratch decision is made once, at construction. That makes the
// hint a lower bound rather than a total, which only ever costs speed:
// too low a hint writes directly to a database that would have been
// faster to scratch. Correctness does not depend on it.
FormatWriteSession &sharedFormatWriteSession(SaveContext &ctx, const std::string &format,
                                              const std::string &catalogPath, int itemCountHint,
                                              const std::string &label);

// The session sharedFormatWriteSession() made for this catalog in this
// save, or nullptr when no change wrote it. Where that save's writes to
// the catalog actually are -- a scratch copy until the save commits --
// is its writeRoot().
FormatWriteSession *existingFormatWriteSession(SaveContext &ctx, const std::string &format,
                                               const std::string &catalogPath);

// Whether a row of `track`, by its catalogRows in every library of the stick
// or else in the library it was read from, names another file by now than the
// page showed (#626): a page finds its rows by their numbers, and a library
// written anew on the same stick numbers its songs afresh. `path` is where the
// page's `format` is. Each library is read once in a save, at the first
// question. A row that is gone is left to the writers.
bool rowIsAnotherSong(SaveContext &ctx, const domain::Track &track, const QString &format, const QString &path);

}  // namespace seabass::gui
