// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "domain/engine_update_planning.hpp"
#include "domain/library_consistency.hpp"
#include "domain/track_scope.hpp"
#include "domain/track.hpp"
#include <optional>

#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "gui/edit/format_write_session.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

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

// Looked at again at Save: whether every file `issue` calls missing is still
// gone (#477). One that is back, or in doubt, is said in the summary and the
// log, and the answer is false: the whole issue stays as it is. A file one
// accent apart is no doubt while another entry of the library names it.
// `catalog` is the library's folder on the stick.
bool stillMissing(SaveContext &ctx, const domain::LibraryConsistencyIssue &issue, const QString &catalog);

// Identifies one track's stray-cue issue: format plus row id.
QString junkKeyFor(const domain::Track &track);

// The Device Library Plus half of a rekordbox cue write, and the one
// place that decides what a failed mirror means: the cues go into the
// OneLibrary rows sharing `written`, the analysis files just written,
// whatever spelling of the audio file's path they store
// (mirrorIntoRowsSharingFiles()), and into no other row's files.
//
// export.pdb and exportLibrary.db are ONE library in two formats, so a
// cue written into one and not the other is a library that disagrees
// with itself -- and a player reading Device Library Plus shows the DJ
// something the page told them was already changed. AddCueChange was
// fixed for that and states the rule; this is that rule, factored out,
// because other changes wrote the same mirror and reported success
// when it failed.
//
// Returns an empty string when the caller should carry on, which covers
// two cases that are NOT the same and are both fine:
//   - the write went through;
//   - no row shares the files, which includes OneLibrary not listing
//     the file at all, so there is no Device Library Plus copy to keep
//     in step and nothing disagrees. Asked before the write rather than
//     inferred from an exception, because 635 of 1118 tracks on a real
//     stick are in that position and none of them is a failure.
// Otherwise the message the change must fail with. Failing also puts the
// DeviceLibrary half back: the save loop restores every file the change
// declared.
QString mirrorCuesToSharingRowsOrExplain(infrastructure::onelibrary::OneLibraryCueWriter &mirror,
                                         const std::string &filePath, const std::vector<std::string> &written,
                                         const std::vector<domain::CuePoint> &cues, SaveContext &ctx,
                                         const std::string &logTag, const QString &what);

// The analysis files a cue write to the DeviceLibrary row `sourceId`
// writes (rekordboxCueFilesFor(): its .EXT, and its .DAT when it is on the
// stick), found through the save's shared index.
// Empty for an id that is not one or a row naming none.
std::vector<std::string> deviceLibraryCueFiles(SaveContext &ctx, const QString &pioneerRoot, const std::string &sourceId);

// Whether the analysis files a cue write to the row `sourceId` of `format`
// would write are damaged: there and readable, but no valid analysis file
// (rekordbox::cueFilesState() says Damaged; a pulled stick leaves such a
// file). The track is then left alone with noteDamagedCueFiles(), before
// anything is recorded or written for it, and the rest of the save goes
// on (#275, #291). Its files were backed up all the same: the save backs
// up every change's filesToBackup() before the first change applies.
// A file that is missing, does not open or reads short is not damaged:
// the writer throws on it and the save fails, as it must. `root` is the
// PIONEER root for rekordbox (the files through deviceLibraryCueFiles())
// and what the change hands sharedOneLibraryWriter() for OneLibrary (its
// cueFilesForContent(), which lists only files that are there: a missing
// .EXT fails nothing there, the writer writes the cue table alone).
// Engine keeps no analysis files: false. Throws, with a message for the
// summary, on a OneLibrary row id that is no number.
bool cueFilesDamaged(SaveContext &ctx, const std::string &format, const QString &root, const std::string &sourceId);

// The summary note and log line for a track cueFilesDamaged() left alone
// on `format`. `title` names it (its file name when it has no title);
// `logTag` starts the log line ("add-cue", "sync", ...). `alsoLeft`, when
// given, is a sentence on what else the change left alone with it.
void noteDamagedCueFiles(SaveContext &ctx, const std::string &title, const std::string &format,
                         const std::string &sourceId, const std::string &logTag, const QString &alsoLeft = {});

// That note itself, naming `libraries` as the pages name them
// ("OneLibrary", "DeviceLibrary and OneLibrary"); none when empty.
QString damagedCueFilesNote(const std::string &title, const QString &libraries, const QString &alsoLeft = {});

// Whether OneLibrary's answer about the row of the copy a Clean Up group or a
// repair keeps (OneLibraryCueWriter::keptRowFor()) holds the group or repair
// back whole: its entry is missing, belongs to another file or cannot be
// read (#444). Asked before anything of it is written, at planning time too.
bool keptRowInPlusHolds(infrastructure::onelibrary::KeptRowInPlus answer);

// The words for such a hold, never the database's own text: what is wrong
// with the kept copy's entry ("OneLibrary lists the copy to keep only under
// the name of another file"), and what helps. `afterScan` for a page that
// says it right after a scan, where scanning again cannot be the advice
// unless the answer may change. Only for an answer keptRowInPlusHolds().
QString keptRowInPlusProblem(infrastructure::onelibrary::KeptRowInPlus answer);
QString keptRowInPlusRemedy(infrastructure::onelibrary::KeptRowInPlus answer, bool afterScan);

// The summary note and log line for a group or repair of the track `title`
// (its file name when it has no title) left alone for that reason. `others`
// names what was not removed ("the others", "the broken rows").
void noteKeptRowInPlusHeld(SaveContext &ctx, const std::string &title,
                           infrastructure::onelibrary::KeptRowInPlus answer,
                           const QString &others, const std::string &logTag);

// The summary note and log line for a `track` left alone because its cues on
// `side` (a format) are not those its change was planned from, or, with
// `unreadable`, could not be read.
void noteCuesNotAsRead(SaveContext &ctx, const domain::Track &track, const std::string &side, bool unreadable,
                       const std::string &logTag);

// refuseCuesReadAtAGuess() for the cues of `track`, by the save's own rates
// of the stick `catalogPath` is on. recordCueWrite() asks it for what a
// change writes; a change asks it itself about cues it only decided by.
void requirePlacedCues(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track,
                       const std::vector<domain::CuePoint> &cues);

// The cues `row` had before this save first wrote its cue file, `now` when
// this is the first change to ask: rekordbox's two libraries name one file,
// and the second row to be written finds what the first wrote, which is no
// change since the scan. `first`, when given, says whether it was the first.
const std::vector<domain::CuePoint> &cuesBeforeSave(SaveContext &ctx, const domain::Track &row,
                                                    const std::vector<domain::CuePoint> &now, bool *first = nullptr);

// A write goes over the cues in a track's first second it has at save time
// (#264), which need not be those the scan saw. The note and the log line
// when it replaced `now` of them, not the `scanned` the page went by before
// Save; nothing when the two agree.
void noteStartCuesReplaced(SaveContext &ctx, const std::string &title, const std::string &format,
                           const std::string &sourceId, const std::string &logTag, int scanned, int now);

// "Rekordbox", "OneLibrary" or "Engine", as the pages name a library.
QString formatLabel(const std::string &format);

// The rule every change writing one track's cues follows on a stick where
// OneLibrary lists one audio file under several rows, which can name
// different analysis files (an export does both):
//
// - A DeviceLibrary row's cues are mirrored into the OneLibrary rows
//   whose own analysis files are among the files just written
//   (`written`), whatever spelling of the path they store, cue tables
//   included, and into no other row
//   (OneLibraryCueWriter::contentIdsSharingFiles()). A row naming files
//   of its own holds cues of its own, which may not be these.
// - A OneLibrary row's own change writes that row and the rows of its file
//   naming the same analysis file, which are one cue source with it
//   (OneLibraryCueWriter::contentIdsWithAnalysisOf()), and no other.
//
// mirrorIntoRowsSharingFiles() is the first: the rows it wrote, in one
// transaction, the exportLibrary.db under `pioneerRoot` backed up first
// under `backupLabel` when that is not empty. None shares (OneLibrary not
// listing the file among the reasons): nothing is written, and the log
// says so under `logTag`. Throws what the writer throws.
std::vector<std::int64_t> mirrorIntoRowsSharingFiles(SaveContext &ctx,
                                                     infrastructure::onelibrary::OneLibraryCueWriter &mirror,
                                                     const std::string &pioneerRoot, const std::string &filePath,
                                                     const std::vector<std::string> &written,
                                                     const std::vector<domain::CuePoint> &cues,
                                                     const std::vector<infrastructure::rekordbox::MovedCue> &moved,
                                                     const std::string &logTag, const std::string &backupLabel);
// The second: the rows it wrote, their cue tables brought in line with
// the analysis file they share (see its definition for why they are not
// checked). Throws what the writer throws.
std::vector<std::int64_t> writeOneLibraryRow(infrastructure::onelibrary::OneLibraryCueWriter &writer,
                                             std::int64_t contentId, const std::vector<domain::CuePoint> &cues,
                                             const std::vector<infrastructure::rekordbox::MovedCue> &moved = {});

// A row of another audio file naming an analysis file a change is about
// to write (#162): its beat grid and waveform would change with the
// track's, its tempo and key would not, and the save would name only the
// track. The rule "unsure means conflict" leaves such a track as it is.
struct RowOfAnotherFile
{
    // "rekordbox" (export.pdb) or "onelibrary" (exportLibrary.db).
    std::string library;
    // The analysis file it names, as the change spells it ("/PIONEER/...").
    std::string datPath;
    // The audio file the row stores, as stored; empty when it stores none.
    std::string audioFile;
};
// The first row naming one of `datPaths` or a sibling of one (.EXT, .2EX)
// that is not one of the track's own: in export.pdb through `pdb` (the
// save's writer, its row index read once for every track:
// PdbRowWriter::trackIdsNamingAnalysisFile()), any row not among
// `ownPdbIds`; in OneLibrary through `oneLibrary`, found by the analysis
// file each row names whatever path it stores, in any letters and by any
// of the set's three files (OneLibraryCueWriter::
// contentIdsNamingAnalysisSet()), any row not among
// `ownContentIds` whose stored path is not the audio file's either. The
// own rows are the ones the change found for its audio file by the keyed
// lookups (#152: trackIdsForFile(), contentIdsForFile()); a OneLibrary
// row they leave out (contentIdsForFile() takes the exact spelling alone
// where there is one) is still the track's own when its path, joined as
// the readers join it, has the file's normalizedPathKey and the stick's
// folders do not say two files: trackIdsForFile()'s rule, and the
// restore's prepare's; one the stick cannot tell is another's (#479).
// Such a row shows the grid written, and its tempo
// and key are not written by the changes, as before #162. A row storing
// no audio path, or one these rules call another file, is another
// file's. Either writer may be
// null (that library is not on the stick). Engine keeps a track's
// analysis in its own row, never in a file other rows name, and has
// nothing to look at here. nullopt on an ordinary stick. Throws what the
// writers throw when the rows cannot be read: the caller cannot tell then.
std::optional<RowOfAnotherFile> rowOfAnotherFileNaming(const std::vector<std::string> &datPaths,
                                                       const std::string &pioneerRoot, const std::string &audioFile,
                                                       const infrastructure::rekordbox::PdbRowWriter *pdb,
                                                       const std::vector<std::uint32_t> &ownPdbIds,
                                                       infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary,
                                                       const std::vector<std::int64_t> &ownContentIds);
// The other track as the summary names it: "\"t seven.wav\"" by the file
// name the row stores, or "a row that names no audio file".
QString rowOfAnotherFileWords(const RowOfAnotherFile &row);

// The same rule before staging, for the prepares of Restore original
// analysis and Analyse again (#162, #176), from the catalogs they read:
// every row of export.pdb and exportLibrary.db naming an analysis file,
// by rekordbox::analysisFileSetKeys() (the .DAT's key for all three files
// of a set), whatever audio file it names (none included), with how the
// page names its track. Made once per request from rows the catalogs
// already hold, so a playlist of hundreds asks it per track without a
// table read.
struct AnalysisNamingRow
{
    std::string filePath;
    std::string title;
    std::string artist;
};
using RowsByAnalysisFile = std::map<std::string, std::vector<AnalysisNamingRow>>;
RowsByAnalysisFile rowsByAnalysisFile(const std::optional<std::vector<domain::Track>> &deviceLibrary,
                                      const std::optional<std::vector<domain::Track>> &oneLibrary);
// Why a track whose audio file is `filePath` (as the catalogs give it)
// must not get any of `datPaths` written, because a row of another audio
// file in `rows` names one of them; empty on an ordinary stick. The other
// track is named as the page names a track ("\"Title, Artist\"", its file
// name where it has no title). "Another audio file" is the rule
// PdbRowWriter::trackIdsForFile() finds a file's rows by: another
// normalizedPathKey, or the same where the stick's folders (`folders`,
// kept for the request) say two files or cannot tell (#479); a row naming
// no audio file is another's. `doing` says what would change that track ("restoring it",
// "analysing it again").
std::string sharedWithAnotherTrack(const std::vector<std::string> &datPaths, const std::string &filePath,
                                   const RowsByAnalysisFile &rows, infrastructure::paths::FolderNames &folders,
                                   const std::string &doing);

// The cues of `cues` the rekordbox and OneLibrary writers leave out
// (rekordbox::cuesWithNoPlace()), in the save log: one line per track,
// "N cue point(s) of <stick-relative path> have no place on the track and
// were left out", with why. Neither writer has a result of its own to say
// it in. Said once per track and save: a change that writes the same set
// into DeviceLibrary and Device Library Plus, or a second change on the
// track leaving out the same cues, adds no second line. `sourceId` names
// a track with no file path. Nothing is recorded when every cue fits.
void recordCuesLeftOut(SaveContext &ctx, const std::string &filePath, const std::string &sourceId,
                       const std::vector<domain::CuePoint> &cues);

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
// but a copy of exportLibrary.db, once a save (oneLibraryCueFiles()).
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

// A change pointed rows at other analysis files (#551): the export.pdb
// rows `pdbIds` and the exportLibrary.db rows `oneLibraryIds` name
// `analyzePath` now. The save's index and OneLibrary's list of named files
// follow, so that a change after it in the same save writes cue points into
// the files the rows name, not into the old ones its save then removes.
void analysisPathsRepointed(SaveContext &ctx, const QString &pioneerRoot, const std::vector<std::uint32_t> &pdbIds,
                            const std::vector<std::int64_t> &oneLibraryIds, const std::string &analyzePath);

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

// The save's shared writer for `pioneerRoot` if an earlier change opened
// it, else nullptr: for a read that must not open the stick's live
// exportLibrary.db itself (#110).
infrastructure::onelibrary::OneLibraryCueWriter *existingOneLibraryWriter(SaveContext &ctx,
                                                                           const std::string &pioneerRoot);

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
// The same cache as `reader`'s sample rate and lead-in source, for a change
// that reads a row's cues itself and writes them back (#433): both sides
// ask one source.
void useSaveRates(SaveContext &ctx, infrastructure::engine::LibdjinteropEngineReader &reader,
                  const std::string &realEngineLibraryPath);

// For the rest of the save both sources answer for `file`, which the
// library's rows name and nothing on the stick opens by, from `stored`: the
// same file with an accent of its name in another form, as the caller found
// out (keptAudioFile(), #617).
void useAudioFileAs(SaveContext &ctx, const std::string &realEngineLibraryPath, const std::string &file,
                    const std::string &stored);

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
// faster to scratch. Correctness does not depend on it. For Engine the
// session plans for at least the save's count of changes writing m.db
// (SaveContext::changesWriting()), so a cue change that asks first with
// hint 0 does not decide for a bulk write behind it.
//
// closesPerItem, like the hint, comes from whichever change asks first:
// how many files one of its items closes on the stick when written
// directly (FormatWriteSession); zero for none counted.
FormatWriteSession &sharedFormatWriteSession(SaveContext &ctx, const std::string &format,
                                              const std::string &catalogPath, int itemCountHint,
                                              const std::string &label, int closesPerItem = 0);

// The session sharedFormatWriteSession() made for this catalog in this
// save, or nullptr when no change wrote it. Where that save's writes to
// the catalog actually are -- a scratch copy until the save commits --
// is its writeRoot().
FormatWriteSession *existingFormatWriteSession(SaveContext &ctx, const std::string &format,
                                               const std::string &catalogPath);

// The save's one export.pdb writer for the rekordbox catalog `session`
// writes (its writeRoot()), opened by whichever change asks first and
// shared by every change after it: a save that imports a thousand tracks
// into a playlist reads, parses and writes the file once rather than once
// per track and once per entry. Nothing a change writes through it is
// committed by the change. The rows are held until
// SaveContext::landHeldWrites() writes them: before the first change that
// does not share them, and after the last change. A save that fails goes
// back without them. A crash or a pulled stick before a landing loses
// every held change's rows from export.pdb, not one change's
// (SaveContext::landHeldWrites() says what that leaves).
//
// A change calls PdbRowWriter::endEdit() where it used to commit a writer
// of its own, after each edit that writer committed: so the file written
// once is byte for byte the file those writers left, each page's last
// transaction and sequence included. But for a playlist written anew more
// than once before a landing: its rows are used again, so the file has
// fewer gaps and lists the same tracks in the same order (#599).
//
// Only for a change that answers PendingChange::sharesHeldWrites() with
// true, and so never opens the file any other way. One that has to,
// within its own apply(), calls SaveContext::landHeldWrites() first.
infrastructure::rekordbox::PdbRowWriter &sharedPdbRows(SaveContext &ctx, const FormatWriteSession &session);

// The save's one lookup of Engine rows by file for the library `session`
// writes (its writeRoot(), paths relative to its realRoot()), shared by
// every change that asks: the rows' paths are read once and kept while
// the library has no row added (EngineTrackFileIndex), so a playlist of a
// thousand tracks does not read the Track table a thousand times. A row
// a change earlier in the save added is found. Closed with the save's
// other shared() resources when a change goes back.
infrastructure::engine::EngineTrackFileIndex &sharedEngineTrackFiles(SaveContext &ctx, const FormatWriteSession &session);

// Engine's playlists at a path, or with these titles, for an edit of the
// DJ's in the library `session` writes: without the ones Seabass keeps
// rekordbox's My Tags in (#369). Throws, in words for the DJ, where only such
// a one is there (infrastructure::engine::withoutTagLists()).
std::vector<std::int64_t> djsEnginePlaylistsAtPath(const FormatWriteSession &session, const std::string &path);
std::vector<std::int64_t> djsEnginePlaylistsByTitles(const FormatWriteSession &session,
                                                     const std::vector<std::string> &titles);
// How a Sync takes that: rekordbox has a playlist "My Tags" and the tags'
// folder could not give up its name. The change is left alone, so it is
// offered again, with a note, and the rest of the save stands.
ChangeOutcome leftForTagLists(SaveContext &ctx, const infrastructure::engine::LeadsToTagLists &why,
                              const std::string &label);

// What an edit hands those lookups, and the ones in OneLibrary, so a row
// the stick cannot tell to be its file's is never written (#479): cleared
// at each call, with the folders one change of the save listed kept for the
// next. A wrong answer from a listing that went stale can be undone; a
// delete, which cannot, lists its own.
infrastructure::paths::AskWhoseRow &askWhoseRow(SaveContext &ctx);
// Before a change asks for the rows of `file` with askWhoseRow(): lets it
// know every two tracks of almost one name that some library of the stick
// lists, one of them without its file (paths::learnTwoTracks()), for a
// library that lists only the other one of them (#479). Read once a save,
// and only for a name that can have such a twin. After a library that does
// not read, a row in the other accent form is not told
// (AskWhoseRow::libraryNotRead). In track_rows.cpp, with the other looks
// at whole catalogs.
void learnTwoTracks(SaveContext &ctx, const std::string &pioneer, const std::string &engine, const std::string &file);
// The same question of catalogs read whole, for what is prepared before a
// save: whether the row naming `rowFile` is `file`'s, for two paths of one
// normalizedPathKey. As paths::isRowOfFile(), and nullopt also where a
// library that was read lists two tracks of the key, one of them without
// its file, and the row may be the other's (paths::mayBeAnotherTracks()),
// unless spelled as `file`. Read every library before asking.
class RowOwners
{
public:
    void read(const std::vector<domain::Track> &rows);  // all of one library
    std::optional<bool> isRowOf(const std::string &rowFile, const std::string &file);
    infrastructure::paths::AskWhoseRow ask;
};

// Why such a row is left alone, and with it an edit in which some library
// has no other row for the file: "the stick may have two files of almost
// the same name, and Seabass cannot tell which of them rekordbox means".
// `formats` as "rekordbox", "onelibrary", "engine", in any order.
QString rowNotToldWhy(const std::set<std::string> &formats);
// What to do about it, two sentences; `then` ends the second: "make the
// change again".
QString rowNotToldAdvice(const QString &then);
// Both, for a place that adds the last full stop itself.
std::string rowNotToldReason(const std::set<std::string> &formats, const QString &then);
// For an edit that was made, in the file's own rows, beside such a row.
void noteRowsNotTold(SaveContext &ctx, const QString &title, const std::set<std::string> &formats);

// `tracks` were deleted from the stick: noted there for Sync after
// rekordbox Export (infrastructure/local/deleted_tracks_record.hpp), under
// `label`'s undo copy. False, with `why`, when the note cannot be written.
bool noteThatTheyWereDeleted(SaveContext &ctx, const std::filesystem::path &stickRoot,
                             const std::vector<domain::DeletedTrack> &tracks, const std::string &label, std::string *why);

// The DJ put the track of `filePath` on the stick, or into Engine, again:
// such a note of it goes. The stick's notes are read once a save. One that
// cannot be taken away is logged and fails nothing: Sync asks about a track
// only while Engine does not have it.
void forgetThatItWasDeleted(SaveContext &ctx, const std::string &filePath, const std::string &label);

}  // namespace seabass::gui
