// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <filesystem>
#include <cstdint>
#include <map>
#include <set>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "application/ports/backup_store.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/library_watch.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::infrastructure::backup
{

// Stores backups under baseDirectory, one directory per backup:
// baseDirectory/<timestamp>-<label>/, each holding a single deflated
// `backup.zip` plus its manifest.
//
// One archive rather than loose copies, for two measured reasons. The
// loose layout cost one durable whole-file write per file -- about 118 ms
// each on Linux and 15 ms on Windows, against roughly 2 s for the same
// bytes as one file -- and it was permanent: 400 loose analysis files
// occupy 71.5 MB against 45.5 MB deflated, on sticks that were 95% and
// 97% full. See docs/write-path-performance.md.
//
// A user can still get a file back by hand without Seabass: a zip opens
// in every file manager, and the entry names carry the whole relative
// path, so 200 files all called ANLZ0000.EXT are told apart by where they
// came from rather than by a _1/_2 suffix the loose layout needed.
class FilesystemBackupStore : public application::BackupStore
{
public:
    // `stickRoot`: the stick the records are on; their folders are made only while that is a stick root (#308).
    explicit FilesystemBackupStore(std::string baseDirectory, std::string stickRoot = {});
    // The root is one the user named (a CLI argument, a folder chosen as a library), not a stick Seabass found:
    // it need not look like a stick; folders are made in it while it is still the folder it is now (#308).
    void holdRootAsGiven() { m_rootAsGiven = infrastructure::paths::folderIdentityOf(m_stickRoot); }

    application::BackupRecord backup(const std::vector<std::string> &filePaths, const std::string &label,
                                     application::BackupOrigin origin
                                     = application::BackupOrigin::Automatic) override;
    // The same, with the files in `absentPaths` noted absent in the one
    // manifest write that names the archive's entries: what backup() and
    // recordAbsent() do one after the other, at one durable write of the
    // manifest where they took two. The absent files are checked first,
    // as recordAbsent() checks them, and a file that is there after all
    // refuses the record before anything is written.
    application::BackupRecord backup(const std::vector<std::string> &filePaths, const std::string &label,
                                     const std::vector<std::string> &absentPaths,
                                     application::BackupOrigin origin = application::BackupOrigin::Automatic);

    // Appends to an existing record, so a save that discovers its files
    // as it goes still ends up with one record. Each call re-writes the archive's central directory
    // and makes it durable, so the record is complete and readable after
    // every item -- the same guarantee the loose layout gives, since it
    // fsyncs every copy. The superseded central directories become dead
    // space; archive_compactor reclaims it. An append cut short by a crash
    // or a pulled stick, which no cut-back gets to undo, leaves the
    // recorded part whole: restore() reads from the last end record
    // before the torn bytes, and the next addToArchive() cuts them off
    // first. Both say so in lastArchiveRepair().
    //
    // Throws if `id` is not an archive record.
    //
    // The files in `absentPaths` are noted absent in the same manifest
    // write, as backup() above notes them.
    application::BackupRecord addToArchive(const std::string &id, const std::vector<std::string> &filePaths,
                                           const std::vector<std::string> &absentPaths = {});

    // Notes in record `id` that these files did not exist when it was
    // made, so restore() removes them and gives back a stick without them:
    // the undo of a save that creates a file has to take it away again,
    // and a copy cannot say "nothing was here". Opt-in, for a caller that
    // knows the save creates the file (BackupTarget::removeOnRestoreIfAbsent);
    // a declared file that is merely absent is still skipped by backup().
    //
    // Throws if `id` is not a record this build wrote, or a file is there
    // after all (or cannot be examined): that one needs a copy.
    void recordAbsent(const std::string &id, const std::vector<std::string> &filePaths);

    // Notes in record `id` that the save moves the file at `from`, of
    // `sizeBytes`, to `to` (#103: a moved audio file put back where the
    // catalogs expect it), so restore() moves it back and gives back a
    // stick with the file where it was. A note, not a copy: the file is
    // not read, and the record stays the size of its other entries. Noted
    // BEFORE the move, so a crash between the two leaves a note of a move
    // that did not happen, which restore() reads as nothing to do. The
    // size is how restore() tells the file from another one put at `to`
    // since, which it refuses to move.
    //
    // Throws if `id` is not a record this build wrote, a path is empty or
    // holds a tab, or the manifest cannot be written.
    //
    // `namedBefore`: the libraries that name `to` already (#645). Undo leaves
    // them as they were, naming a place where nothing is; one that is not
    // among them would lose the song (BackupRecord::namedBeforeMove). Kept in
    // a file of its own beside the manifest, which stays as it always was: a
    // Seabass that doesn't know it restores the record all the same.
    void recordMoved(const std::string &id, const std::string &from, const std::string &to, std::uintmax_t sizeBytes,
                     const std::vector<application::LibraryNamingPlace> &namedBefore = {});

    // Called with the number of files a backup() or addToArchive() has
    // dealt with so far, before each file and once more at the end, on
    // the thread doing the backup. A save backing up hundreds of analysis
    // files over USB takes long enough to need a moving bar.
    void setFileProgress(std::function<void(std::size_t done)> onFile) { m_onFile = std::move(onFile); }
    // One chunk a file streams past in, so a bar can move while a large
    // file copies instead of stepping once per file (#345). Files copy in
    // chunks of CopyChunkBytes; each file is allotted max(1, ceil(size /
    // CopyChunkBytes)) units, and the callback gets the cumulative units of
    // the backup()/addToArchive() under way after each chunk, and once
    // more with a file's whole share when it is done (once only for a file
    // that is absent or empty), on the thread doing the backup. The value
    // never goes down, also when a held file is read again, and never
    // exceeds what the files' sizes allot as they are read, so a bar
    // totalled from those units is never filled before the copy is done.
    static constexpr std::uint64_t CopyChunkBytes = 1u << 20;
    void setCopyProgress(std::function<void(std::uint64_t unitsDone)> onUnit) { m_onUnit = std::move(onUnit); }
    // The file a backup() or addToArchive() is copying, and how far: once
    // before the file is looked at (doneBytes 0, sizeBytes its size or 0
    // when it is not there), then after each chunk, on the thread doing
    // the backup. Before the file is looked at, so a caller can note the
    // file as it is just then; with the bytes, so a label can say how far
    // a large one is.
    using CopyingFile = std::function<void(const std::string &file, std::uint64_t doneBytes, std::uint64_t sizeBytes)>;
    void setCopyingFile(CopyingFile onCopying) { m_onCopying = std::move(onCopying); }
    // How much of the archive goes into the page cache before it is sent
    // on to the medium and waited for (PosixArchiveFile::settle()).
    static constexpr std::uint64_t SettleBytes = 4u << 20;
    std::vector<application::BackupRecord> list() override;
    application::PruneResult prune(size_t keepCount) override;
    // What prune(keepCount) removes, oldest first, less what the note of an
    // unfinished save names: the automatic backups
    // beyond the newest keepCount of them, and never a user-requested one.
    // For a caller that deletes them itself, one remove() at a time (the
    // GUI's cancellable Clean Up), so both ways of cleaning up choose the
    // same backups.
    std::vector<application::BackupRecord> pruneCandidates(size_t keepCount);
    // Every automatic backup whose id is not in `keep`, oldest first, and
    // never a user-requested one. Undo Last Save is the only thing in
    // Seabass that reads a record back, and it reads only the records of
    // the latest save: the ones an open session holds and the ones an
    // interrupted save's note names. A caller passes those as `keep`, and
    // what comes back is what nothing in Seabass can restore from any
    // more (the Free Up Space page's prune).
    std::vector<application::BackupRecord> staleAutomaticRecords(const std::set<std::string> &keep);

    // Deletes automatic backups, oldest first, until at least bytesWanted
    // has been freed or only the newest automatic record is left. Returns
    // the bytes actually freed.
    //
    // For the space-pressure case: a stick that has dropped below its
    // headroom after a save. Only ever called after a SUCCESSFUL save --
    // on a failure or a cancel the backups are the thing that saves you.
    //
    // This buys capacity and nothing else. Neither stick sampled supports
    // TRIM (discard_max_bytes is 0), so freeing space returns nothing to
    // the flash controller and the device does not get faster. Nothing in
    // the UI should suggest otherwise.
    //
    // `spare` names records that must survive too: the ones the save that
    // just finished made. A save makes one record per kind of change, so
    // keeping only the newest could delete half of the very undo this
    // exists to protect.
    //
    // `released`, when given, receives the id of every record that went,
    // so the caller can say so on the stick.
    std::uint64_t releaseAutomaticBackups(std::uint64_t bytesWanted, const std::set<std::string> &spare = {},
                                          std::vector<std::string> *released = nullptr);
    void setDescription(const std::string &id, const std::string &description) override;
    bool restore(const std::string &id) override;
    // restore() for a save that failed, over what it wrote itself: only the
    // files that are not as the backup has them, one at a time, without the
    // copy restore() keeps of what it replaces. So it needs no more room than
    // roomToPutBack() (save_room.hpp) asked for before the save, and does not
    // ask again. A false leaves the backup for a restore() later.
    bool putBackChanged(const std::string &id);
    // Whether restore() of all of `ids`, in this order, has what it needs,
    // asked before the first (#428): every manifest and archive reads, every
    // checksum is right, every moved file can go back, and there is room for
    // them together at the worst moment. A later one is looked at as the
    // earlier ones will leave the stick. Nothing is written. On a false,
    // `refusedAt` is the record and lastRestoreError() and its siblings say
    // why, as after a restore(). `onFile` is told how many of the files in the
    // backups were read; a false from it ends the check.
    bool mayRestoreAll(const std::vector<std::string> &ids,
                       const std::function<bool(std::size_t done, std::size_t total)> &onFile, std::string *refusedAt);
    // Why the last restore() returned false, for the caller's message: a
    // backup that could not be read is not a stick that has no room for
    // its files, and the user is told which (issue #27).
    const std::string &lastRestoreError() const { return m_lastRestoreError; }
    // The file the last restore() failed to write, if that was the reason,
    // and why in plain words: lastRestoreError() is the technical account.
    struct Unwritten
    {
        std::string file;
        std::string why;
        // It could not be looked at first, which may be over by the next try.
        bool couldNotLook = false;
        // Another program had it open to the end of the wait.
        bool heldOpen = false;
        // It was to be removed: the save had created it.
        bool toRemove = false;
        // Another program changed it, or its library, while Seabass waited.
        bool changed = false;
    };
    const std::optional<Unwritten> &lastRestoreUnwritten() const { return m_lastRestoreUnwritten; }
    // The file a save moved that made the last restore() fail, as it is in both
    // places now, or in neither: somebody has to put that right by hand.
    struct StuckMove
    {
        std::string from;
        std::string to;
        bool inBoth = false;
    };
    const std::optional<StuckMove> &lastRestoreStuckMove() const { return m_lastRestoreStuckMove; }
    // The pre-restore record the last restore() made, if it made one and
    // kept it.
    const std::optional<std::string> &lastPreRestoreId() const { return m_lastPreRestoreId; }
    // The files the last restore() moved (#103), each from where it was
    // to where it is now, when it returned true: a caller that may still
    // have to roll the restore back moves them back (SaveContext::
    // noteMovedForRollback). Empty after a false: a restore that fails
    // moves back what it had moved before it answers.
    struct Moved
    {
        std::string from;
        std::string to;
        std::uintmax_t sizeBytes = 0;
    };
    const std::vector<Moved> &lastRestoreMoves() const { return m_lastRestoreMoves; }
    // True when the last restore() failed and could not move every file
    // it had moved back where it was; lastRestoreError() names them.
    bool lastRestoreLeftFilesMoved() const { return m_lastRestoreLeftMoves; }
    // Set when the last restore() refused, before it wrote anything, because
    // the stick has not the room it needs.
    struct ShortOfRoom
    {
        std::uint64_t needed = 0;
        std::uint64_t available = 0;
    };
    const std::optional<ShortOfRoom> &lastRestoreShortOfRoom() const { return m_lastRestoreShortOfRoom; }
    // True when it refused, before it wrote anything, because the backup
    // itself does not read whole: its manifest or its archive.
    bool lastRestoreBackupUnreadable() const { return m_lastRestoreBackupUnreadable; }
    // Test seam: what restore() takes for the room on the stick; none (the
    // default) has it measured.
    static void setRoomForTesting(std::optional<std::uint64_t> available);
    // Files the record says the save made new, left by the last restore():
    // the one each took the place of is no longer where it was set aside.
    const std::vector<std::string> &lastRestoreKept() const { return m_lastRestoreKept; }
    // Files the last restore() replaced or removed without a copy of them in
    // its pre-restore record, as they are damaged on the stick and do not
    // read (#295): that record does not name them, so undoing the restore
    // leaves them alone. A database among them has its -wal, -shm and
    // -journal here too, whether those read or not.
    const std::vector<std::string> &lastRestoreUncopied() const
    {
        return m_lastRestoreUncopied;
    }
    // Set by the last restore() or addToArchive() when the record's
    // archive ended in a torn append (a crash or a pulled stick part-way
    // through an earlier addToArchive()) and was read from the last end
    // record before it: says "the last addition to backup <id> was
    // incomplete" and what was done about it. Empty when the archive read
    // whole.
    const std::string &lastArchiveRepair() const { return m_lastArchiveRepair; }
    // Called with that same note the moment it is true -- in
    // addToArchive() right after the torn bytes are cut off, before the
    // append that may still fail; in restore() once the recorded part is
    // what will be read -- so the stick's log gets it on every path. A
    // caller that holds the stick's log sets it.
    void setArchiveRepairLog(std::function<void(const std::string &note)> log) { m_archiveRepairLog = std::move(log); }
    // Called in restore() after each file put back from the archive and
    // each file removed that the save had created, with how many of how
    // many (#482), so a caller can show a long restore moving. Called on
    // the restoring thread, between files: keep it cheap.
    void setRestoreProgress(std::function<void(std::size_t done, std::size_t total)> progress)
    {
        m_restoreProgress = std::move(progress);
    }
    // What the libraries held when the caller last compared them: restore()
    // asks it before it replaces or removes one, and tells it of its own
    // writes (#500). Not owned; it has to outlive the restores.
    void setLibraryWatch(infrastructure::LibraryWatch *watch) { m_libraryWatch = watch; }
    // Files the person said to put back although they changed since (#418),
    // by application::normalizedPathKey: restore() moves one back from where
    // the save put it whatever its size is now. Any other file of another
    // size than the save moved is refused.
    void setMoveBackChanged(std::set<std::string> pathKeys) { m_moveBackChanged = std::move(pathKeys); }
    // The only files, by normalizedPathKey, that restore() may replace or
    // remove though they are damaged and it has no copy of them. Another one
    // refuses it before it writes anything (#428). Without a list, any may.
    void setMayReplaceDamaged(std::set<std::string> pathKeys) { m_mayReplaceDamaged = std::move(pathKeys); }
    // Files, by normalizedPathKey, that restore() leaves on the stick though
    // the record says that the save made them (#640), or where they are though
    // it moved them there (#645). Only added to what it keeps by itself:
    // whatever a record holds is put back all the same.
    void setLeaveOnStick(std::set<std::string> pathKeys) { m_leaveOnStick = std::move(pathKeys); }
    // Those of them that do not read, and the times of the ones whose time
    // tells although it is ahead of the clock: for the log beside a database
    // (DatabasePutBack::damaged, #517).
    void setDamaged(std::set<std::string> pathKeys, std::map<std::string, std::filesystem::file_time_type> timeTells)
    {
        m_damaged = std::move(pathKeys);
        m_timeTells = std::move(timeTells);
    }
    // That other file, when it made the last restore() refuse.
    const std::string &lastRestoreFoundDamaged() const { return m_lastRestoreFoundDamaged; }
    // Test seam: called in restore() before each file it moves back
    // (#103), with the directory of the pre-restore record the move is
    // noted in and the move's place in the restore's order (0 first). A
    // test makes the note fail there, as a full stick would. Empty (the
    // default) does nothing.
    static void setBeforeRestoreMoveForTesting(
        std::function<void(const std::string &recordDir, std::size_t index)> hook);
    // Test seam: called just before each removal -- in restoreUnguarded()
    // before it looks at a file the backed-up save created, and in
    // restoreFromArchive() before it removes a sidecar beside a restored
    // database -- with the path about to be removed. A test moves the
    // library folder and the record's manifest away there, as a pulled
    // stick would take both. Empty (the default) does nothing.
    static void setBeforeRemovalForTesting(std::function<void(const std::string &target)> hook);
    // Test seam: called in releaseAutomaticBackups() after each record it
    // removed. A test takes the stick as it is then, as a pull there would
    // leave it. Empty (the default) does nothing.
    static void setAfterReleaseForTesting(std::function<void(const std::string &id)> hook);
    // Test seams around settling a database's sidecars before its restored
    // bytes take its name (#413): `during` runs before SQLite opens it
    // (a pull then); `after`
    // once it is settled, before the restored bytes are written; with
    // `fails` the settling refuses, as SQLite or a missing SQLCipher would;
    // `beforeOpen` right before SQLite opens it, after the last look.
    static void setSettleHooksForTesting(std::function<void(const std::string &db)> during,
                                         std::function<void(const std::string &db)> after, bool fails,
                                         std::function<void(const std::string &db)> beforeOpen = {});
    // Test seam: called for a database after the look that finds it as last
    // seen and before settling looks for itself. A test writes it in that
    // gap, as another program would (#500). Empty (the default) does nothing.
    static void setBeforeSettleForTesting(std::function<void(const std::string &db)> hook);
    // Test seam: called in restoreUnguarded() between the look that finds
    // the file the backed-up save created still there and the removeEntry()
    // that removes it, with the path about to be removed. A test moves the
    // same two away in that gap, as a pull landing there would.
    // Empty (the default) does nothing.
    static void setBeforeRemoveEntryForTesting(std::function<void(const std::string &target)> hook);
    // The space a restore(id) needs on the stick (nullopt when its archive
    // cannot be opened), as an upper bound of
    // its peak: the copy of what is there now (the pre-restore record,
    // deflated, so at most the files' own size), the largest file written
    // whole beside its old copy before the rename, the clusters that files
    // that come back bigger, or are gone, take (ClusterGrowth), and a margin
    // for the record's own files.
    std::optional<std::uint64_t> restoreSpaceNeeded(const std::string &id) const;
    // Whether restore(id) has what it needs: the record's directory, a
    // manifest this build wrote with at least one entry, and its archive.
    // For an undo that restores several records and must not start on the
    // first unless every one of them is there.
    bool isRestorable(const std::string &id) const;
    // Whether anything of record `id` is still there, whole or damaged; also
    // when that cannot be asked.
    bool isThere(const std::string &id) const;
    // Record `id`, opened once (#413): the reader answers the bytes it
    // holds of a file (a path as restore() would put it back), nullopt
    // when it holds none or cannot be read. Nothing is written.
    using BackedUpReader = std::function<std::optional<std::string>(const std::string &file)>;
    BackedUpReader backedUpReader(const std::string &id) const;
    // How many records backedUpReader() opened in this process (tests).
    static std::size_t backedUpOpeningsForTesting();
    // The identity written into the record `id` when it was made
    // (BackupRecord::identity); empty when it has none (made before 1.1)
    // or is not there.
    std::string identityOf(const std::string &id) const;
    // The file that holds the copies of record `id`.
    std::string archiveFileOf(const std::string &id) const;
    bool remove(const std::string &id) override;

private:
    // remove() for a record the store made and clears away again before
    // anyone was given its name (a pre-restore copy made again, or rolled
    // back): its name may be made again (nameTakenBefore() in the .cpp).
    bool removeUnnamed(const std::string &id);
    // Paths on the stick are stored relative to it, so a backup still
    // restores after the stick comes back at a different mount point or
    // drive letter. See CurrentManifestFormatVersion in the .cpp.
    std::filesystem::path stickRoot() const;
    // A record's archive, opened once for a restore: the file, the reader
    // on it, and the index of every manifest entry, each verified. Read
    // once, since verifying inflates every entry and a sync record can
    // hold hundreds of megabytes.
    struct OpenedArchive;
    // Opens the archive and finds every entry (cheap: the central
    // directory only); verifyArchive() then inflates each to check it.
    bool openArchive(const std::filesystem::path &dir, const std::vector<std::pair<std::string, std::string>> &entries,
                     std::string *failure, OpenedArchive &opened) const;
    // `onFile` after each; a false from it stops.
    bool verifyArchive(const std::vector<std::pair<std::string, std::string>> &entries, std::string *failure,
                       const OpenedArchive &opened, const std::function<bool()> &onFile = {}) const;
    // The files as restores still to be made will leave them, by path key:
    // the size, or none when it is not there. Any other is as it is on disk.
    using AfterRestores = std::map<std::string, std::optional<std::uintmax_t>>;
    static bool thereNow(const std::filesystem::path &path, std::error_code &ec, const AfterRestores *after);
    static std::uintmax_t sizeNow(const std::filesystem::path &path, std::error_code &ec, const AfterRestores *after);
    std::uint64_t restoreSpaceNeeded(const std::vector<std::pair<std::string, std::string>> &entries,
                                     const OpenedArchive &opened, const AfterRestores *after = nullptr,
                                     std::uint64_t *largestFile = nullptr) const;
    // False, with the reason, when the stick has less than `needed`.
    bool roomFor(std::uint64_t needed, std::size_t files, const std::vector<std::string> &overwritten);
    // Before the restored bytes `contents` take the name of the database
    // `target`: a -wal or -journal beside it with content is settled into
    // it first, so a pull between the rename and their removal leaves
    // nothing SQLite would replay over the restored file. If SQLite
    // refuses, the restored bytes go in beside the sidecars set aside
    // (`written` then true). False and `failure` when neither could be
    // done. `stillSame` is the guard for the write that follows, and may
    // use `failure` (settleForPutBack()). A library is asked about once
    // more, libraryAsLastSeen(), right before SQLite is let at it.
    bool settleBeforePuttingBack(const std::filesystem::path &recordDir, const std::filesystem::path &target,
                                 const std::string &contents, std::string &failure, bool &written,
                                 std::function<MayReplace()> &stillSame);
    bool restoreFromArchive(const std::filesystem::path &recordDir, const OpenedArchive &opened,
                            const std::vector<std::pair<std::string, std::string>> &entries,
                            std::string *failure, std::size_t *filesWritten,
                            const std::function<void()> &afterFile);
    // Appends `filePaths` to the archive in `dir`, returns the entry
    // name / recorded path pairs actually written and the archive's new
    // size. Shared by backup() and addToArchive(). A file that cannot be
    // read fails the whole call, unless `mayLeaveOut` answers true for it:
    // then the record goes without it. Only a restore's own copy of what
    // it replaces gives one (#295).
    using MayLeaveOut = std::function<bool(const std::string &filePath)>;
    std::pair<std::vector<std::pair<std::string, std::string>>, std::uint64_t>
    writeArchiveEntries(const std::filesystem::path &dir, const std::vector<std::string> &filePaths, const MayLeaveOut &mayLeaveOut = {});
    application::BackupRecord makeRecord(const std::vector<std::string> &filePaths,
                                         const std::string &label,
                                         const std::vector<std::string> &absentPaths,
                                         application::BackupOrigin origin,
                                         const MayLeaveOut &mayLeaveOut);
    std::string recordedPathFor(const std::filesystem::path &source) const;
    std::function<void(std::size_t done)> m_onFile;
    std::function<void(std::uint64_t unitsDone)> m_onUnit;
    CopyingFile m_onCopying;
    std::filesystem::path resolveRecordedPath(const std::string &recorded) const;

    std::filesystem::path m_baseDirectory;
    std::filesystem::path m_stickRoot;  // empty: not on a stick
    infrastructure::paths::FolderIdentity m_rootAsGiven;
    std::string m_lastRestoreError;
    std::optional<Unwritten> m_lastRestoreUnwritten;
    std::optional<StuckMove> m_lastRestoreStuckMove;
    std::optional<ShortOfRoom> m_lastRestoreShortOfRoom;
    bool m_lastRestoreBackupUnreadable = false;
    std::string m_lastArchiveRepair;
    std::function<void(const std::string &)> m_archiveRepairLog;
    std::function<void(std::size_t, std::size_t)> m_restoreProgress;
    std::optional<std::string> m_lastPreRestoreId;
    std::vector<Moved> m_lastRestoreMoves;
    bool m_lastRestoreLeftMoves = false;
    std::vector<std::string> m_lastRestoreKept;
    std::vector<std::string> m_lastRestoreUncopied;
    infrastructure::LibraryWatch *m_libraryWatch = nullptr;
    std::set<std::string> m_moveBackChanged;
    std::optional<std::set<std::string>> m_mayReplaceDamaged;
    std::set<std::string> m_leaveOnStick;
    std::set<std::string> m_damaged;
    std::map<std::string, std::filesystem::file_time_type> m_timeTells;
    std::string m_lastRestoreFoundDamaged;
    // What restore() looks at before it asks for room, reads the checksums and
    // writes: the record, its archive, the moves and what it will overwrite.
    // Reads only. With `after`, for mayRestoreAll(), nothing is logged either.
    struct PreparedRestore;
    bool prepareRestore(const std::string &id, PreparedRestore &record, const AfterRestores *after);
    void forgetLastRestore();
    // restore() and putBackChanged() (`onlyChanged`) without the catch-all of
    // both; see restore().
    bool restoreUnguarded(const std::string &id, bool onlyChanged);
    // Whether the library `target` belongs to is as the caller last saw it;
    // waits while another program holds it. Else `why`, where there is more
    // to say than whyNotWritten() does.
    bool libraryAsLastSeen(const std::filesystem::path &target, std::string &why);
    // The files of a library another program wrote right after `contents` was
    // put at `target`, the library's own first; none where nothing was.
    static std::vector<std::string> writtenSinceReplaced(const std::filesystem::path &target, const std::string &contents);
    // Why `target` was not written, asked right after.
    static Unwritten unwritten(const std::filesystem::path &target, const std::filesystem::path &recordDir);
    bool restoreCaught(const std::string &id, bool onlyChanged);
    // Leaves only the entries whose files differ from the archive now.
    void keepOnlyChanged(PreparedRestore &record) const;

    // Per backup directory: the names already taken in it, and the bytes
    // it holds. Both exist to keep a save linear in the number of files
    // it backs up rather than quadratic.
    //
    // A save backing up 200 rekordbox analysis files hits both. Every one
    // of them is named ANLZ0000.EXT -- only the containing directory
    // differs -- so the clash guard used to stat the destination once per
    // already-taken name, 20,000 stats on removable media for 200 files.
    // And the byte total was recomputed by walking the whole directory
    // after every single call.
    //
    // Seeded from disk the first time a directory is touched, so this
    // stays correct for a store pointed at backups an earlier run made.
    // Cached so a record's size is accumulated as it grows rather than
    // recomputed by walking the directory after every append.
    // takenNames is gone with the loose layout: a zip entry name carries
    // the whole relative path, so two files called ANLZ0000.EXT cannot
    // collide and there is nothing left to disambiguate.
    struct DirectoryState
    {
        std::uint64_t sizeBytes = 0;
    };
    DirectoryState &stateFor(const std::filesystem::path &dir);

    std::map<std::string, DirectoryState> m_directoryState;
};

}  // namespace seabass::infrastructure::backup
