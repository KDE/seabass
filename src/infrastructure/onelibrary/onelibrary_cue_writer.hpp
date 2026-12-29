// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <stdexcept>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

#include "infrastructure/onelibrary/kept_row_in_plus.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "domain/cue_label.hpp"
#include "domain/onelibrary_cue_table.hpp"
#include "domain/playlist_path.hpp"
#include "domain/track.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/onelibrary/onelibrary_rating_as_read.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::infrastructure::onelibrary
{

// Best-effort writer for Rekordbox's newer "OneLibrary" / "Device Library
// Plus" format (exportLibrary.db, alongside export.pdb on the same
// stick), cue points (writeCuesForPath) and, for cleanup, whole track
// rows (removeTrackByPath). See docs/onelibrary-format.md for the
// reverse-engineering this is based on, including the parts that are
// genuinely unverified (the exact meaning of a couple of secondary
// fields) and should be re-checked once real hardware-written example
// data is available.
//
// Deliberately NOT an application::CueWriter: that interface identifies
// a track by its format's own sourceId, but OneLibrary's content_id is a
// *separate* id space from export.pdb's track id (confirmed empirically
// during development, the same file's export.pdb id and OneLibrary
// content_id can differ). The one identifier both databases actually
// share is the track's file path, so that's what this takes instead.
//
// Deliberately does NOT do its own backup: callers should back up
// exportLibrary.db through the same infrastructure::backup::BackupStore
// (and add the resulting record to whatever backup list drives that
// operation's Undo) that already covers export.pdb/m.db for the same
// operation, see cleanup_controller.cpp's call site. Keeping every
// backup for one user-facing operation under one BackupStore/manifest is
// what makes Undo actually cover everything touched.
// Thrown when a save's rows are committed but the write-ahead log could
// not be folded. The distinction matters: the changes DID land, so a save
// loop must not report them as still pending and invite a second apply.
class OneLibraryLogNotFolded : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// Thrown inside this class when a write's read-back could not be MADE:
// the verify connection could not be opened or keyed, or its statement
// could not be prepared or stepped, for a reason that is not the
// database being damaged -- BUSY, LOCKED, CANTOPEN or IOERR (the codes
// readBackConnection()/the ReadBackStatement helper treat as "could not
// be made"; anything else, CORRUPT or NOTADB above all, is a failed
// check and is thrown on, not converted). The write itself had already
// committed by the time every read-back runs, so this is not a failed
// write: it is "written, could not be checked". runReadBack() catches it
// at every read-back site and records the outcome instead of letting it
// escape a write method, so no write method throws it; a read-back that
// ran and found the wrong rows is a failed write and still throws
// std::runtime_error.
class OneLibraryReadBackNotMade : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// Thrown when OneLibrary simply does not list a file.
//
// Not a failure of the write, and usually not a fault at all: a stick's
// three catalogs do not have to hold the same rows, and in practice they
// often do not -- on a real stick, every duplicate copy that Clean Up
// went after existed in DeviceLibrary and in Engine but had no
// exportLibrary.db row at all. A caller mirroring a change into
// OneLibrary has nothing to mirror for such a file, which is different
// from a write that was attempted and went wrong, and different again
// from a database that could not be opened.
//
// Its own type rather than a message to match on: the one caller that
// must tell these apart was aborting an entire save over it.
class OneLibraryRowMissing : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// No row is chosen because rows name the file in two or more spellings
// that differ only in case or accents (contentIdsMatching). A
// OneLibraryRowMissing to every caller that takes it as one; a caller
// that must not take "two spellings" for "no row" catches this first.
class OneLibraryRowInTwoSpellings : public OneLibraryRowMissing
{
public:
    using OneLibraryRowMissing::OneLibraryRowMissing;
};

// No row is certainly the file's, and one may be: it is spelled otherwise,
// and the stick cannot tell which of two files it means (#479,
// paths::isRowOfFile()). Which row it is not being known, as above.
class OneLibraryRowNotTold : public OneLibraryRowInTwoSpellings
{
public:
    using OneLibraryRowInTwoSpellings::OneLibraryRowInTwoSpellings;
};

// The row a removal would repoint playlists AT is the one missing. The
// opposite of OneLibraryRowMissing above in what it means for a caller:
// the row to remove is right there, and removing it with nowhere to send
// its playlist entries would take the track out of this catalog
// altogether. Deliberately NOT derived from OneLibraryRowMissing, so a
// caller treating "not listed" as a non-event cannot swallow this one by
// accident -- which is exactly what happened while both cases threw the
// same type.
class OneLibrarySurvivorMissing : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// The doomed row and the row it would be replaced by are the same row.
// Also not a failure of the write: two catalog rows for one audio file
// are a duplicate group like any other, and OneLibrary keys on the
// path, so both sides of that group land on one content row. There is
// then nothing to remove and nothing to repoint -- the row the group
// keeps is already the row it has.
//
// Its own type for the same reason as OneLibraryRowMissing above: a
// caller that must fail a save when a mirror write goes wrong cannot
// tell this apart from one by reading a message.
class OneLibrarySameRow : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// The rows that share a row's analysis file could not be looked up (a
// query that failed): which rows one cue list belongs to is not known,
// so a caller writes nothing for the track rather than the row alone.
class OneLibraryRowsUnknown : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// A content row's cue table as writeCuesForPath() writes it, in cue_id
// order: kind 0 is a memory cue, 1 to 8 the hot cue slot, and a loop has
// its out point past its in (or isActiveLoop set). Any other kind is kept
// as read and marked not understood. Nothing takes a track's cues from
// here (the analysis file is what players read, #59); Library Health
// compares the two (#57).
std::vector<domain::CueTableEntry> readCueTable(const SqlCipherDb &db, int64_t contentId);

// Every row's cue table, in one query, for a caller that reads them all
// and writes nothing: exportLibrary.db opened read-only, read, closed.
class OneLibraryCueTables
{
public:
    explicit OneLibraryCueTables(const std::string &pioneerRoot);
    // Empty for a row with no cues in the table.
    const std::vector<domain::CueTableEntry> &of(int64_t contentId) const;

private:
    std::map<int64_t, std::vector<domain::CueTableEntry>> m_tables;
};

// The stick's exportLibrary.db as one read opens it: always a copy of it
// and its -wal (#110). rekordbox keeps it in WAL mode, where a read-only
// connection writes the -shm, and its header is encrypted, so the mode
// cannot be told from the bytes the way a plain SQLite file's can. See
// database_read_copy.hpp. Throws when the copy cannot be made.
// ReadFor::Writing: the live file, for a save reading what it writes.
StickDatabaseRead oneLibraryDatabaseRead(const std::string &pioneerRoot, ReadFor purpose = ReadFor::Reading);

// Every content row's id and path in the stick's exportLibrary.db, read
// from a copy of it and its -wal (infrastructure::DatabaseReadCopy), so
// the stick is left byte for byte as it was: a read-only connection to a
// WAL-mode database still writes its -shm. For a caller off the GUI
// thread that does not hold a writer. Throws when the database cannot be
// read.
std::vector<std::pair<int64_t, std::string>> oneLibraryContentPaths(const std::string &pioneerRoot);

// As oneLibraryContentPaths(), with each row's djComment (empty when the
// row has none, or the schema has no such column): the index of the stick
// tells from it whether the catalogs agree on a track's comment.
struct OneLibraryContentRow
{
    int64_t id = 0;
    std::string path;
    std::string comment;
    // Its stars by annotations()' rule: nullopt for none.
    std::optional<int> rating;
    // False for a stored rating that is no number of stars from 0 to 5: the
    // rule above reads it as none, but it is not known to be none (#425).
    bool ratingReadable = true;
    // Its genre as OneLibraryReader reads it (#370): empty for none; empty
    // and not readable for a genre_id no genre row has.
    std::string genre;
    bool genreReadable = true;
};
std::vector<OneLibraryContentRow> oneLibraryContentRows(const std::string &pioneerRoot);

// Every playlist's and folder's path ("Folder/List") in the stick's
// exportLibrary.db, one per row (a path two rows spell is there twice),
// read from a copy as oneLibraryContentPaths() reads, so the stick is left
// byte for byte as it was. Throws when the database cannot be read.
std::vector<std::string> oneLibraryPlaylistPaths(const std::string &pioneerRoot);

class OneLibraryCueWriter
{
public:
    // pioneerRoot: where to find/open exportLibrary.db
    // (pioneerRoot/rekordbox/exportLibrary.db) -- normally the stick's
    // "PIONEER" folder (same argument RekordboxCleanupWriter/
    // RekordboxCueWriter take), but callers may point this at a
    // relocated copy of the database instead (see realStickRoot below).
    //
    // realStickRoot: the stick's actual root directory, used to convert
    // each track's absolute file path into the stick-root-relative form
    // content.path values use, e.g. "/Contents/Artist/Track.mp3".
    // Defaults to pioneerRoot's own parent directory, which is correct
    // whenever pioneerRoot really is the stick's PIONEER folder. Only
    // needs to be passed explicitly when pioneerRoot points somewhere
    // else -- e.g. a fast local scratch copy of exportLibrary.db built to
    // avoid many slow round trips against real removable media -- where
    // pioneerRoot's own parent is no longer the stick at all, but the
    // file paths being looked up still are.
    explicit OneLibraryCueWriter(std::string pioneerRoot, std::optional<std::string> realStickRoot = std::nullopt);

    // True if exportLibrary.db exists for this stick. OneLibrary isn't
    // present on every export (only newer hardware/newer rekordbox
    // exports create it), so callers should skip the write entirely
    // rather than treat a missing file as an error. Also true when it cannot
    // be looked at: opening it then fails, which is the error to report.
    static bool existsFor(const std::string &pioneerRoot);
    static std::string dbPathFor(const std::string &pioneerRoot);

    // Replaces the complete cue set for the track at this (absolute)
    // file path, same "pass the whole set, not a delta" contract as
    // application::CueWriter::writeHotCues(). Looks the track up by
    // content.path (converted from filePath, relative to the stick
    // root); throws if no matching row is found, if the file changed
    // since this writer was constructed (staleness guard, see .cpp),
    // or if the post-commit read-back doesn't match what was written.
    // A read-back that cannot be made at all (locked, unreadable) does
    // NOT throw: the write had already committed, so the method records
    // it in unmadeReadBacks() and returns normally (#161). Callers
    // should treat any exception here as failure of a *secondary*,
    // best-effort write, never roll back a primary export.pdb/m.db
    // write that already succeeded because of it.
    //
    // Writes two places, the analysis file first. A OneLibrary player
    // takes a track's cues from the analysis file its row names
    // (content.analysisDataFilePath), not from the cue table (CDJ-3000X read,
    // OMNIS-DUO write, issue #59), so the file is written through RekordboxCueWriter, the
    // writer DeviceLibrary's cues go through, with its read-back. A file
    // that already holds these cues is left alone. The cue table is then
    // kept in step for whatever else reads it (rekordbox desktop may;
    // unverified), never as the source of truth. A row naming no
    // analysis file on the stick gets the table only, with a warning. A
    // cue before the start of the track, at a time that is not a number,
    // or past what the files hold, is left out of both and the rest
    // written, as rekordbox::writableCues() leaves it out of
    // DeviceLibrary's files; the caller's save log names the track
    // (rekordbox::cuesWithNoPlace()).
    //
    // The analysis files are not exportLibrary.db, so a caller backing
    // up before a save must cover them too: cueFilesForPath() names them,
    // and setBeforeCueFileWrite() lets a save back each one up as it goes.
    // `moved`: the cues of the list that are cues of the analysis file at
    // another place (rekordbox::MovedCue), which keep their stored bytes.
    void writeCuesForPath(const std::string &filePath, const std::vector<domain::CuePoint> &cues,
                          const std::vector<rekordbox::MovedCue> &moved = {});
    // The same write for the content rows `contentIds`: the analysis file
    // they name, once, and their own cue table rows, in one transaction,
    // and no other row of the file. For a caller that knows which rows it
    // means, where the rows of one file name different analysis files
    // (contentIdsSharingFiles(), contentIdsWithAnalysisOf()). The rows
    // must all name the same analysis file (or all none): one list over
    // two rows' different files would put one row's cues over those only
    // the other holds, so such a set throws std::invalid_argument. An id
    // naming no row throws OneLibraryRowMissing. Either before anything
    // is written. An id given twice is written once; an empty list writes
    // nothing.
    void writeCuesForContents(const std::vector<int64_t> &contentIds, const std::vector<domain::CuePoint> &cues,
                              const std::vector<rekordbox::MovedCue> &moved = {});
    // Hot cue pad `pad` alone for those rows, as RekordboxCueWriter::
    // writeHotCuePad() has it (#102): the analysis file's entries, and in the
    // cue table the pad's own row, which keeps its cue_id and so its place
    // in a hot cue bank list. A pad without a row gets one; a cleared pad
    // loses its row and that row's links. No other row is touched. A cue
    // that leaves a bank list is told (droppedBankLinks()).
    void writeHotCuePadForContents(const std::vector<int64_t> &contentIds, int pad,
                                   const std::optional<domain::CuePoint> &cue, bool moves,
                                   const domain::CueLabel &label = {});
    // The pad's cue in another name or colour for those rows, as
    // RekordboxCueWriter::labelHotCuePad() has it. In the cue table the pad's
    // row gets the name, and 0 for a colour index that named the old colour;
    // a table without a row for the pad gets none.
    void labelHotCuePadForContents(const std::vector<int64_t> &contentIds, int pad, const domain::CueLabel &label);
    // Hot cue pad `pad` of those rows where it holds a hot cue and a loop
    // (#516), as RekordboxCueWriter::splitHotCuePad() has it: the analysis
    // file's entries, and in the cue table the loop's row taken to pad
    // `toPad` (its cue_id and bank list links kept), or the row of the one
    // that goes taken away with its links. No other row is touched. Throws,
    // writing nothing, for a table with two hot cues or two loops on the pad,
    // and for a `toPad` it has a row on: the caller asks all of these first
    // (CuePadChange::plan()), so the save leaves the track alone instead.
    void splitHotCuePadForContents(const std::vector<int64_t> &contentIds, int pad,
                                   rekordbox::RekordboxCueWriter::PadSplit split, int toPad = 0);

    // The rows a DeviceLibrary row's cue write to the audio file
    // `filePath` is mirrored into: those whose own analysis files on the
    // stick (cueFilesForContent()) are all among `written`, found by the
    // analysis file each row names and whatever path it stores (Align Cue
    // Points hides a row naming DeviceLibrary's file by that file, so the
    // mirror finds it by the same). `written` is every analysis file that
    // write wrote, absolute under the stick's PIONEER folder, as
    // rekordbox::rekordboxCueFilesFor() names them: the .EXT, and the .DAT
    // when it is on the stick. A row is a candidate when the .EXT or the
    // .DAT it names is among them. One cue list with that row. A row
    // naming no file on the stick is not one of them: what it holds is not
    // known to be wrong. With `ofTheirOwn`, the rows of `filePath` (by its
    // path, in every spelling normalizedPathKey folds) naming files of
    // their own go there: they hold cues of their own. One staleness
    // check for all the rows.
    std::vector<int64_t> contentIdsSharingFiles(const std::string &filePath, const std::vector<std::string> &written,
                                                std::vector<int64_t> *ofTheirOwn = nullptr);
    // The row `contentId` and the other rows of its audio file naming the
    // same analysis file: one cue source, which a change to that row
    // writes as one (writeCuesForContents()). The audio file is the row's
    // own stored path, compared as normalizedPathKey compares paths, the
    // rule Align Cue Points lists such rows by. The rows of that file
    // naming another analysis file go into `namingOther` when given.
    // When there is nothing to look up (a database whose content table has
    // no analysisDataFilePath column, no row, no stored path, no analysis
    // file named) it is the row alone, and `namingOther` empty. Throws
    // OneLibraryRowsUnknown when the lookup itself fails, and throws when
    // the database changed since this writer opened it, as every write
    // does.
    std::vector<int64_t> contentIdsWithAnalysisOf(int64_t contentId, std::vector<int64_t> *namingOther = nullptr);

    // Library Health's #57 repair: removes these cue rows, each named by
    // (content_id, cue_id), with their hotCueBankList_cue links, in one
    // transaction (each pair once), and writes nothing else: every other
    // cue row keeps its colour, comment and bank links, and no analysis
    // file is touched.
    // Checks the file is the one this writer opened once, before writing,
    // and reads back that exactly those rows are gone. Throws
    // OneLibraryRowMissing when a cue_id is no longer that row's.
    void removeCueRows(const std::vector<std::pair<int64_t, int64_t>> &contentAndCueIds);
    // The row's cue table now (readCueTable()), and the cues in the
    // analysis file it names, read as OneLibraryReader reads them: nothing
    // when the row names none, or the file is not read by the rule the
    // check uses (domain::cueListsRead()).
    // Reads only, through the write connection, without the whole-file
    // staleness check: a save asking this per row would read the database
    // once per row. removeCueRows() checks before it writes. cueTableOf()
    // also answers a writer that only looks (lookingAt()), from its copy.
    std::vector<domain::CueTableEntry> cueTableOf(int64_t contentId);
    std::optional<std::vector<domain::CuePoint>> analysisFileCuesOf(int64_t contentId);
    // The audio file path the row stores ("/Contents/..."), as stored;
    // nothing when there is no such row or it stores none. Reads only, as
    // cueTableOf() does: for a save naming a row in what it says.
    std::optional<std::string> storedPathOf(int64_t contentId);
    // The analysis file the row names (content.analysisDataFilePath, from
    // the stick's root), as analysisFileCuesOf() finds it; nothing when it
    // names none. Reads only, as storedPathOf() does, and so also through a
    // writer made by lookingAt().
    std::optional<std::string> analysisPathOf(int64_t contentId);
    // The content rows whose stored analysis path names the analysis file
    // `analyzePath` or one of its siblings, by rekordbox::analysisFileSetKeys()
    // (normalizedPathKey: any letters, the .DAT, .EXT or .2EX, any prefix
    // before the PIONEER folder), whatever
    // audio file they name and whether or not the files are on the stick,
    // oldest first. Reads only, as cueTableOf() does: for a save asking
    // which rows would show an analysis file it is about to write (#176).
    // contentIdsSharingFiles() answers a cue mirror's other question.
    std::vector<int64_t> contentIdsNamingAnalysisSet(const std::string &analyzePath);

    // Every analysis file (.EXT and .DAT, absolute) writeCuesForPath()
    // may write for this file path. Empty when OneLibrary does not list
    // the path or its rows name no analysis file on the stick.
    std::vector<std::string> cueFilesForPath(const std::string &filePath);
    // The same for the one content row `contentId` (writeCuesForContents()).
    std::vector<std::string> cueFilesForContent(int64_t contentId);

    // Called with each analysis file just before writeCuesForPath()
    // writes it, and only when it is about to change, so a save can back
    // it up first. A hook that throws stops the write before that file
    // was written (and puts back any written before it). Empty to turn
    // off.
    void setBeforeCueFileWrite(std::function<void(const std::string &file)> hook);

    // Test hook, run when a read-back's verify connection is asked for:
    // throwing a SqlCipherError from it (e.g. SQLITE_BUSY) forces that
    // read-back's outcome without touching the database file. Empty to
    // turn off.
    void setReadBackHook(std::function<void()> hook) { m_readBackHook = std::move(hook); }

    // "Written, could not be checked" (#161): every post-commit read-back
    // that could not be made is recorded here instead of thrown, because
    // the write had already committed when the read-back ran. The
    // messages say why the read-back could not be made. A read-back that
    // ran and found the wrong rows still throws std::runtime_error.
    const std::vector<std::string> &unmadeReadBacks() const { return m_unmadeReadBacks; }
    // Called with each unmade read-back's message as it happens, so a save
    // can collect them while a change applies and say so in its summary
    // once apply() has returned (the writer returns normally either way).
    void setUnmadeReadBackHandler(std::function<void(const std::string &detail)> handler)
    {
        m_unmadeReadBackHandler = std::move(handler);
    }

    // A cue write keeps the cue_id of every cue it writes over in place,
    // and so the hot cue bank lists holding it (#452). A cue that goes
    // while a bank list holds it takes its links along, and that is said:
    // recorded here, one line per cue naming it ("pad B at 1:07.751"; on
    // std::cerr with its content_id and how many links), once the write
    // committed.
    const std::vector<std::string> &droppedBankLinks() const { return m_droppedBankLinks; }
    // Called with each as it happens, so a save can say so in its summary.
    void setBankLinkDroppedHandler(std::function<void(const std::string &detail)> handler)
    {
        m_bankLinkDroppedHandler = std::move(handler);
    }

    // The analysis files' cue names, as RekordboxCueWriter::
    // setWritesCueNames() says; the cue table always takes the names.
    void setWritesCueNames(bool on) { m_writesCueNames = on; }
    bool writesCueNames() const { return m_writesCueNames; }
    // As RekordboxCueWriter::setGivesLostNamesBack().
    void setGivesLostNamesBack(bool on) { m_givesLostNamesBack = on; }
    // As RekordboxCueWriter::setNamesNewCues().
    void setNamesNewCues(bool on) { m_namesNewCues = on; }
    // On: a cue the table has keeps the name it has there, as
    // domain::keptCueName() says, and one of the analysis files too
    // (RekordboxCueWriter::setKeepsTypedNames()). For a sync (#549).
    void setKeepsTypedNames(bool on) { m_keepsTypedNames = on; }

    // Removes a track's row entirely, along with its dependent cue/
    // playlist-membership rows, for cleanup call sites that just
    // deleted this file (and its row) from the primary catalog
    // (rekordbox/Engine) and need to remove the now-orphaned OneLibrary
    // row too, rather than leave it pointing at a file that no longer
    // exists. No FK/cascade enforcement exists in this schema (see
    // docs/onelibrary-format.md), so dependents are deleted explicitly,
    // in dependency order, inside one transaction. Same contract as
    // writeCuesForPath(): looks the track up by content.path (converted
    // from filePath), throws if no matching row is found, if the file
    // changed since this writer was constructed (staleness guard), or if
    // the post-commit read-back doesn't show the row actually gone.
    // Same "secondary, best-effort write" caution applies to callers.
    //
    // Deliberately does NOT reassign playlist membership to any other
    // row -- there's no replacement in scope here (a genuinely orphaned
    // row, see removeTrackByPathReplacingWith() below for the case where
    // there is one). Callers that DO have a survivor to reassign to must
    // use that instead: using this method there would silently drop the
    // doomed row's playlist membership instead of preserving it, exactly
    // the failure application::LibraryCleanupWriter::
    // removeTrackReplacingWith()'s own contract exists to prevent for
    // every other format's writer -- confirmed as a real, already-shipped
    // bug in this codebase's own OneLibrary-mirror call sites before this
    // second method was added to fix it.
    void removeTrackByPath(const std::string &filePath);
    // The same removal for these content rows, as a caller that chose them
    // itself (contentPaths()) names them; an id with no row is skipped.
    void removeTracksByContentIds(const std::vector<int64_t> &contentIds);

    // Same removal as removeTrackByPath(), except the doomed row's
    // playlist memberships are reassigned to survivorFilePath's row
    // first, not dropped -- for callers that have a real survivor in
    // scope (a duplicate-consolidation cleanup, not a genuine orphan).
    // Matches PdbRowWriter::reassignPlaylistMemberships()'s own
    // dedup rule exactly: if the survivor is already in a playlist the
    // doomed row was also in, that membership is just dropped (not
    // duplicated) rather than inserting a second row for the same
    // (playlist, survivor) pair.
    // Rows found only under another spelling of the doomed path
    // (contentIdsMatching) are taken only while the file they name is not
    // there, or is the doomed file itself (exFAT ignores letter case).
    // Otherwise OneLibraryRowMissing: the row is another file's.
    void removeTrackByPathReplacingWith(const std::string &doomedFilePath, const std::string &survivorFilePath);
    // The row `doomedContentId` alone, its playlists moved to a row of
    // survivorFilePath.
    void removeTrackByIdReplacingWithFile(int64_t doomedContentId, const std::string &survivorFilePath);

    // Whether a removal of the copy at `removedFilePath` (or of the row
    // `removedContentId`) onto the copy at `keptFilePath` can be done in
    // this catalog, asked before anything of a save's change is written
    // (#444): the same answer removeTrackByPathReplacingWith() and
    // removeTrackByIdReplacingWithFile() act on, without writing.
    // - NoWork: nothing to remove here (the removed copy is not listed, or
    //   only as another file's row, or both copies are one row).
    // - Fine: the row the kept copy has leads to its file.
    // - NotListed: the kept copy has no row at all.
    // - RowOfAnotherFile: the kept copy is listed only under a path that
    //   is not its file (#439). Not when neither that path nor any copy's
    //   file is on the stick and the two paths fold to one key: with every
    //   file gone there is no other file it could be, so that is Fine.
    // - TwoSpellings: rows list the kept copy under two spellings, and
    //   the writer does not pick one.
    // - CannotTell: the catalog or a file could not be read.
    // Reads only, without the staleness check, as cueTableOf() does:
    // through the write connection in a save, which sees what the save
    // wrote before, through a read-only one to a copy of the database in
    // a writer made by lookingAt().
    using KeptRowInPlus = onelibrary::KeptRowInPlus;
    KeptRowInPlus keptRowFor(const std::string &removedFilePath, const std::string &keptFilePath);
    KeptRowInPlus keptRowForId(int64_t removedContentId, const std::string &keptFilePath);
    // Whether the content row exists, asked as keptRowFor() asks: for a
    // removal by row id, which has no path to ask about (#444).
    bool hasContentRow(int64_t contentId);

    // A writer that only asks keptRowFor() and keptRowForId(), for a scan
    // (#444): it reads a copy of the stick's exportLibrary.db and its -wal
    // (oneLibraryDatabaseRead()) through a read-only connection, so the
    // stick is left byte for byte as it was, also while a backup holds it.
    // The files the rows name are looked at on the stick itself. Every
    // method that writes throws. Throws when the copy cannot be made.
    static std::unique_ptr<OneLibraryCueWriter> lookingAt(const std::string &pioneerRoot);

    // How the methods below find the rows of a file path: the rows spelled
    // exactly so; with none, those in one other spelling of the path (letter
    // case, how an accent is stored), and only while the stick says they are
    // that file's (paths::isRowOfFile()). Two files can share a path but for
    // the accent's form, and the other one's row is not this one's (#473):
    // then, and where the stick cannot tell, OneLibrary does not list the
    // file. A row whose file is missing is still found. A removal that names
    // a replacement asks more of the rows (removeTrackByPathReplacingWith()).

    // True if a content row lists this (absolute) file path. For a caller
    // whose row may already have gone earlier in the same save -- a
    // rekordbox repair mirrors its row removal here -- and that must tell
    // "already done" from "never there" before removing it.
    bool hasTrackAtPath(const std::string &filePath);
    // What row `contentId` names now, against the file path a scan read
    // from it (empty for a row with no path). For a removal by id: by path
    // it can reach another file's row, spelled almost the same.
    enum class ScannedRow { AsScanned, Changed, Gone };
    ScannedRow scannedRow(int64_t contentId, const std::string &scannedFilePath);
    // Every content row's id and path, as exportLibrary.db spells it
    // ("/Contents/..."), read through this writer's connection: for a
    // caller matching paths by its own rule. See oneLibraryContentPaths()
    // for the same read without a writer.
    std::vector<std::pair<int64_t, std::string>> contentPaths();

    // The same removal for one content row, named by id. What a caller
    // holding row ids (Clean Up, whose plan was read from this database)
    // must use: a path can name more than one row, so resolving an id
    // back through its path picks whichever row SQLite returns first.
    void removeTrackByIdReplacingWith(int64_t doomedContentId, int64_t survivorContentId);

    // Writes the two authored fields that are not cues: the rating in
    // stars (0 to 5, the scale domain::Track uses) and the DJ's own
    // comment. Either may be absent, and an absent one is left alone
    // rather than cleared.
    //
    // Unlike export.pdb, which keeps a comment in a fixed byte span it
    // cannot grow, this is a plain SQL column: any comment fits. See
    // docs/metadata-backup-plan.md for the per-format table that falls
    // out of that difference.
    void writeAnnotationForPath(const std::string &filePath, const std::optional<int> &stars,
                                 const std::optional<std::string> &comment);

    // Every content row listing `filePath` given the genre `genre` (#370):
    // content.genre_id set to the genre row spelled exactly so, made where
    // there is none as addTrack() makes one; an empty genre is NULL, as
    // addTrack() stores none. A genre row no track names any more stays.
    // In one transaction, read back before it is trusted. Throws
    // std::invalid_argument for a genre that is not storable text,
    // OneLibraryRowMissing when no row lists the file, and on any other
    // failure.
    void writeGenreForPath(const std::string &filePath, const std::string &genre);

    // Every content row's rating and comment as they are now, by
    // content_id, read as OneLibraryReader reads them into domain::Track
    // (1 to 5 stars, nothing otherwise; djComment, empty for NULL).
    std::map<int64_t, domain::TrackAnnotation> annotations();

    // The rating alone, written only while the file's rows are as `asRead`
    // says an earlier read found them (#440), compared inside the
    // transaction that writes, so nothing can come between the look and
    // the write. Written: every row took `stars`, read back. NotListed: no
    // row lists the file now, nor did one then; nothing written.
    // RowsChanged: other rows list the file than then. Changed: the same
    // rows, and a row's rating is another (0 stars and NULL are the same
    // rating, oneLibraryStars()). Unreadable: a rating that is not a whole
    // number, now or then, rows in two other spellings, or a read that
    // failed. Only Written writes anything. `found`, when given, gets the
    // rows as this read found them, for the caller to name the rating
    // there now. Throws when the write itself fails, as
    // writeAnnotationForPath() does.
    enum class RatingSinceRead { Written, NotListed, RowsChanged, Changed, Unreadable };
    RatingSinceRead writeRatingForPathIfAsRead(const std::string &filePath, int stars,
                                               const OneLibraryRatingsAsRead &asRead,
                                               OneLibraryRatingsAsRead *found = nullptr);

    // Sets a content row's play count (djPlayCount). Clean Up's survivor
    // gets its duplicate copies' counts added up. Read back before it is
    // trusted, like the annotation above.
    void writePlayCountForPath(const std::string &filePath, int playCount);

    // Every content row listing `filePath` given the tempo of a new
    // analysis of its audio (Browse's Analyse again): bpmx100 always, and
    // `keyWhereNone` as key_id only on a row that names no key (NULL or 0),
    // the key row spelled exactly so, made where there is none as
    // addTrack() makes one. A key a row has is never replaced. In one
    // transaction, read back before it is trusted, like the play count
    // above. Throws std::invalid_argument for a tempo outside 0 to 1000 or
    // a key that is not storable text, OneLibraryRowMissing when no row
    // lists the file, and on any other failure. Returns how many rows were
    // written; `keysWritten` (may be null) how many of them took the key.
    int setTempoAndKeyForPath(const std::string &filePath, double bpm, const std::string &keyWhereNone,
                              int *keysWritten = nullptr);

    // Clean Up's kept copy taking what export.pdb's kept row ends up with
    // (#464), into the content row `contentId`: the tempo (bpmx100), the key
    // (key_id, its row found or made as addTrack() does) and the cover
    // (image_id; `imagePath` absolute) each only where that column is NULL
    // or 0 at the moment of writing, so a value a DJ set stays; the play
    // count raised to `playCount` where it holds less, never lowered. Left
    // out, and named in `leftOut`, never thrown: a tempo outside 0 to 1000
    // or a key that is not storable text (a damaged export.pdb row), a
    // cover not on this stick, a key or image table with other columns
    // than this build knows. `written` names the columns written. A
    // column the content table lacks is skipped. One transaction, read
    // back. Throws OneLibraryRowMissing when there is no such row.
    struct FilledGaps
    {
        std::vector<std::string> written;
        std::vector<std::string> leftOut;
    };
    FilledGaps fillGapsForContent(int64_t contentId, double bpm, const std::string &key, const std::string &imagePath,
                                  std::optional<int> playCount);

    // Every content row listing `filePath`, its tempo (bpmx100) and key
    // (key_id) exactly as stored, nullopt for NULL, and the name of the
    // key row its key_id names (nullopt for NULL, 0, or an id the key
    // table does not hold): what Analyse again keeps before it gives the
    // rows a new tempo. Empty when no row lists the file.
    struct ContentTempoAndKey
    {
        int64_t contentId = 0;
        std::optional<int64_t> bpmx100;
        std::optional<int64_t> keyId;
        std::optional<std::string> keyName;
    };
    std::vector<ContentTempoAndKey> tempoAndKeyIdsForPath(const std::string &filePath);
    // A kept tempo and key put back (Restore original analysis): bpmx100
    // as kept (nullopt for NULL); the key left as the row has it, put back
    // as no key (`rawKeyId` NULL or 0, nothing else), or put back by its
    // name, through the key row spelled exactly so, made where there is
    // none. Never by a kept id: after a new export the same id can name
    // another key.
    struct TempoAndKeyPutBack
    {
        enum class Key { Leave, Raw, Named };
        std::optional<int64_t> bpmx100;
        Key key = Key::Leave;
        std::optional<int64_t> rawKeyId;
        std::string keyName;
    };
    // Throws what putBackTempoAndKey() would refuse `values` for (a raw id
    // other than NULL or 0, a name that is empty or not storable text, a
    // key table this build does not know), writing nothing.
    void checkTempoAndKeyPutBack(const TempoAndKeyPutBack &values);
    // The same values on every row of `contentIds`, in one transaction,
    // read back before it is trusted. A row that is not there any more is
    // left out and not counted. Returns how many rows were written.
    int putBackTempoAndKey(const std::vector<int64_t> &contentIds, const TempoAndKeyPutBack &values);

    // Points every content row listing `filePath` at `newFilePath`
    // instead (content.path, converted the way every path here is, and
    // content.fileName, which the reader shows as the file's name), for
    // a file that moved on the stick (#103). Both absolute, on the stick.
    // Throws OneLibraryRowMissing when no row lists the file, and on any
    // failure; read back before it is trusted, like the annotation above.
    // Returns how many rows were pointed.
    int setTrackPath(const std::string &filePath, const std::string &newFilePath);
    // The content rows of `filePath` (absolute, on the stick) that name
    // `analyzePath`, as setAnalysisPathOfTrack() would point them: for a
    // look before anything is written. None for a database without the
    // column, or where no row lists the file.
    std::vector<int64_t> rowsOfTrackNamingAnalysis(const std::string &filePath, const std::string &analyzePath);
    // The analysis files the content rows of `filePath` (absolute, on the
    // stick) name now, as this writer has them. None where rowsOf... has
    // none.
    std::vector<std::string> analysisFilesOfTrack(const std::string &filePath);
    // Points the content rows of `filePath` (absolute, on the stick) that
    // name `analyzePath` at `newAnalyzePath` instead (#551): the track's
    // analysis moved to the folder its path gives. Compared by
    // application::normalizedPathKey(). Other rows of the file, naming
    // other analysis files, are left alone. One transaction, read back
    // before it is trusted. Returns how many rows were pointed: none for a
    // database without the column, or where no such row is there. Their
    // content ids go into `pointedIds`, given one.
    int setAnalysisPathOfTrack(const std::string &filePath, const std::string &analyzePath,
                               const std::string &newAnalyzePath, std::vector<int64_t> *pointedIds = nullptr);

    // One track to add to the library (the track import): a file that
    // is on the stick already and that no content row names.
    struct NewTrack
    {
        // The audio file on the stick, as every other method here takes a
        // file. Its extension decides the row's fileType.
        std::string filePath;
        // Never empty: rekordbox itself titles an untagged file by its
        // name, and so must the caller.
        std::string title;
        // Each empty where the file says nothing; the row then names no
        // lookup row for it. `key` goes in as it is spelled (rekordbox's
        // own key table holds "Bm" beside "5A").
        std::string artist;
        std::string album;
        std::string albumArtist;
        std::string genre;
        std::string label;
        std::string remixer;
        std::string composer;
        std::string key;
        std::string comment;
        // As the row stores them, from the stick's root with a leading
        // '/': "/PIONEER/USBANLZ/P01E/00009ECC/ANLZ0000.DAT" and
        // "/PIONEER/Artwork/00001/b7.jpg". Empty: the track has none.
        std::string analysisDataFilePath;
        std::string imagePath;
        double bpm = 0.0;
        int lengthSeconds = 0;
        int trackNumber = 0;
        int discNumber = 0;
        int year = 0;
        // kbit/s as rekordbox writes it: 0 for FLAC.
        int bitrate = 0;
        int bitDepth = 0;
        int sampleRateHz = 0;
        std::uint64_t fileSizeBytes = 0;
        // The day of the import, "YYYY-MM-DD": dateCreated and dateAdded.
        std::string date;
    };

    // Adds one content row for `track` and returns its content_id: one
    // above the highest id anything in the database names, the tables
    // that point into content included, so a removed track's history, My
    // Tags or leftover playlist rows are never inherited. In one
    // transaction:
    //   - the artist, album, genre, label, key and image rows the track
    //     names are looked up by their exact spelling and made where
    //     missing. An album is the pair of its name and its album artist,
    //     and has no artist when the file names no album artist: the T73
    //     export's files have no such tag and rekordbox gave their albums
    //     none, so an album rekordbox filed under an artist is not the
    //     album of a file that names none;
    //   - the content row, every column named. What rekordbox fills from
    //     its own collection and an imported file has no truth for is
    //     written as "none": masterDbId, masterContentId and contentLink
    //     0, the three update counters NULL (as on rekordbox's own rows
    //     that were never analysed), analysedBits 0 for a row without an
    //     analysis file and 41 for one with, which is what rekordbox's
    //     rows with an analysis file and NULL counters hold;
    //   - property.numberOfContents goes up by one.
    // Then everything bound is read back through the verify connection;
    // a row that is not as written is removed again before the throw,
    // with the lookup rows this call made.
    //
    // Refused with std::invalid_argument, nothing written: an empty
    // title; a text that is not UTF-8 or ends in a blank
    // (domain::isStorableText); a date that is not a day as YYYY-MM-DD; a
    // tempo outside 0 to 1000, a negative number, a size past what the
    // column holds; a file type rekordbox has no number for here (mp3,
    // m4a, flac, wav, aif, aiff are known); a file that is not there or not on this stick; a
    // file some content row already names, compared as the stick's
    // filesystem compares names; an analysis file another row already
    // names; an analysis or image path not under /PIONEER/.
    // Refused with std::runtime_error: a content, artist, album, genre,
    // label, key or image table with other columns than rekordbox
    // 7.2.18's (a newer schema is not guessed at), or a property table
    // that is not one row with a track count.
    int64_t addTrack(const NewTrack &track);

    // The id addTrack() gives the next image row it makes, for a caller
    // that names the cover's file after it ("bN.jpg",
    // rekordbox::PdbRowWriter::artworkPathFor).
    int64_t nextImageId();

    // Whether some content row names `analysisFile`
    // ("/PIONEER/USBANLZ/.../ANLZ0000.DAT"), compared as the stick's
    // filesystem compares names: addTrack() refuses a second row for it.
    bool namesAnalysisFile(const std::string &analysisFile);

    // Why addTrack() would refuse `track` for what it is, whatever the
    // stick and the library hold (its texts, numbers, date, file type and
    // /PIONEER/ paths); empty when it would not. For a caller that has to
    // know before it copies a file.
    static std::string newTrackRefusal(const NewTrack &track);

    // A playlist's membership, by the playlist's full path ("Folder/List",
    // as the reader spells it) and the file's path. Add appends the file
    // at the end of the playlist (sequenceNo one past the last) unless it
    // is already a member; remove takes every row of that file out of
    // that playlist and numbers the rest from 1 again, as rekordbox does
    // (#62's reference export). Both verify on a fresh connection, and throw when
    // the playlist does not exist or no content row lists the file.
    // Return whether anything changed.
    bool addToPlaylist(const std::string &playlistPath, const std::string &filePath);
    // The same add, to the playlist with this id (playlistTree()), for a
    // caller that found it by its titles: a title may hold a "/", so a
    // spelled path can name two nodes (#347). Throws when the id is no
    // playlist or a folder.
    bool addToPlaylistById(int64_t playlistId, const std::string &filePath);
    bool removeFromPlaylist(const std::string &playlistPath, const std::string &filePath);
    // The same removal, from the playlist with this id (playlistTree()):
    // for a caller that found it by its row, which a same-named sibling
    // cannot make ambiguous (#392). Throws when the id is no playlist.
    bool removeFromPlaylistById(int64_t playlistId, const std::string &filePath);
    // The tracks an older build listed against the folder at
    // `folderPath`, which a folder cannot hold (#361), moved in their
    // order to the end of the playlist `playlistId`; those whose file is
    // in `dropFilePaths`, and those it already holds, only taken off the
    // folder. In one transaction, read back. How many were moved and how
    // many of `dropFilePaths` were dropped; {0, 0} when the path is no
    // folder or it holds none.
    // Throws when the path names two nodes or `playlistId` is a folder.
    std::pair<int, int> moveFolderTracksTo(const std::string &folderPath, int64_t playlistId,
                                           const std::vector<std::string> &dropFilePaths);

    // The playlist tree (#62), as the playlist table holds it: every
    // playlist and folder with its parent (0: top level) and its place
    // in that level (sequenceNo, from 0).
    struct PlaylistNode
    {
        int64_t id = 0;
        int64_t parentId = 0;
        int64_t sequenceNo = 0;
        bool isFolder = false;
        std::string name;
    };
    std::vector<PlaylistNode> playlistTree();
    // How many playlists or folders spell `path`: only exactly one can be
    // edited by path (two may share a name, or a name hold a "/").
    int playlistCountAtPath(const std::string &path);
    // A playlist's rows in its order, as (content_id, sequenceNo); throws
    // when there is no such playlist.
    std::vector<std::pair<int64_t, int64_t>> playlistContent(const std::string &playlistPath);
    // The same, by the playlist's id (none for an id without rows).
    std::vector<std::pair<int64_t, int64_t>> playlistContentById(int64_t playlistId);
    // playlist_content rows whose playlist does not exist: what deleting a
    // playlist must never leave behind.
    int64_t playlistContentRowsWithoutPlaylist();
    // Whether any playlist holds a content row for the file. False when no
    // row lists the file.
    bool isInAnyPlaylist(const std::string &filePath);
    // Whether any playlist holds one of these content rows.
    bool isAnyInPlaylist(const std::vector<int64_t> &contentIds);

    // Creates a playlist (or folder) named `name` in the folder at
    // parentPath ("" for the top level), at `position` in that level
    // (default: last), the rest of the level renumbered from 0 as
    // rekordbox does (#62's reference export). Its id is one above the
    // highest. Throws std::invalid_argument when the parent is not a
    // folder or the level already has that name (playlists are matched
    // by path across the libraries). Verified on a fresh connection.
    // Returns the new playlist_id.
    int64_t createPlaylist(const std::string &parentPath, const std::string &name, bool isFolder,
                           std::optional<size_t> position = std::nullopt);
    // The same in the folder with this id (0: the top level), for a caller
    // that found it by its titles (#347). The title may hold a "/": it is
    // a legal character in a name, and the row keeps it as it is. Throws
    // std::invalid_argument for an empty title, a parent that is no
    // folder, or a title its level already has.
    int64_t createPlaylistUnder(int64_t parentId, const std::string &title, bool isFolder,
                                std::optional<size_t> position = std::nullopt);
    // The same for a caller that names the new playlist by its titles
    // (#324): the folders it goes in from the top down, its own title
    // last, which may hold a "/". Each folder is found by its parent and
    // its title, never by a spelled path; a level with two nodes of that
    // title is refused rather than guessed (std::invalid_argument), as are
    // a missing folder and the reasons createPlaylistUnder refuses.
    int64_t createPlaylist(const domain::PlaylistPath &path, bool isFolder,
                           std::optional<size_t> position = std::nullopt);
    // Deletes the playlist or folder at `path` with everything under it
    // and every playlist_content row of those playlists; the level closes
    // up. Tracks stay: rekordbox also deletes tracks no other playlist
    // holds when a playlist is deleted on a device, and Seabass does not.
    // Returns how many playlists and folders went (0 when there is none).
    size_t deletePlaylist(const std::string &path);
    // Renames the playlist or folder at `path` (its last segment; a
    // folder's children follow it): the playlist row's name, the one
    // column that carries it, the rest of the row and the level as they
    // were. Throws std::invalid_argument for a name that is empty or holds
    // a '/', or that its level already has, and std::runtime_error when
    // there is no such playlist or more than one node spells `path` (the
    // message names each; neither is renamed). Verified on a fresh
    // connection. Returns false when the name is that already.
    bool renamePlaylist(const std::string &path, const std::string &name);
    // The same for the playlist or folder these titles name (#324): it
    // is found level by level by its titles, never by a spelled path, so
    // the new name may hold a "/". Throws std::invalid_argument for an
    // empty name, a name its level already has, or a level where two
    // nodes hold the title asked for (refused, never guessed), and
    // std::runtime_error when there is no such playlist.
    bool renamePlaylist(const domain::PlaylistPath &path, const std::string &name);
    // The same for the playlist or folder of this id: where its titles
    // may not name one node (a second playlist of that name beside it).
    // Throws as the others; std::runtime_error when there is no such row.
    bool renamePlaylistById(int64_t id, const std::string &name);
    // Moves the playlist or folder `id` (with everything under it) into
    // the folder newParentId (0: the top level), before the node beforeId
    // there, or last. The same parent is a reorder. One transaction sets
    // playlist_id_parent and numbers each level touched from 0 in its new
    // order; the playlist's rows in playlist_content (keyed by its id)
    // stay as they are. Throws std::invalid_argument, changing nothing,
    // for an id that is not there, a parent that is no folder, is the
    // node or lies under it, a name the new level already has, or a
    // beforeId not in the new level. Verified on a fresh connection.
    // Returns false when it is there already.
    bool movePlaylistUnder(int64_t id, int64_t newParentId, std::optional<int64_t> beforeId = std::nullopt);
    // Puts the children of the folder parentId (0: the top level) into
    // the order of ids, which must be exactly the ids of that level, each
    // once (std::invalid_argument otherwise, nothing changed). One
    // transaction numbers the level's sequenceNo from 0 in that order;
    // parents, names and playlist_content stay. Verified on a fresh
    // connection. Returns false, writing nothing, when the order is that
    // already.
    bool reorderPlaylistLevel(int64_t parentId, const std::vector<int64_t> &ids);
    // Puts the playlist's rows in the order of filePaths, which must be
    // exactly the files it holds; sequenceNo from 1. Returns false when
    // the order is already that.
    bool reorderPlaylist(const std::string &playlistPath, const std::vector<std::string> &filePaths);
    // The same by content row, for a file listed under more than one row:
    // contentIds must be exactly the playlist's rows, each as often as
    // now. What a move within a playlist writes (Browse).
    bool reorderPlaylistContent(const std::string &playlistPath, const std::vector<int64_t> &contentIds);
    // Every content row listing the file, oldest first (the ids
    // playlistContent names); throws OneLibraryRowMissing when none does.
    std::vector<int64_t> contentIdsForFile(const std::string &filePath);
    // The same as the other two libraries' lookups answer it
    // (PdbRowWriter::trackIdsForFile()): empty when no row is certainly the
    // file's, with `ask` saying whether one may be. Still throws
    // OneLibraryRowInTwoSpellings for rows in two other spellings of the
    // one file.
    //
    // An edit asks this of every file, also of one with a row of its own
    // spelling, so the rows' keys are kept while this writer adds no row,
    // takes none out and moves none: a key costs tens of microseconds, and
    // SQLite cannot look for one with an accent.
    std::vector<int64_t> contentIdsForFile(const std::string &filePath, paths::AskWhoseRow &ask);

    // Fills in a Clean Up survivor's missing bpm/key/artwork from
    // another copy in its duplicate group (see domain::
    // DuplicateCleanupPlan). Copies the donor row's own already-valid
    // bpmx100/key_id/image_id column values directly onto the target
    // row -- key_id/image_id are references into the key/image tables,
    // so this reuses whichever row the donor already points at rather
    // than re-deriving a lookup from a parsed key string or artwork
    // file path. Each of copyBpm/copyKey/copyArtwork independently
    // opts that one field in; throws if either path has no matching
    // content row, or if the file changed since this writer was
    // constructed (same staleness guard as writeCuesForPath()).

    void propagateMissingFieldsForPath(const std::string &donorFilePath, const std::string &targetFilePath,
                                        bool copyBpm, bool copyKey, bool copyArtwork);

    // Folds the write-ahead log back into exportLibrary.db and closes the
    // connections, so the library a save leaves behind is one file.
    //
    // exportLibrary.db runs in WAL mode, and until this existed nothing
    // here ever checkpointed: the rows reached the database only because
    // SQLite folds the log when the last connection closes. That is
    // SQLite's guarantee, not ours, and it is one a future writer that
    // holds a connection open past the save would quietly withdraw --
    // leaving committed cues in a sidecar that every reader of the
    // database alone cannot see, with no error anywhere.
    //
    // A no-op when this writer never opened anything.
    // Throws OneLibraryLogNotFolded when the library is not one file
    // afterwards -- on any save, cancelled or not. Never an error type: the
    // rows are committed, and a save reported as unapplied gets applied
    // twice.
    void finishWriting();

    // Another program wrote exportLibrary.db while the save waited (#514):
    // from now on no connection of this writer checkpoints, not as it closes
    // nor in finishWriting(), so this writer's log is not played into what
    // that program wrote, whether the writer is finished or destroyed. The
    // log stays beside the database, and the save says so. Set on the open
    // connections at once, and on any opened later. False when it did not
    // take on one of them: that one may still checkpoint as it closes.
    bool leaveLogAlone();

    // Whether this writer opened its write connection -- i.e. wrote, or was
    // about to. A save that only created the writer to ask existsFor() or
    // hasTrackAtPath() has nothing of its own in the log.
    bool hasWritten() const { return m_writeDb != nullptr; }

    // The exportLibrary.db this writer opens: dbPathFor() of the root it
    // was made with, so a scratch copy's when it was pointed at one.
    const std::string &dbPath() const { return m_dbPath; }

    // For a database that was just put back from a backup together with
    // its -wal: open, checkpoint, close, and say how many bytes of log are
    // still beside it (0 when it is one file again). A rolled-back save
    // destroys its writers before restoring files, so nothing else folds
    // the log the restore brought back.
    // nullopt when it cannot tell (the database is gone, or the log cannot
    // be measured); 0 when the database is one file again; otherwise the
    // bytes still in the log. Collapsing all three to 0 made "nothing left"
    // and "could not look" indistinguishable to the caller that logs it.
    static std::optional<std::uint64_t> foldLogOf(const std::string &dbPath);

private:
    // Throws OneLibrarySurvivorMissing when the row taken for the copy being
    // kept is spelled otherwise and does not name that copy's file
    // (keptRowOf() says anything but Fine).
    void refuseKeptRowOfNoFile(int64_t survivorId, const std::string &contentPath, const std::string &filePath,
                               const std::string &removedFilePath);
    // keptRowFor()'s answer for the kept copy's row `survivorId`, found at
    // `contentPath` (the kept file's path in the catalog's form);
    // `removedFilePath` is the removed copy's file, absolute, or empty
    // when it is not known.
    KeptRowInPlus keptRowOf(int64_t survivorId, const std::string &contentPath, const std::string &keptFilePath,
                            const std::string &removedFilePath);
    // The row `removedId`'s file is another file than `removedFilePath`
    // (removeTrackByPathReplacingWith()'s look at a row found under
    // another spelling).
    bool removedRowIsAnotherFile(int64_t removedId, const std::string &removedContentPath,
                                 const std::string &removedFilePath);
    // Every content row of the file at `contentPath`, oldest first. Throws
    // OneLibraryRowInTwoSpellings, or OneLibraryRowMissing for none.
    std::vector<int64_t> contentIdsOfFile(SqlCipherDb &db, const std::string &contentPath);
    // addToPlaylist's append to the playlist of this id, without asking
    // what kind of node it is: the path form keeps writing where it always
    // has, addToPlaylistById refuses a folder first.
    bool appendToPlaylist(int64_t playlistId, const std::string &filePath);
    // removeFromPlaylist()'s write, `playlistPath` naming the playlist in
    // what it throws.
    bool takeFromPlaylist(int64_t playlistId, const std::string &contentPath, const std::string &filePath,
                          const std::string &playlistPath);
    // Both renamePlaylist forms once they have found the row: `shown`
    // names it in a message.
    bool renamePlaylistRow(int64_t id, const std::string &name, const std::string &shown);

    // The two connections this writer works through, opened on first use
    // and then kept.
    //
    // Every method used to open its own read-write connection and then a
    // second, read-only one to verify the commit, so each call paid two
    // SQLCipher key derivations. That derivation, not the disk, is what
    // makes a OneLibrary write cost 235 ms against a stick, and it is the
    // single largest per-item cost in a save (see
    // docs/write-path-performance.md).
    //
    // The verification keeps its own separate connection rather than
    // re-reading through the one that just wrote. Reading the committed
    // result back through a different connection is the property that
    // check exists for; what it does not need is a fresh key derivation
    // every time to do it.
    //
    // Safe to hold across calls because every method checks the staleness
    // guard first and throws if the file changed underneath, so a held
    // connection is never used against a database this writer no longer
    // recognises. They close with the writer, which a save owns for its
    // own duration.
    SqlCipherDb &writeConnection();
    SqlCipherDb &verifyConnection();
    // What the kept-row questions read through: the read-only connection
    // to the copy in a writer made by lookingAt(), the write connection
    // otherwise.
    SqlCipherDb &askConnection();
    struct LookOnly {};
    OneLibraryCueWriter(LookOnly, std::string pioneerRoot);
    // The verify connection for a read-back after a committed write. Only
    // a SQLite error that means the check could not be made -- BUSY,
    // LOCKED, CANTOPEN, IOERR (and their extended codes) -- becomes a
    // OneLibraryReadBackNotMade, because the write had already committed
    // and this is "written, could not be checked", not a failed write.
    // Any other SQLite error (CORRUPT, NOTADB, ...) right after our own
    // write means the database is damaged: a failed check, thrown on as
    // the SqlCipherError, so the existing rollback path runs.
    SqlCipherDb &readBackConnection();

    // Runs a post-commit read-back section, wrapped around every one of
    // them. Returns whether the read-back was made: when it could not be
    // (OneLibraryReadBackNotMade from readBackConnection()/the
    // ReadBackStatement helper), the outcome is recorded -- the write had
    // already committed, so this is "written, could not be checked"
    // (#161), not a failed write -- and false is returned for the rest of
    // the read-back to be skipped and the method to carry on and return
    // normally, instead of an exception cutting a change mid-apply
    // short. The caller refreshes the staleness baseline after this call
    // whichever way it went: the write committed either way, and a
    // baseline left behind would make the next write on this writer
    // refuse itself, taking this committed write for an outside change.
    // A read-back that ran and found the wrong rows still throws
    // std::runtime_error out of `readBack`, untouched.
    template <typename F>
    bool runReadBack(F &&readBack)
    {
        try {
            readBack();
            return true;
        } catch (const OneLibraryReadBackNotMade &e) {
            noteUnmadeReadBack(e.what());
            return false;
        }
    }
    void noteUnmadeReadBack(const std::string &detail);
    void noteBankLinkDropped(const std::string &detail);

    // `contentIds` once each, for a write of one cue list over them: throws
    // unless they are there and name one analysis file. `what` names them
    // in a warning.
    std::vector<int64_t> rowsOfOneAnalysis(SqlCipherDb &db, const std::vector<int64_t> &contentIds, std::string &what);
    // The analysis files the rows name, each through `writeFile`, then the
    // cue table: whole or not at all.
    using WriteCueFile = std::function<void(rekordbox::RekordboxCueWriter &writer, const std::string &analysisFile,
                                            const rekordbox::RekordboxCueWriter::BeforeWrite &beforeWrite)>;
    void writeFilesThenTable(SqlCipherDb &db, const std::string &what, const std::vector<int64_t> &contentIds,
                             const WriteCueFile &writeFile, const std::function<void()> &writeTable);
    // One pad of the cue table (writeHotCuePadForContents()).
    void writePadRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds, int pad,
                      const std::optional<domain::CuePoint> &cue, bool moves, const domain::CueLabel &label);
    // The same (labelHotCuePadForContents()).
    void labelPadRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds, int pad, const domain::CueLabel &label);
    // The same (splitHotCuePadForContents()).
    void splitPadRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds, int pad,
                      rekordbox::RekordboxCueWriter::PadSplit split, int toPad);
    // writeCuesForPath() and writeCuesForContents(): a whole list.
    void writeCuesForRows(SqlCipherDb &db, const std::string &what, const std::vector<int64_t> &contentIds,
                          const std::vector<domain::CuePoint> &requested, const std::vector<rekordbox::MovedCue> &moved);
    // The analysis files (.EXT and .DAT, absolute) on the stick that the
    // rows name.
    std::vector<std::string> cueFilesOfRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds);
    // writeCuesForPath()'s second half: the cue table, in one
    // transaction, read back through the verify connection.
    void writeCueRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds,
                      const std::vector<domain::CuePoint> &cues, const std::vector<rekordbox::MovedCue> &moved);
    // Whether content has analysisDataFilePath; asked once per writer.
    bool hasAnalysisPathColumn(SqlCipherDb &db);
    std::optional<bool> m_hasAnalysisPathColumn;

    // Every content row's id and path by the path's normalizedPathKey, for
    // contentIdsForFile(file, ask); empty until asked, and again once a row
    // is added, taken out or its path changed.
    using RowsByPathKey = std::unordered_map<std::string, std::vector<std::pair<int64_t, std::string>>>;
    std::optional<RowsByPathKey> m_rowsByPathKey;

    // Set once finishWriting() has folded and closed: the baseline this
    // writer holds no longer describes the file.
    bool m_finished = false;
    bool m_leaveLogAlone = false;  // leaveLogAlone()
    void leaveLogAloneOn(const SqlCipherDb &db) const;
    std::unique_ptr<SqlCipherLibrary> m_lib;
    std::unique_ptr<SqlCipherDb> m_writeDb;
    std::unique_ptr<SqlCipherDb> m_verifyDb;
    // lookingAt()'s copy and its connection.
    std::unique_ptr<StickDatabaseRead> m_lookRead;
    std::unique_ptr<SqlCipherDb> m_lookDb;

    // Throws if the file no longer looks like the one this writer was
    // constructed against (or last wrote itself) -- shared by every
    // write method below rather than duplicated four times.
    //
    // Checks a whole-file CRC32 (via zlib, already a project dependency)
    // against the baseline captured at construction/last write, alongside
    // the cheaper size/mtime check as a fast pre-filter. The CRC32 is the
    // authoritative signal: size/mtime alone are known-insufficient (a
    // real Windows test found size unchanged for an external row INSERT
    // that lands in an already-allocated page -- realistic for any edit
    // smaller than a full page on a database this size -- and mtime,
    // read via a path-based fs::last_write_time() stat, unreliable
    // in-process on Windows for a mechanism not yet fully isolated,
    // plausibly cached directory-entry metadata vs. a handle-based
    // query). A whole-file byte read has no equivalent platform-metadata
    // ambiguity -- it's the same "read the actual bytes and compare" this
    // project's own PdbRowWriter already relies on for the equivalent
    // rekordbox-format guard.
    //
    // NOTE on a rejected approach: `PRAGMA data_version` was tried first
    // and is wrong for this call shape -- it's a *per-connection* counter
    // that starts fresh at 1 for any newly-opened connection, so a helper
    // that opens-queries-closes a connection every call (as this class
    // does throughout) can never see it change, regardless of platform.
    // Verified empirically (real sqlite3, three separate external
    // writes, value never moved off 1) before removing it -- it would
    // only work by holding one connection open for this writer's entire
    // lifetime, a real structural change this class doesn't make.
    void checkNotStale() const;

    // Refreshes the staleness baseline to the file's new (post-write)
    // state -- without this, reusing one writer instance across several
    // write calls would have every call after the first refuse itself,
    // since the file legitimately changed due to this writer's *own*
    // prior write.
    void refreshStalenessBaseline();

    // Whole-file CRC32, read in one shot. exportLibrary.db-sized files
    // are small enough (hundreds of KB to a few MB on real sticks) that
    // this is cheap next to the SQL round trip each write already does.
    std::uint32_t computeChecksum() const;

    std::string m_pioneerRoot;
    std::string m_stickRoot;
    paths::FolderNames m_folders;  // listings for contentIdsOfFile()
    // The stick's PIONEER folder, where the analysis files are: pioneerRoot
    // itself, or realStickRoot/PIONEER when the database is a copy.
    std::string m_anlzRoot;
    bool m_writesCueNames = false;
    bool m_givesLostNamesBack = false;
    bool m_namesNewCues = false;
    bool m_keepsTypedNames = false;
    std::function<void(const std::string &file)> m_beforeCueFileWrite;
    std::function<void()> m_readBackHook;
    std::string m_dbPath;
    std::filesystem::path m_dbFile;  // m_dbPath, decoded once for the fs:: calls
    std::uintmax_t m_originalFileSize = 0;
    std::filesystem::file_time_type m_originalMtime;
    std::uint32_t m_originalChecksum = 0;
    // "Written, could not be checked" outcomes (#161): one message per
    // post-commit read-back that could not be made, in order.
    std::vector<std::string> m_unmadeReadBacks;
    std::function<void(const std::string &detail)> m_unmadeReadBackHandler;
    std::vector<std::string> m_droppedBankLinks;
    std::function<void(const std::string &detail)> m_bankLinkDroppedHandler;
};

// The playlist tree as OneLibraryCueWriter::playlistTree() gives it, read
// from a copy of exportLibrary.db as oneLibraryPlaylistPaths() reads, so
// the stick is left byte for byte as it was: no writer opened on the
// live file, no -wal or -shm left beside it. Throws when the database
// cannot be read.
std::vector<OneLibraryCueWriter::PlaylistNode> oneLibraryPlaylistTree(const std::string &pioneerRoot);

// The files on the stick the rows of exportLibrary.db name: every
// content.analysisDataFilePath and every image.path, as the database spells
// them ("/PIONEER/USBANLZ/P06D/0001F5E1/ANLZ0000.DAT"), read from a copy as
// oneLibraryPlaylistTree() reads. Throws when the database cannot be read,
// or has no analysisDataFilePath column: then it cannot say which analysis
// files it needs, and a caller deciding what is unused must not guess.
struct OneLibraryFileReferences
{
    std::vector<std::string> analysisPaths;
    std::vector<std::string> imagePaths;
};
OneLibraryFileReferences oneLibraryFileReferences(const std::string &pioneerRoot);

// The analysis file each row of exportLibrary.db names, by its content id,
// as the database spells them: one query, read from a copy as
// oneLibraryFileReferences() reads. Rows that name none are left out, all of
// them for a database without the column. Throws when it cannot be read.
std::map<std::int64_t, std::string> oneLibraryAnalysisPaths(const std::string &pioneerRoot);

// setNamesNewCues() on while it lives: a save shares its writer. Nothing for
// a null one.
class NamesForNewCues
{
public:
    explicit NamesForNewCues(OneLibraryCueWriter *writer) : m_writer(writer)
    {
        if (m_writer) {
            m_writer->setNamesNewCues(true);
        }
    }
    ~NamesForNewCues()
    {
        if (m_writer) {
            m_writer->setNamesNewCues(false);
        }
    }
    NamesForNewCues(const NamesForNewCues &) = delete;
    NamesForNewCues &operator=(const NamesForNewCues &) = delete;

private:
    OneLibraryCueWriter *m_writer;
};

// setKeepsTypedNames() on while it lives, as NamesForNewCues.
class KeepsTypedNames
{
public:
    explicit KeepsTypedNames(OneLibraryCueWriter &writer) : m_writer(writer) { m_writer.setKeepsTypedNames(true); }
    ~KeepsTypedNames() { m_writer.setKeepsTypedNames(false); }
    KeepsTypedNames(const KeepsTypedNames &) = delete;
    KeepsTypedNames &operator=(const KeepsTypedNames &) = delete;

private:
    OneLibraryCueWriter &m_writer;
};

}  // namespace seabass::infrastructure::onelibrary
