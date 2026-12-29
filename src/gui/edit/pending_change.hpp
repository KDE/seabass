// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "domain/track.hpp"

namespace seabass::gui
{

class SaveContext;

// One file a change will overwrite, and the label its backup belongs
// under. A save can hold changes of several kinds from one page, and each
// kind keeps its own label, so this carries both rather than assuming one.
struct BackupTarget
{
    std::string file;
    std::string label;
    // The change creates `file` when it is not there. Absent at backup
    // time, it is then noted in the record as absent, and Undo removes it
    // (FilesystemBackupStore::recordAbsent); without this an absent file
    // is skipped, and Undo leaves whatever the save created. Opt-in: a
    // file some other program might create later is not Undo's to delete.
    bool removeOnRestoreIfAbsent = false;
    // What the change adds to `file` beyond what any change may
    // (SaveContext::roomToPutBack()), as images kept in a database.
    std::uint64_t adds = 0;
    // The change puts `file` there only while nothing has its name, and
    // calls SaveContext::noteWrittenFile() right after it did. A rollback
    // then removes it only if it is that file: one another program put
    // there meanwhile stays (#583).
    bool onlyWhereFree = false;
};

// What a change wrote onto the rekordbox side of a stick: a track's
// DeviceLibrary analysis file or its OneLibrary row, the two formats of
// one rekordbox library. The save loop gathers these from the changes that
// landed into the stick's rekordbox baseline as Seabass's own writes (the
// origin ledger, docs/sync-after-rekordbox-export-plan.md), which is what
// later tells a cue an export dropped from one rekordbox never had.
struct RekordboxWrite
{
    // The track's file as the catalog row names it (Track::filePath,
    // absolute on today's mount point); the save maps it to the
    // baseline's pathKey.
    std::string filePath;
    // The track's whole cue set as written, when cues were written. Every
    // cue writer replaces a track's set, so this is the set, not a diff;
    // nullopt when the change wrote no cues (a rating alone), which is
    // not the same as writing none.
    std::optional<std::vector<domain::CuePoint>> cues;
    // The rating written, 0 to 5 stars; nullopt when none was.
    std::optional<int> rating;
    // The comment written into export.pdb; nullopt when none was. An
    // empty string is a comment cleared.
    std::optional<std::string> comment;
    // The genre written into export.pdb (#370); nullopt when none was, ""
    // when one was cleared.
    std::optional<std::string> genre;
    // The track's cue set just before the write, where the writer knows it
    // (domain::SeabassWrite::cuesBefore); nullopt otherwise.
    std::optional<std::vector<domain::CuePoint>> cuesBefore;
    // The cues moved with their grid, and Engine's with them
    // (domain::SeabassWrite::cuesMoved, engineMoved).
    bool cuesMoved = false;
    std::vector<std::pair<domain::CuePoint, domain::CuePoint>> engineMoved = {};
    // Engine's cues of one row, before and after, each at its index.
    void addEngineMoved(const std::vector<domain::CuePoint> &before, const std::vector<domain::CuePoint> &after)
    {
        for (std::size_t i = 0; i < before.size() && i < after.size(); ++i) {
            engineMoved.emplace_back(before[i], after[i]);
        }
    }
};

// Why a change was skipped or left alone, as far as the page it was chosen
// on does something about it (#425).
enum class LeftAloneReason {
    // Nothing the page can offer again by itself: damaged, unreadable or
    // gone, or nothing left to do.
    Other,
    // What it was chosen on holds something else on the stick now, and
    // that was read: the page can show it and offer the change again.
    ChangedSinceStaged,
};

struct ChangeOutcome
{
    bool ok = false;
    QString error;
    // ok, and not done: what the change was for had gone by the time the
    // save reached it (a track deleted, an image that stopped
    // reading since the scan). Not a failure, which stops the whole save
    // for one track; and not a success either, which the summary would
    // count as done. See SaveLoopResult::skippedIds.
    bool skipped = false;
    // Skipped, and what it was for is still to be done: the change could
    // not tell what to write (Sync, a file whose OneLibrary rows name
    // different analysis files), or the save took it back because it met
    // a damaged Engine row, with the rest of its unit (runSaveLoop()). Not
    // "nothing to do", which an ordinary skip may mean: a record of what a
    // save did keeps it as not done (SaveLoopResult::leftAloneIds,
    // RecordRekordboxBaselineChange), so it is offered again.
    bool leftAlone = false;
    // The save's Cancel stopped it before it wrote anything: it stays
    // staged, and the save ends as one cancelled just before it. Only for a
    // change no part of whose unit has landed (SaveContext::unitBegun()).
    bool cancelled = false;
    // Of a skipped or left-alone one (SaveLoopResult::changedSinceStagedIds).
    LeftAloneReason reason = LeftAloneReason::Other;

    static ChangeOutcome success() { return {true, {}, false, false, false}; }
    static ChangeOutcome skip(LeftAloneReason reason = LeftAloneReason::Other)
    {
        return {true, {}, true, false, false, reason};
    }
    static ChangeOutcome leaveAlone(LeftAloneReason reason = LeftAloneReason::Other)
    {
        return {true, {}, true, true, false, reason};
    }
    static ChangeOutcome failure(QString error) { return {false, std::move(error), false, false, false}; }
    static ChangeOutcome cancel() { return {true, {}, false, false, true}; }
};

// One staged edit to a library: exactly what one Save step writes. The
// unit is the user-visible thing the summary counts ("5 of 31 tracks
// written"), which is why a change is one track, one group, one settings
// field, one cue -- never a batch. The save loop applies changes in order
// and checks for cancellation only *between* them, so every change is
// either fully on the stick or still pending, never half-written.
//
// apply() runs on a worker thread with no access to any controller or
// model: everything a change needs travels in by value at construction
// (same rule as every background task in src/gui). Per-save resources
// (backups, the operation log, per-format writers and scratch copies)
// come from the SaveContext.
class PendingChange
{
public:
    virtual ~PendingChange() = default;

    // Stable within a session, e.g. "sync:engine:1234". Staging a change
    // with an id already staged replaces the earlier one.
    virtual QString id() const = 0;
    // One human line for the pending list / tooltip.
    virtual QString description() const = 0;
    // What the progress dialog names while this change is written: the
    // thing being worked on, not the whole sentence. A track's name for a
    // cue change. Defaults to the description.
    virtual QString subject() const { return description(); }
    // Plural noun for the summary: "tracks", "settings", "groups", "cues".
    virtual QString unit() const = 0;
    // How many of that unit this change carries. One, for the changes
    // the model above describes. A change that unavoidably carries
    // several says so: removing a track's stray cues takes every one of
    // them, because they share a single rewrite of the same files, and a
    // library where 87 tracks in 100 carry rekordbox's first-bar marker
    // makes the difference plain. Without this the summary counts
    // CHANGES and labels them with unit(), so a save that removed 185
    // cues from 173 tracks reported "173 of 173 cues removed".
    virtual int unitsWritten() const { return 1; }
    // Of those, how many the last apply() left alone because they had
    // gone by the time the save reached them, when it did the rest: the
    // summary counts them as skipped, not written. A change skipped as a
    // whole (ChangeOutcome::skip) has all its units counted skipped and
    // need not say so here.
    virtual int unitsSkipped() const { return 0; }
    // A change whose leaveAlone() always comes with a summary note saying
    // why (ReorderPlaylistsChange): the summary points at that note for
    // it (its "leftAloneNoted" count) instead of the cue points reason it
    // gives the other left-alone skips.
    virtual bool notesWhyLeftAlone() const { return false; }
    // The items (the record's keys, RecordRekordboxBaselineChange) the last
    // apply() left alone while it did the rest and returned success: not
    // done, so the record keeps them as before and they are offered again
    // (SaveContext::AfterCommit::itemKeysLeftAlone). A change left alone as
    // a whole need not list them.
    virtual std::vector<std::string> itemKeysLeftAlone() const { return {}; }
    // The last apply() skipped because what the change was for was there
    // already (#410: a track the playlist holds in every library it
    // reaches). Nothing went wrong and nothing was written: the summary
    // counts its units apart ("alreadyDone"), neither written nor skipped
    // and out of the total, so a save of only such changes lands whole.
    virtual bool foundDone() const { return false; }
    // Found done, and while at it the change put something in step that
    // was not (#410 review: an add of a track every library's playlist
    // holds wrote the order of the library it was made in): counted apart
    // again ("reordered"), so it is said as that, never as already there.
    virtual bool onlyReordered() const { return false; }
    // Past-tense verb for the summary, in the user's terms rather than
    // the code's: what THEY asked for, not what the save did to make it
    // happen.
    //
    // Everything used to report "written", because that is what a save
    // does. Removing 27 stray cues then said "27 of 27 cues written",
    // which is true of the files and false of the intent -- the user
    // deleted something and was told something was written. A person
    // reading that has to translate it back, and the one case where they
    // most need to trust the message is the one where they just deleted
    // data.
    virtual QString verb() const { return QStringLiteral("written"); }
    // The playlist this change makes, deletes, puts a track into, takes
    // one out of or moves one within, by its full path; empty for every
    // other change.
    // The Save button says "Save Playlists" while every staged change
    // names one (LibraryEditSession::playlistsEdited), so a user who only
    // moved tracks between playlists is told what Save writes.
    virtual QString playlistEdited() const { return {}; }
    // Whether the playlist edited is to be in one order in every library
    // once the save is through. The last such change of a playlist in a
    // save writes it (SaveContext::ordersPlaylist()): until then each
    // library has its own order with the edits made in it, which is what
    // Browse showed for each.
    virtual bool ordersPlaylist() const { return false; }
    // Whether apply() may write anything but the playlist tables of the
    // catalogs it touches: tracks, cues, artwork, any other row. After a
    // save the catalog cache re-reads a catalog whole when any change
    // that landed in it says so, and only re-reads its playlists onto the
    // tracks held when every one is a playlist edit that does not
    // (LibraryEditSession). True unless a change knows better, so a change
    // that forgets to say leaves the cache reading too much, never
    // serving rows the save replaced.
    virtual bool writesRows() const { return true; }
    // The units a cancel must not split. Changes that share a key are one
    // edit written in pieces -- a track's restore in each catalog, a
    // track added to Engine and put into its playlists -- and so are
    // changes linked through others that do. A cancel lets every change
    // still to come that is linked to one that landed land too, wherever
    // it is staged, and stops the rest, so a track is never left restored
    // in rekordbox and not in Engine, or in Engine and not in its playlist
    // (Sebastian, 2026-11-01: a cancel keeps whole units only). Each
    // change is its own unit unless it says so.
    virtual QStringList unitKeys() const { return {id()}; }
    // Catalog formats this change writes ("rekordbox", "engine",
    // "onelibrary"), for cache invalidation after the save.
    virtual QStringList formatsTouched() const = 0;
    // Which editing page this change belongs to. One save may only ever
    // hold changes from one page: two pages staging into the same library
    // would each get their own scratch copy of the same database and the
    // second commit would silently discard the first's work. The id's
    // prefix is the page for every change whose page stages exactly one
    // kind; a page that stages several kinds (Library Health stages both
    // repairs and orphan deletions) overrides this to name itself.
    virtual QString owner() const { return id().section(QLatin1Char(':'), 0, 0); }

    // The library paths this change writes under, as it was staged: its
    // catalog folders ("PIONEER", "Engine Library") or the stick root.
    // A stick pulled and plugged back in at another mount point leaves a
    // change staged before still naming the old place, where by then
    // another stick may be; LibraryEditSession::save() refuses any change
    // with a path outside the stick's current root, before anything is
    // backed up or written. Empty for a change that names no place itself.
    virtual QStringList targetPaths() const { return {}; }

    // The places off this change's own library it reads when it is saved:
    // a track copied from another stick (ImportTrackChange) reads that
    // stick's audio, analysis and cover then. A save is refused while a
    // restore replaces one of them (#342, LibraryEditSession::saveRefusal),
    // and so is the change itself in apply(). Empty for a change that only
    // reads its own library.
    virtual QStringList sourcePaths() const { return {}; }
    // Of those, the ones in another stick's library: its rekordbox or
    // Engine folder, its analysis files and covers, as Export Playlist's
    // tracks read them when they are saved (#371). Not the audio files:
    // no save of a library rewrites those. A save that reads a stick's
    // library is refused while that stick is being saved, and the
    // stick's own save while this one reads it (saveRefusal).
    virtual QStringList libraryReadPaths() const { return {}; }
    // The places on its own stick this change reads when it is saved: the
    // file a moved-file repair takes back, the kept analysis a restore puts
    // back. Free Up Space leaves them alone while the change is staged
    // (#471). Empty for a change that reads nothing Free Up Space removes.
    // Files, not folders: a place Free Up Space removes is spared when one
    // of these is that place or inside it, so a folder named here would not
    // spare the files in it.
    virtual QStringList stickPlacesNeeded() const { return {}; }

    // Every file this change will overwrite, if it can say so before it
    // runs. The save loop backs all of them up in one pass BEFORE the
    // first change is applied, so the backup is complete and durable
    // before anything on the stick is touched -- otherwise the backup of
    // item 201 lands only after items 1 to 200 were already overwritten.
    //
    // Returning nothing is allowed and means "I cannot say yet". Those
    // changes keep backing up as they go via SaveContext::backupOnce(),
    // which stays correct either way: it skips a file this already did.
    //
    // Also asked before the save waits for the background reads on its
    // stick (#229), in the context the save then runs in, which may live
    // across a pulled stick: it only looks files up, and must not open
    // anything that stays open (a writer, a SQLite connection, a write
    // session) in `ctx`.
    virtual std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const
    {
        (void)ctx;
        return {};
    }

    // The images it writes into Engine's database itself, in bytes, each
    // under a name of its own: several changes may bring the same one, and it
    // is stored once. For the room the save asks for before it starts.
    virtual void imagesForEngineDatabase(std::map<std::string, std::uint64_t> &images) const { (void)images; }

    // Whether it backs up export.pdb on the way without filesToBackup()
    // naming it: a write session of the format does, one for cues alone too.
    // For the room the save asks for before it starts.
    virtual bool opensExportPdb() const { return false; }

    // Whether a save of only such changes may go on when the stick is too
    // full for its undo copy (#471). For Free Up Space, which makes the room:
    // what it removes is in no undo copy, and what it leaves on the stick,
    // stopped at any point, needs none to be put right. False for everything
    // that writes something Undo Last Save has to bring back.
    virtual bool savesWithoutUndoCopy() const { return false; }

    // Files it replaces without declaring them above: Undo Last Save's.
    // The save waits for another program to close them before it starts.
    virtual std::vector<std::string> otherFilesReplaced() const { return {}; }

    // What this change wrote onto the rekordbox side (see RekordboxWrite),
    // asked by the save loop after the commit for every change that
    // landed and was not skipped. Nothing by default: a change that writes
    // only Engine, or only playlists, has no cue or rating to record.
    // A change that decides what it writes at apply() time answers with
    // what its last apply() wrote.
    virtual std::vector<RekordboxWrite> rekordboxWrites() const { return {}; }

    // The files (Track::filePath, as the row names it) whose genre this
    // change wrote into any library, Engine alone included (#368 S3):
    // asked like rekordboxWrites(), after the commit, of every change that
    // landed and was neither skipped nor left alone. A genre left as it
    // was is not one written. The save then counts as one that changed a
    // genre (GenresAfterCommit::changed), and a file of these that cannot
    // be read back from every library has its recorded genre forgotten
    // (GenresAfterCommit::unknownKeys). Nothing by default.
    virtual std::vector<std::string> genresWritten() const { return {}; }

    // Called once for every change of the save, in staging order, after
    // the upfront backup and before the first change is applied, whether
    // or not the loop later reaches this change. For a change whose work
    // is a record of what the save did, which must still be made when a
    // failure or a cancel stops the save before it: it registers an
    // after-commit hook here (SaveContext::onAfterCommit). A change that
    // writes the library must not write here; nothing is protected yet.
    virtual void beforeSave(SaveContext &ctx) { (void)ctx; }

    // Whether beforeSave() reads the stick again to see what changed since
    // this was staged (#424): the save names that look on its label only
    // when a change makes it.
    virtual bool looksAtStickBeforeSave() const { return false; }

    // Whether this change writes export.pdb only through the save's shared
    // buffer (sharedPdbRows()) and opens the file no other way. The save
    // loop lands the held rows before every change that does not, so a
    // change that opens the file itself, or reads the stick through
    // anything else, sees every row the changes before it made.
    virtual bool sharesHeldWrites() const { return false; }

    // Whether an earlier change of this save has done the work of this one
    // already, so that apply() writes nothing and only says how it went: the
    // save then copies none of its files aside for it again.
    virtual bool doneByAnEarlierOne() const { return false; }

    // Whether this change is written after every change that does not say
    // so, whenever each was staged (LibraryEditSession::stage keeps such
    // changes at the end of the batch). For a change whose answer depends
    // on what the rest of the save leaves on the stick: the delete of a
    // playlist's tracks takes only those no playlist holds by its turn,
    // so a track put into another playlist after it was staged, by any
    // page, has to be there before it looks.
    virtual bool appliesLast() const { return false; }

    // Whether staging this again under the same id
    // (LibraryEditSession::stage) puts it behind the changes staged since,
    // rather than in the place of the one it replaces. For an edit whose
    // outcome hangs on the ones before it: a track moved, another moved,
    // and the first moved again is shown, and saved, in that order. A delete
    // or a rename of its playlist staged since goes behind it again, with
    // what relies on those.
    virtual bool restagedGoesLast() const { return false; }

    // Whether this change reshapes the playlist tree (a playlist or folder
    // moved, a new folder). Such changes name playlists by their titles in
    // the tree as every other staged edit leaves it, while the other edits
    // name them as the stick has them now. So one Save writes them in two
    // saves back to back (LibraryEditSession::save): the other edits
    // first, then these, each with its own backup.
    virtual bool reshapesPlaylistTree() const { return false; }

    // Playlist and folder paths from the top level, titles joined by "/".
    // What a tree edit relies on: the node it moves, the folder it moves
    // into, the names it takes there, the name of a new folder. And the
    // names an edit takes off the stick: a deleted playlist, a renamed
    // one's old name. The playlist editor keeps a tree edit and an edit
    // that takes away a name it relies on out of one Save, whichever page
    // staged either (PlaylistEditController::treeNameConflict).
    virtual QStringList playlistNamesReliedOn() const { return {}; }
    virtual QStringList playlistNamesRemoved() const { return {}; }
    // The paths an edit gives a playlist or folder: a new one's, a renamed
    // one's new path, a moved one's where it lands in another folder. And
    // of those, the moved folders': what is inside is spelled under them.
    // A "/" in a title makes two of them read the same ("A/B" the playlist,
    // and B in the folder A), which no library may hold twice (#324).
    virtual QStringList playlistNamesMade() const { return {}; }
    virtual QStringList playlistFoldersMoved() const { return {}; }
    // Whether the playlists inside those go along with it: a folder's
    // rename, or that of an Engine playlist holding others. Without it a
    // path that starts with one of the names above is another playlist,
    // whose own name holds a "/".
    virtual bool takesPlaylistsInsideAlong() const { return false; }

    // Asked of a change still waiting after a save wrote other changes it
    // belongs with (`stillPending`: the ids of every change still
    // waiting): what the stick holds of their work without this one, and
    // how to take it back, for the save's summary. Empty by default: most
    // changes stand on their own. A folder's delete whose playlists were
    // deleted, the folder not, says so here.
    virtual QString leftByOtherEdits(const QStringList &stillPending) const
    {
        (void)stillPending;
        return {};
    }

    // Why the save cannot be made at all, asked of every change before the
    // undo copy: nothing is written then and everything stays staged. For
    // what only a look at the disk tells (another stick an export reads).
    virtual QString refusalBeforeSave(SaveContext &) { return {}; }
    // Another stick this change copies from, as it was when staged: its
    // mount point and its strong id (EditSessionRegistry::
    // strongStickIdentityAt), either empty for none or not known.
    struct SourceStick
    {
        QString root;
        QString strongId;
    };
    virtual SourceStick sourceStick() const { return {}; }
    // A library row this change finds by its number alone, and the file the
    // page showed for it. Row 7 of another library, or of this one written
    // anew, is another song (#626).
    struct NumberedRow
    {
        std::string format;    // "rekordbox", "onelibrary", "engine"
        std::string catalog;   // the library's path, as the page read it
        std::string sourceId;  // the row
        std::string filePath;  // the file it had, absolute; empty: not known
    };
    // The rows it reads or writes by number. The save loop looks at them once
    // before the first write: a change with a row that names another file by
    // then is left alone, with the rest of its unit. A change that finds its
    // rows by the file needs none.
    virtual std::vector<NumberedRow> rowsByNumber() const { return {}; }
    virtual ChangeOutcome apply(SaveContext &ctx) = 0;
    // Asked once the loop has ended, of every change that applied and was
    // not skipped, before anything is committed; not after a failure. For a
    // change whose work was left to later ones: what came of it.
    // `notReached`: the ids of the changes a cancel left staged.
    enum class AtTheEnd {
        AsApplied,
        Skipped,    // as ChangeOutcome::skip()
        LeftAlone,  // as ChangeOutcome::leaveAlone()
        StillToDo,  // stays staged with the changes not reached
    };
    virtual AtTheEnd atTheEnd(SaveContext &ctx, const QStringList &notReached)
    {
        (void)ctx;
        (void)notReached;
        return AtTheEnd::AsApplied;
    }
};

}  // namespace seabass::gui
