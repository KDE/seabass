// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <string_view>
#include <vector>

namespace seabass::infrastructure
{

struct FileHolders;

// Atomically (same-directory temp file + rename) and durably (the temp
// file is fsync'd / FlushFileBuffers'd before the rename; the
// containing directory is fsync'd after the rename on POSIX -- the
// standard "durable rename" pattern) replaces the file at `path` with
// `data`. Works whether or not a file already exists at `path` -- no
// partial/truncated file is ever visible there, and a crash right after
// this returns true can't lose the write to a write-back cache, which
// matters for this project's actual medium: a USB stick that can be
// pulled at any moment.
//
// Returns false, leaving whatever was at `path` before (if anything)
// completely untouched, if the write, fsync, or rename failed.
//
// Windows refuses to replace a file somebody has open (a virus scanner,
// Explorer, a read of our own). There the replace is tried again for
// ReplaceRetryFor (#271), see WhenOpen and neverWaitOnThisThread().
enum class WhenOpen {
    // Try again, and stop when the file was changed meanwhile: the new
    // content was made from what it held before.
    Wait,
    // Fail at once: a cache, which is not worth holding anything up for.
    Fail,
};
//
// `mayReplace` is asked right before every try to replace the target, the
// first one too, with the new content already written beside it. Given,
// it alone says whether the target changed during a wait; without it a
// target whose size or time moved meanwhile is left alone.
enum class MayReplace {
    Yes,
    // Not now: counts as a try that failed.
    NotNow,
    // The same, because the target could not be looked at (whyNotWritten()).
    CannotTell,
    // Another program changed the target: stop.
    Changed,
};
bool writeFileDurablyAtomic(const std::string &path, const std::string &data, WhenOpen whenOpen = WhenOpen::Wait,
                            const std::function<MayReplace()> &mayReplace = {});

constexpr std::chrono::milliseconds ReplaceRetryFor{5000};

// What the user is told when DeviceWriteErrorWatch::lostFlushes() is not 0
// (#542), wherever it happens.
inline constexpr const char *StickDidNotTakeEverything = "This USB Stick did not take everything written to it";

// Counts, while it lives, the durable writes under `folder`, on any thread,
// that landed, and those that the device answered with an I/O error (#364):
// not a full stick, a
// missing permission or a file that is open. On its own the number does not
// say that the device is failing: a stick that was pulled answers so too,
// and so does a damaged FAT. Errors on POSIX only; 0 on Windows. What SQLite
// writes into a database by itself is in neither number; what a save writes
// for itself (its backup, its notes) is in both.
class DeviceWriteErrorWatch
{
public:
    explicit DeviceWriteErrorWatch(std::string folder);
    ~DeviceWriteErrorWatch();
    DeviceWriteErrorWatch(const DeviceWriteErrorWatch &) = delete;
    DeviceWriteErrorWatch &operator=(const DeviceWriteErrorWatch &) = delete;
    std::size_t count() const { return m_count.load(); }
    std::size_t landed() const { return m_landed.load(); }
    // Of the flushes of a folder after a rename, and of the whole filesystem,
    // how many were not taken (an I/O error, or no room): the file has its
    // name and its new content for this computer, and nobody knows what the
    // stick has. The write itself answered true, since the old file is gone.
    std::size_t lostFlushes() const { return m_lostFlushes.load(); }
    // Whether one of them was for want of room.
    bool lostForRoom() const { return m_lostForRoom.load(); }

private:
    friend void noteLostFlush(const std::filesystem::path &path, const std::error_code &error) noexcept;
    friend void noteDeviceWriteError(const std::filesystem::path &path, const std::error_code &error) noexcept;
    friend void noteDurableWriteLanded(const std::string &path) noexcept;
    bool covers(const std::string &file) const;
    std::string m_prefix;
    std::atomic<std::size_t> m_count{0};
    std::atomic<std::size_t> m_landed{0};
    std::atomic<std::size_t> m_lostFlushes{0};
    std::atomic<bool> m_lostForRoom{false};
};
// Called by the durable writes; throws nothing, as a descriptor is open.
void noteDeviceWriteError(const std::filesystem::path &path, const std::error_code &error) noexcept;
void noteDurableWriteLanded(const std::string &path) noexcept;
void noteLostFlush(const std::filesystem::path &path, const std::error_code &error) noexcept;

// Why the last writeFileDurablyAtomic() on this thread failed, as far as
// the device said (#416): empty after one that landed, or one whose
// failure came with no reason. A caller that only gets false back tells a
// full stick by it.
std::error_code lastDurableWriteFailure() noexcept;
// A full device: no room, or the user's quota used up.
bool meansNoRoom(const std::error_code &error) noexcept;

// Tests: the errno a write or a flush of `path` fails with, 0 for none.
enum class DurableStep { Write, Flush };
using DurableStepFailureForTests = std::function<int(const std::string &path, DurableStep step)>;
void setDurableStepFailureForTests(DurableStepFailureForTests failure);

// The GUI thread says this of itself once: nothing is tried again there.
void neverWaitOnThisThread();
bool mayWaitOnThisThread();
// The same while one lives: for work beside a save, on a thread where
// nobody would be told what it waits for and Cancel would not end it.
class NeverWait
{
public:
    NeverWait();
    ~NeverWait();
    NeverWait(const NeverWait &) = delete;
    NeverWait &operator=(const NeverWait &) = delete;

private:
    bool m_outer;
};

// Whether somebody has `path` open, Seabass included, so that it cannot be
// replaced, moved or removed now. Windows only; false elsewhere, for a file
// that is not there, and for one this user may not open. A library file is
// asked about (whoHasOpen(), #520), never opened shared with nobody: where
// Windows can't tell, it counts as held. Safe to ask from a loop. `told`:
// where it asked whoHasOpen(), the answer, so that the holder's name takes no
// second question (#541); left empty where it did not.
bool fileIsHeldOpen(const std::string &path, std::optional<FileHolders> *told = nullptr);

// `attempt` (to move, remove or read `path`), again for ReplaceRetryFor
// while it fails and somebody has the file open. Returns its last answer.
// An attempt that first looks at other files, a database and its logs,
// names them in `alsoAsked`: one of them held is waited for as well.
bool retryWhileOpen(const std::string &path, const std::function<bool()> &attempt,
                    const std::vector<std::filesystem::path> &alsoAsked = {});

// Removes `path` through removeEntry(), and again as retryWhileOpen() does. A
// file another program wrote during the wait stays (lastReplaceFoundFileChanged()):
// `mayRemove` says so if given, asked before every try as a replace asks its
// `mayReplace`; without it the size and time do. A program that opens, writes
// and closes it within the milliseconds between that and the removal is not
// seen, nor is, at the first try with no `mayRemove`, one that wrote it before
// and only closes it then (FAT and exFAT under Windows). `failure` stays empty
// where no try was made: lastReplaceNote() and whyNotWritten() say why then.
bool removeWhileOpen(const std::string &path, std::string &failure, const std::function<MayReplace()> &mayRemove = {});

// `attempt` (to read `path`) at once, and only when that fails through
// retryWhileOpen(): most programs that have a file open let others read it.
// Off Windows nothing can tell that a file is held, so there a read that
// works on a later try always counts as a wait (openFileWaits()).
bool readWhileOpen(const std::string &path, const std::function<bool()> &attempt);

// Why the bytes of `path`, a file that is there, do not all come: the disk
// gives a read error, or stops short of the file's size (#295). Empty when
// they all come, and whenever it is something else or not known to be
// this: somebody has the file open, this user may not read it, it changed
// meanwhile. Reads the whole file, so it is asked only after a read of it
// failed. A stick taken out reads the same: the caller looks for that.
std::string damageReading(const std::string &path);

// How many tries have failed for an open file in the functions above and in
// the durable writes, on this thread: one seen open, or one that worked on a
// later try. A try that fails for another reason, and fails again, does not
// count. Grown since it was last asked, time has passed in which another
// program may have written the stick.
std::uint64_t openFileWaits();

// While one lives, a file found open on this thread is tried again past
// ReplaceRetryFor (WhenOpen::Fail apart) for as long as `keepWaiting` says
// so; it is asked at every try. A no after a yes in the same wait ends it
// at that try. A no from the first try on leaves the wait its
// ReplaceRetryFor, and so does any no while a PuttingBack lives. Once the
// file is done with, or given up on, `over` is called.
class WaitForOpenFiles
{
public:
    WaitForOpenFiles(std::function<bool(const std::string &path)> keepWaiting, std::function<void()> over);
    ~WaitForOpenFiles();
    WaitForOpenFiles(const WaitForOpenFiles &) = delete;
    WaitForOpenFiles &operator=(const WaitForOpenFiles &) = delete;

private:
    friend struct OpenFilesWait;
    std::function<bool(const std::string &path)> m_keepWaiting;
    std::function<void()> m_over;
    const WaitForOpenFiles *m_outer;
};

// Watches this thread's waits for an open file while it lives: what
// another program changes meanwhile is not to be written over or removed.
// A wait is what follows a first try that failed, whatever the reason.
class OpenFileWaitWatcher
{
public:
    OpenFileWaitWatcher();
    virtual ~OpenFileWaitWatcher();
    OpenFileWaitWatcher(const OpenFileWaitWatcher &) = delete;
    OpenFileWaitWatcher &operator=(const OpenFileWaitWatcher &) = delete;

    virtual void begins(const std::vector<std::string> &files) = 0;
    // False when the stick went, and a missing file is nobody's change.
    virtual bool stickIsThere() const = 0;
    // Before every further try; true, and it is not made. `seen`: the
    // replace itself has seen that its target changed, with the stick there.
    virtual bool changed(bool seen) = 0;
    // Asked right before that try. False while the stick is away, or is
    // not known to be the same one: the try counts as failed.
    virtual bool mayTry() const = 0;
    // `done`: the last try worked, so `files` are Seabass's work now.
    virtual void ends(bool done) = 0;
    // `log` lies beside a database another program wrote, and is of the one
    // before that: it could not be moved out of SQLite's reach yet. Not
    // `sure`: it may be, or that program's own. It stays, and that is said.
    virtual void olderLogStayed(const std::string &log, bool sure) { (void)log; (void)sure; }
    // Whether another program was seen to write `file` since the save began.
    virtual bool changedByAnother(const std::string &file) const { (void)file; return false; }
    // Whether that is not proven: another program had `file` open and may
    // have changed it (#543).
    virtual bool onlyMayHaveChanged(const std::string &file) const { (void)file; return false; }

private:
    OpenFileWaitWatcher *m_outer;
};

// For a caller that found outside a wait that another program changed
// `files`: told to this thread's OpenFileWaitWatcher as if in one, and
// lastReplaceNote() says it.
void noteChangedByAnother(const std::vector<std::string> &files);
// Told to the same watcher: OpenFileWaitWatcher::olderLogStayed().
void noteOlderLogStayed(const std::string &log, bool sure = true);
// Asked of the same watcher: OpenFileWaitWatcher::changedByAnother(). For a
// first look at a log, which cannot tell by itself what an earlier one saw.
bool knownChangedByAnother(const std::string &file);

// While one lives, what this thread replaces, moves or removes puts the
// stick back as it was.
class PuttingBack
{
public:
    PuttingBack();
    ~PuttingBack();
    PuttingBack(const PuttingBack &) = delete;
    PuttingBack &operator=(const PuttingBack &) = delete;

private:
    bool m_outer;
};
bool puttingBackOnThisThread();

// Called by retryWhileOpen() with its file, and again while that is open,
// and by a save that finds a file open before it starts: Seabass's own
// player lets go of it. Must not wait. Set before any thread writes.
std::function<void(const std::string &path)> &letGoOfFile();

// After a write or an attempt above returned false on this thread: whether
// that was because of another program, which had the file open to the end
// or changed it while Seabass waited, or left something at the temporary
// name (what Seabass wrote taken away, or a link or folder there before it
// wrote: lastReplaceNote() names that name).
bool lastReplaceFoundFileOpen();
// Of the two, that the other program changed it.
bool lastReplaceFoundFileChanged();
// " (another program has it open)", that it changed it, or what is in the
// way at the temporary name; nothing for any other failure. For the end of a message that names the file.
std::string lastReplaceNote();
// Right after a write on this thread failed: why, in plain words, for a
// message that names the file.
std::string whyNotWritten();
// Whether that is that it could not be looked at first: a moment later it
// may be.
bool notWrittenForWantOfALook();
// Nothing was put over a file because it could not be looked at first.
void noteCouldNotLook();
// For a step that may fail before it writes anything: whyNotWritten() and
// lastReplaceNote() say nothing of an earlier file then.
void forgetWhyNotWritten();

// For tests: whether somebody has the file open. It is then refused as
// Windows refuses it.
std::function<bool(const std::string &path)> &fileIsOpenForTesting();

// writeFileDurablyAtomic() without its last step: the file is written,
// flushed and renamed into place, and the directory is left unflushed.
// For two files in one directory written straight after each other (a
// track's .EXT and .DAT): the second one's writeFileDurablyAtomic()
// flushes the directory, and with it both renames, one fsync on the
// stick fewer per pair. Until then the rename may not survive a pull:
// the caller holds a PendingDirectorySync for `path` and lets it go only
// once a durable write into the same directory has returned.
bool writeFileDurablyAtomicDirectoryLater(const std::string &path, const std::string &data);

// The directory flush writeFileDurablyAtomicDirectoryLater() left out,
// owed until covered() says a later durable write in the same directory
// has done it. Every other way out (an exception, an early return, a
// restore that failed) flushes it here, so the rename is never left to
// the kernel.
class PendingDirectorySync
{
public:
    explicit PendingDirectorySync(std::string filePath);
    ~PendingDirectorySync();
    PendingDirectorySync(const PendingDirectorySync &) = delete;
    PendingDirectorySync &operator=(const PendingDirectorySync &) = delete;

    // `laterPath` was written with writeFileDurablyAtomic() after the
    // pending file. Covers it only when the two share a directory;
    // otherwise the flush is still owed and still happens here.
    void coveredBy(const std::string &laterPath);

private:
    std::string m_filePath;
    bool m_owed = true;
};

// Told the bytes each durable write on this thread puts in place
// (writeFileDurablyAtomic(), copyFileDurablyAtomic(), DeferredDurableWrites):
// a save keeps a digest of them, so Undo Last Save can compare the files
// later without reading them back at the end of the save (#413).
class DurableWriteObserver
{
public:
    virtual ~DurableWriteObserver() = default;
    // Before the write: what the observer keeps of `data`.
    virtual std::string digest(const std::string &path, std::string_view data) = 0;
    // Once `path` holds those bytes at its name.
    virtual void landed(const std::string &path, const std::string &digest) = 0;
    // `path` was changed in place, not through a durable write (SQLite
    // settling a database's sidecars into it), and now holds bytes of
    // this whole SHA-256 (hex).
    virtual void settled(const std::string &path, const std::string &whole)
    {
        (void)path;
        (void)whole;
    }
    // `path` is about to be written another way than by a durable write:
    // whether that works or not, it may not be as it was.
    virtual void mayBeWritten(const std::string &path) { (void)path; }
};

// For a change made in place, outside the durable writes: tells this
// thread's observer, if any, what `path` holds now.
// observingDurableWrites() says whether anyone listens (the hash is not
// worth reading otherwise).
bool observingDurableWrites();
void noteSettledInPlace(const std::string &path, const std::string &whole);
void noteMayBeWritten(const std::string &path);

// While it lives, `observer` is told this thread's durable writes.
class ObservedDurableWrites
{
public:
    explicit ObservedDurableWrites(DurableWriteObserver *observer);
    ~ObservedDurableWrites();
    ObservedDurableWrites(const ObservedDurableWrites &) = delete;
    ObservedDurableWrites &operator=(const ObservedDurableWrites &) = delete;

private:
    DurableWriteObserver *m_outer;
};

enum class FilesystemFlush;

// Told of every close behind closeLater() that failed while it lives, for
// the files under `root` and those named with add(). For a writer whose
// files are flushed together after their closes: a file that could not be
// closed is in doubt, and the flush has to say so. Two sticks written at
// once each have their own, so one's failure neither stops the other nor
// is used up by it. By full path, compared as text, and not by device: a
// pulled stick's folder is on another device by then, or on none.
//
// What a close can say at all depends on the filesystem. On vfat, exFAT and
// ext4 under Linux it says nothing: close() answers only what a filesystem's
// flush operation does, and these have none (fat_file_release() drops what
// its own flush answered). A write such a stick lost is said by syncfs() or
// fsync(), which every flush here asks after the closes. A filesystem that
// has the operation (FUSE, a network drive) may say it at the close, and
// need not say it again; this is where that is kept. So is a lost write that
// another writer's flush was told of, fsyncDirectoryContaining() on a FAT
// stick or flushFilesystemOfChecked(): Linux says it once.
class LateCloses
{
public:
    explicit LateCloses(const std::string &root = {});
    ~LateCloses();
    LateCloses(const LateCloses &) = delete;
    LateCloses &operator=(const LateCloses &) = delete;

    // `file` as well, by the name closeLater() is given for it.
    void add(const std::string &file);
    // Returns once each of its files handed over so far is closed. Not kept
    // waiting by another stick's, unless those hold every closing thread.
    void wait() const noexcept;
    // The first failure, and the file it was; empty when there was none. It
    // stays: asked again, it says the same.
    std::error_code failure(std::string *file = nullptr) const;

    struct Told;

private:
    friend FilesystemFlush flushFilesystemOfChecked(const std::string &path, std::error_code &error,
                                                    const LateCloses *closes);
    std::unique_ptr<Told> m_told;
};

// Many files made durable together instead of one by one. Each write()
// puts the bytes under a temp name beside the file and flushes nothing;
// commit() flushes the filesystem once for all of them, then renames each
// into place and flushes each folder once. Six flushes a file become two
// or three for the whole batch, which is what a save that writes an image
// per track can afford on a disk where a flush takes 10 ms.
//
// The same promise as writeFileDurablyAtomic() at each name: until
// commit() has flushed them, nothing is at the name but what was there
// before (a temp is never renamed unflushed), so a pull or a crash leaves
// at most a stray temp. Flushed means past the device's write cache too:
// Linux's syncfs() writes the data out but sends no cache flush on vfat or
// exFAT, so after it commit() also fsyncs one file per filesystem, which
// does (fat_file_fsync()). After the renames the folders are flushed, and
// a folder that cannot be fails the commit: the names are durable only
// through it. What it does not promise is the order: every file
// of the batch becomes visible together, at commit(), not one by one. A
// caller that names a file somewhere else (a database row) commits the
// batch before it commits that.
//
// A batch that is not committed takes its temps away (discard(), and the
// destructor), so a save that fails leaves nothing of it behind.
class DeferredDurableWrites
{
public:
    DeferredDurableWrites();
    ~DeferredDurableWrites();
    DeferredDurableWrites(const DeferredDurableWrites &) = delete;
    DeferredDurableWrites &operator=(const DeferredDurableWrites &) = delete;

    // Writes `data` under the temp name of `path`. False, with the temp
    // gone, if the write failed. A `path` already in the batch is kept as
    // it was (true): a batch holds one file per name.
    bool write(const std::string &path, const std::string &data);
    // Whether `path` is in the batch, written and not yet renamed.
    bool pending(const std::string &path) const;
    // How many files the batch holds.
    std::size_t size() const;
    // Takes away the temps of every file after the first `count`, in the
    // order they were written: what a change that was rolled back wrote.
    void keepFirst(std::size_t count);
    // Takes away every temp.
    void discard();
    // Makes every file durable at its name. False, with `error` saying
    // what could not be written and why, when a flush, a close, a rename
    // or a folder flush failed; then every temp is gone, and a file of the
    // batch is at its name only if it was flushed whole before its rename.
    // Taking those away is the caller's rollback.
    bool commit(std::string &error);

private:
    struct Entry
    {
        std::string path;
        std::string temp;
        std::uint64_t size = 0;  // what was written to `temp` (#535)
        // Who is told once it is in place, and what of its bytes.
        DurableWriteObserver *observer = nullptr;
        std::string digest;
    };
    std::vector<Entry> m_entries;
    LateCloses m_lateCloses;
};

// Appends `data` to the file at `path`, creating it if needed, and
// makes it durable before returning: the write goes through O_APPEND
// (so a second process appending to the same file cannot overwrite this
// line) and is fsync'd, and a file this call created also gets its
// directory entry flushed. Returns false if any of that failed.
//
// For the append-only records this project keeps ON a stick, where the
// medium can be pulled between the write and the page cache reaching
// it: a line saying an audio file has been orphaned is worth nothing if
// the catalog edit is durable and the line is not.
bool appendToFileDurably(const std::string &path, const std::string &data);

// Same guarantee as writeFileDurablyAtomic(), but the new content comes
// from an existing file (sourcePath) instead of an in-memory buffer --
// for replacing a database file with a modified scratch copy of itself,
// where reading the whole thing into one std::string first and reusing
// the tested primitive above is simpler than a second streaming-copy
// implementation, and these files (library metadata, not embedded
// audio) are small enough that holding the whole thing in memory isn't
// a concern. Returns false, leaving targetPath untouched, if sourcePath
// can't be read.
//
// `mayReplace` as for writeFileDurablyAtomic().
bool copyFileDurablyAtomic(const std::string &sourcePath, const std::string &targetPath,
                           WhenOpen whenOpen = WhenOpen::Wait, const std::function<MayReplace()> &mayReplace = {});

// The second half of the durable-rename pattern on its own: fsync the
// directory that contains `filePath`, so a rename/create/unlink of that
// entry survives a crash. No-op on Windows (MoveFileEx-based renames have
// no equivalent gap). Exposed for callers that do their own rename -- the
// stick backup's compaction replaces a multi-GB archive by rename and
// cannot go through writeFileDurablyAtomic()'s in-memory buffer.
//
// On FAT under Linux the whole filesystem is flushed first (syncfs()): a
// rename there makes a new entry, of 0 bytes, and the kernel fills it in up
// to half a minute later. The folder's fsync alone writes that empty entry
// out, or, over a file that was there, the old entry with its space already
// given up. The file's own fsync would fill it in, but a file moved out of
// a folder just made could then keep its old name on the stick as well.
//
// False, with `error` (when given) saying why, if the folder could not be
// opened or flushed. A filesystem that takes no flush of a folder at all is
// no failure (#532). Most callers flush the folder as a last step and go
// on either way; a DeferredDurableWrites batch, whose renames are durable
// only through this flush, fails on it.
bool fsyncDirectoryContaining(const std::string &filePath, std::error_code *error = nullptr);

// The same once for each folder that holds one of `filePaths`: for files
// just renamed, given under their old and their new names. False, with why
// for the first, if any of them failed; the others are flushed all the same.
bool fsyncDirectoriesContaining(const std::vector<std::string> &filePaths, std::error_code *error = nullptr);

// For tests only: asked with the folder before each folder flush above; a
// non-empty answer fails that flush with it, an empty one lets it run.
// {} takes it away again. Set only while no save runs.
using DirectorySyncFailureForTests = std::function<std::error_code(const std::string &folder)>;
void setDirectorySyncFailureForTests(DirectorySyncFailureForTests failure);

// For tests only, Linux: the steps of a folder flush. Asked IsFat, anything
// but 0 makes it one on FAT; told Filesystem and Folder after the real
// flush, an error number fails it with that. {} takes it away again. Set
// only while no save runs.
enum class FolderFlushStep { IsFat, Filesystem, Folder };
using FolderFlushForTests = std::function<int(FolderFlushStep step, const std::string &folder)>;
void setFolderFlushForTests(FolderFlushForTests flush);

// For tests only: told the file each time a DeferredDurableWrites batch
// flushes one of its files on its own, before the flush. {} takes it away
// again. Set only while no save runs.
using FileFlushObserverForTests = std::function<void(const std::string &file)>;
void setFileFlushObserverForTests(FileFlushObserverForTests observer);

// Writes out everything still pending for the filesystem `path` is on, and
// returns once it is on the device. The durable writes above each flush
// their own file, but a save also writes things that are not worth an
// fsync apiece and are megabytes together: the backup archive, the log,
// the caches. Left to the kernel, those were written when the stick was
// unmounted, which is where the DJ then waited, with no progress and no
// idea why eject took half a minute. Asked for at the end of a save
// instead, under "Committing changes to the stick". False where the
// platform offers no such call (Windows without elevation) or it failed;
// nothing depends on the answer.
bool flushFilesystemOf(const std::string &path);

// The same flush, for a caller that must tell "this platform offers no
// such call" (Windows: nothing was asked, nothing failed) from "the call
// failed" (the data may not be on the device). On Failed, `error` holds
// what the system said.
enum class FilesystemFlush { Done, Unsupported, Failed };
// With `closes`, whose files are on that filesystem, only those are waited
// for first, and a close of theirs that failed is a Failed too: every writer
// that hands files over before a flush passes it.
FilesystemFlush flushFilesystemOfChecked(const std::string &path, std::error_code &error,
                                         const LateCloses *closes = nullptr);

// Puts files written without a flush apiece on the device, and what was
// removed or renamed under `root` with them: each filesystem among `root`
// and the files' folders flushed once (on Linux with one file of it, or
// the folder, flushed after, for the device's write cache, which syncfs()
// leaves alone on vfat and exFAT), and where the platform has no flush of
// a whole filesystem (Windows) each file on its own. For a writer that
// writes thousands of small files and says "done" only once they are all
// on the stick: a constant number of flushes, not one per file or folder.
// False, with `error` naming what could not be flushed and why. `closes` as
// for flushFilesystemOfChecked().
bool flushWrittenFiles(const std::string &root, const std::vector<std::string> &files, std::string &error,
                       const LateCloses *closes = nullptr);

// For tests only: stands in for the system's flush, answering as
// flushFilesystemOfChecked() does. {} puts the real one back. Set only
// while no save runs.
using FilesystemFlushForTests = std::function<FilesystemFlush(const std::string &path, std::error_code &error)>;
void setFilesystemFlushForTests(FilesystemFlushForTests flush);
// Closing a file that was written costs a tenth of a second on a FAT stick
// mounted with "flush", which is how desktops mount removable vfat: the
// kernel sleeps in the closing thread at the last close of a writable file.
// An import writes about a dozen files per track, so on an XDJ-RX2's FAT32
// stick the closes alone were more than a second per track, one after the
// other. So a durable write that has flushed its file hands the descriptor
// here and goes on: a few threads close them, and their sleeps overlap.
//
// Nothing a reader can see depends on the close. The data is on the stick
// before the descriptor comes here (fsync), the rename that follows works
// on an open file, and the name is never whole before the rename. What
// does depend on it is unmounting, which an open file refuses, so every
// holder of the stick's write lock waits for the closes when it lets go
// (StickWriteLock), and so do flushFilesystemOf() and the unmount itself.
//
// POSIX only. A Windows handle that is still open keeps a rename and a
// delete out, so Windows closes where it always did. Never for an SQLite
// file: a close drops every POSIX lock this process holds on the file,
// including SQLite's own, from any descriptor.
//
// The closing threads and their queue are shared by every stick: one that
// hangs at eight closes, or has 64 files queued, still holds up a writer to
// another, and so does a lock's release, which waits for every close (its
// file does not say which stick it is for). LateCloses::wait() is the one
// wait that is a stick's own.
//
// `fd` is a file already flushed, or one of a DeferredDurableWrites batch,
// a restore or an import, which flush it later, after the closes, with `name` its path (the name
// it will have, if it is a temp) and `firstBytes` the start of what it
// holds. An SQLite file by either is closed here and now.
#if !defined(_WIN32)
void closeLater(int fd, const std::string &name, std::string_view firstBytes);
#endif
// Starts the threads behind closeLater(). Call it from main(), on the
// thread that starts the process and before any work is lowered: threads
// take their maker's priority, and else the first closeLater() starts them,
// perhaps from a lowered analysis worker. Never throws. A no-op on Windows.
void startDeferredCloses() noexcept;
// Returns once every descriptor handed to closeLater() so far is closed.
// Never throws. A no-op on Windows.
void drainDeferredCloses() noexcept;
// How many descriptors are handed over and not yet closed.
std::size_t deferredClosesPending();
// For tests: every close waits this long first, so that one still pending
// can be seen. Zero, the default, for no wait.
void setDeferredCloseDelayForTesting(unsigned milliseconds);
// For tests: asked with the name before each close behind closeLater(); an
// errno it answers is what that close then fails with (the file is closed all
// the same). {} takes it away again.
void setDeferredCloseFailureForTesting(std::function<int(const std::string &name)> failure);

// A wait on the deferred closes (a writer blocked because 64 descriptors are
// queued, or a drain) that lasts longer than a slice (5 s) says so, again
// after every slice: how long, the queue and the closes running, and the
// files they are closing. Said on stderr; for a test, the observer gets the
// text instead and the slice can be shorter. #144: a save that stops for
// good must name where.
void setDeferredWaitSliceForTesting(unsigned milliseconds);
void setDeferredCloseStallObserverForTesting(std::function<void(const std::string &)> observer);

// Whether `path` names one of rekordbox's analysis files: a name ending in
// .DAT, .EXT or .2EX, in any case. Where they sit is not asked: a false
// match only costs a cached analysis being read again.
bool isAnalysisFilePath(const std::string &path);
// Whether `path` names an export.pdb (the last name, in any case). Its
// writes are noted too, for what is kept by the pdb's time and size (gui::
// RowWaveformService's index), though it is not an analysis file.
bool isExportPdbPath(const std::string &path);
// Whether `path` names an Engine library's Database2/m.db (either slash, any
// case). Noted like an export.pdb, for what is kept by its time and size.
bool isEngineDbPath(const std::string &path);
// The one place every write of an analysis file in this process is told,
// so that what is kept of an analysis on the computer (gui::
// TrackAnalysisCache) never outlives the file. writeFileDurablyAtomic()
// and copyFileDurablyAtomic() call it for every analysis file they
// replace, which covers every writer of one in src/ (the test
// analysis_file_writers_test lists the others that write files, and fails
// for one it does not know); a writer that places a file some other way
// calls it itself. A cache cannot rely on the file's time for this: FAT
// keeps it to two seconds, and a rewrite of the same size inside one step
// looks like the file it replaced.
void noteAnalysisFileWritten(const std::string &path);
// How many analysis file writes have been noted in this process: a reader
// that remembers the number sees whether any write came since.
std::uint64_t analysisFileWriteSerial();

// How many noted paths are held for readers that have not taken them. A
// write noted past this many forgets them all, and every reader that had
// not taken them is told that anything may have changed. A full stick
// restore writes more analysis files than this, and after it nothing
// kept of the stick's analyses is worth keeping anyway.
constexpr std::size_t AnalysisFileWritesHeld = 20000;
// The paths held right now, for the test.
std::size_t analysisFileWritesHeldNow();

// A reader of the analysis file writes noted in this process. Every
// reader is handed every write noted from the start of the process (a
// cache made late still forgets what was written before it), each
// once, or where some of them are no longer held, told that anything
// may have changed. A path is held until every reader alive has taken
// it, and never more than AnalysisFileWritesHeld paths in all, readers
// alive or not.
class AnalysisFileWriteReader
{
public:
    AnalysisFileWriteReader();
    ~AnalysisFileWriteReader();
    AnalysisFileWriteReader(const AnalysisFileWriteReader &) = delete;
    AnalysisFileWriteReader &operator=(const AnalysisFileWriteReader &) = delete;

    struct Writes
    {
        // In the order they were noted.
        std::vector<std::string> paths;
        // Writes this reader had not taken were forgotten (the cap, or
        // other readers took them before this one existed): any analysis
        // file may have changed.
        bool everything = false;
    };
    // Whether a write was noted that take() has not handed over: one
    // atomic read, no lock.
    bool behind() const;
    // The writes noted since the last take(), and lets go of them.
    Writes take();

private:
    // The serial up to which this reader has taken the writes.
    std::uint64_t m_seen = 0;
};

}  // namespace seabass::infrastructure
