// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#endif
#include <cstdio>
#if !defined(_WIN32)
#include <fcntl.h>
#endif
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <system_error>
#include <string>
#include <utility>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/long_paths.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/work_counters.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure;
namespace fs = std::filesystem;

namespace
{

std::string readFile(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void writeFile(const fs::path &p, const std::string &content)
{
    std::ofstream out(p, std::ios::binary);
    out << content;
}

}  // namespace

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_durable_file_write_test";
    fs::remove_all(root);
    fs::create_directories(root);

    // Replaces an existing target's content, and leaves no temp file behind.
    {
        fs::path target = root / "target.db";
        writeFile(target, "old content");
        fs::path source = root / "new1.db";
        writeFile(source, "new content, replacing the old");

        bool ok = copyFileDurablyAtomic(seabass::pathToUtf8(source), seabass::pathToUtf8(target));
        assert(ok);
        assert(readFile(target) == "new content, replacing the old");

        int strayTempFiles = 0;
        for (const auto &entry : fs::directory_iterator(root)) {
            if (seabass::pathToUtf8(entry.path().filename()).find(".tmp-") != std::string::npos) {
                strayTempFiles++;
            }
        }
        assert(strayTempFiles == 0);
        std::cout << "case 1 (replaces existing target, no leftover temp file) OK\n";
    }

    // Target doesn't exist yet -- first-time create case.
    {
        fs::path target = root / "brand_new.db";
        fs::path source = root / "new2.db";
        writeFile(source, "first write");

        bool ok = copyFileDurablyAtomic(seabass::pathToUtf8(source), seabass::pathToUtf8(target));
        assert(ok);
        assert(readFile(target) == "first write");
        std::cout << "case 2 (target didn't exist yet) OK\n";
    }

    // Source doesn't exist -- target (if any) is left completely untouched.
    {
        fs::path target = root / "untouched.db";
        writeFile(target, "must survive");

        bool ok = copyFileDurablyAtomic(seabass::pathToUtf8(root / "does_not_exist.db"), seabass::pathToUtf8(target));
        assert(!ok);
        assert(readFile(target) == "must survive");
        std::cout << "case 3 (missing source leaves target untouched) OK\n";
    }

    // Simulates the real crash scenario this function exists for: a
    // previous run wrote (or was writing) the ".tmp-seabass-write" file
    // and never got to fsync/rename before the stick was pulled or the
    // process died, leaving that stale/partial temp file behind. The
    // *next* run must not get confused by it -- writeFileDurablyAtomic()
    // opens its temp path with O_TRUNC, so it should just overwrite the
    // garbage and complete correctly, leaving both a correct target and
    // no leftover temp file, exactly as if the stale file had never
    // existed.
    {
        fs::path target = root / "recovers_from_stale_temp.db";
        writeFile(target, "old content");
        fs::path staleTemp = fs::path(target).concat(".tmp-seabass-write");
        writeFile(staleTemp, "garbage left over from a previous interrupted write, wrong length too");
        assert(fs::exists(staleTemp));

        bool ok = writeFileDurablyAtomic(seabass::pathToUtf8(target), "correct new content");
        assert(ok);
        assert(readFile(target) == "correct new content");
        assert(!fs::exists(staleTemp));  // consumed by the write, not left behind again
        std::cout << "case 4 (recovers cleanly from a stale temp file left by a previous interrupted write) OK\n";
    }

    // The core safety property, forced rather than just architecturally
    // argued: if the write to the temp file can't even be attempted
    // (simulated here via a read-only containing directory, standing in
    // for "disk full"/"pulled mid-write"/any failure before the atomic
    // rename), the target's existing content must survive completely
    // untouched -- not truncated, not partially overwritten, not
    // deleted -- since the real target is never opened at all until the
    // rename that only happens after a fully-successful temp-file write.
#ifndef _WIN32
    {
        fs::path lockedDir = root / "locked_for_write";
        fs::create_directories(lockedDir);
        fs::path target = lockedDir / "protected.db";
        writeFile(target, "must survive an impossible write");
        fs::permissions(lockedDir, fs::perms::owner_read | fs::perms::owner_exec);

        bool ok = writeFileDurablyAtomic(seabass::pathToUtf8(target), "this must never land");

        fs::permissions(lockedDir, fs::perms::owner_all);  // restore so cleanup can remove it below

        assert(!ok);
        assert(readFile(target) == "must survive an impossible write");
        std::cout << "case 5 (temp-file write impossible -> target survives completely untouched) OK\n";
    }
#endif

    // copyFileDurablyAtomic refuses a source it cannot read WHOLE, and
    // leaves the target alone.
    //
    // It used to do `buffer << in.rdbuf()` and then `if (in.bad())`,
    // which cannot fire: extraction through the streambuf never touches
    // the ifstream's state bits. Measured on both platforms -- a damaged
    // stick on libstdc++ gave 131072 of 274432 bytes with bad=0 fail=0
    // eof=0, and a refused read on libc++ gave 0 bytes with the same
    // three clear. So a half-read file was written durably and
    // atomically over the target and the call returned true, against a
    // header promising the opposite. Its two callers are the rollback
    // putting a checkpoint back and the commit of a scratch-built
    // catalog onto the stick.
    //
    // Provoked with a source the kernel refuses to read rather than with
    // damaged media: a directory. Verified to fail against the original
    // implementation, which returned true and wrote an empty file over
    // the target.
    //
    // What it does NOT reach, stated so nobody reads more into it: this
    // takes the branch where fs::file_size ITSELF fails. The other
    // branch -- a size that reads fine and a body that stops halfway,
    // which is what a dying stick actually does -- cannot be provoked
    // here without damaged media. It was measured by hand on one
    // (131072 of 274432 bytes, every state bit clear) and that
    // measurement is the evidence for the comparison in the function.
    // If anyone gets a damaged volume onto a test machine, this is the
    // case to extend.
    {
        const fs::path target = root / "copy-target.db";
        writeFileDurablyAtomic(seabass::pathToUtf8(target), "the good database");
        const fs::path unreadable = root / "a-directory";
        fs::create_directories(unreadable);

        const bool ok = copyFileDurablyAtomic(seabass::pathToUtf8(unreadable), seabass::pathToUtf8(target));
        assert(!ok && "a source that cannot be read whole must be refused");
        assert(readFile(target) == "the good database" && "and the target must be untouched");
        std::cout << "case 6 (a source that cannot be read whole -> refused, target survives) OK\n";
    }

    // The other half, without which case 6 would hold for a function
    // that had simply stopped copying anything.
    {
        const fs::path source = root / "copy-source.db";
        const fs::path target = root / "copy-target-2.db";
        writeFileDurablyAtomic(seabass::pathToUtf8(source), "bytes worth copying");
        assert(copyFileDurablyAtomic(seabass::pathToUtf8(source), seabass::pathToUtf8(target)));
        assert(readFile(target) == "bytes worth copying");
        std::cout << "case 6b (a readable source still copies) OK\n";
    }

    // The whole filesystem: what a save leaves for the kernel (the backup
    // archive, the log) is written out on request, not at eject.
#if !defined(_WIN32)
    {
        assert(seabass::infrastructure::flushFilesystemOf(seabass::pathToUtf8(root)));
        assert(!seabass::infrastructure::flushFilesystemOf(seabass::pathToUtf8(root / "no" / "such" / "place")));
        std::cout << "case 7 (the filesystem a path is on can be flushed, and a missing path says no) OK\n";
    }
#endif

    // The checked flush tells "failed" from "not offered": a failed final
    // flush fails Create Engine Library's copy, Windows having none does not.
    {
        using seabass::infrastructure::FilesystemFlush;
        std::error_code error;
        const FilesystemFlush missing =
            seabass::infrastructure::flushFilesystemOfChecked(seabass::pathToUtf8(root / "no" / "such" / "place"), error);
#if defined(_WIN32)
        assert(missing == FilesystemFlush::Unsupported && !error);
#else
        assert(missing == FilesystemFlush::Failed && error && "a failed flush says so, and why");
        assert(seabass::infrastructure::flushFilesystemOfChecked(seabass::pathToUtf8(root), error)
                   == FilesystemFlush::Done
               && !error);
#endif
        std::cout << "case 7b (a failed flush is told apart from one the platform does not offer) OK\n";
    }

    // 8. A write whose directory flush is left for later: the file is in
    //    place at once, the directory is flushed exactly once, either by
    //    the next durable write into the same directory or by the pending
    //    flush itself when nothing covers it.
    {
        auto &counters = WorkCounters::instance();
        const fs::path dir = root / "pair";
        fs::create_directories(dir);
        const std::string ext = seabass::pathToUtf8(dir / "ANLZ0000.EXT");
        const std::string dat = seabass::pathToUtf8(dir / "ANLZ0000.DAT");

        // Covered: two files, one directory flush.
        counters.reset();
        {
            PendingDirectorySync pending(ext);
            assert(writeFileDurablyAtomicDirectoryLater(ext, "ext bytes"));
            assert(readFile(dir / "ANLZ0000.EXT") == "ext bytes");
            assert(counters.snapshot().directorySyncs == 0 && "the first file leaves the directory alone");
            assert(writeFileDurablyAtomic(dat, "dat bytes"));
            pending.coveredBy(dat);
        }
        assert(counters.snapshot().durableFileWrites == 2);
        assert(counters.snapshot().directorySyncs == 1 && "the second file's flush covers both");

        // Not covered (the second write never came): flushed on the way out.
        counters.reset();
        {
            PendingDirectorySync pending(ext);
            assert(writeFileDurablyAtomicDirectoryLater(ext, "ext bytes again"));
            assert(counters.snapshot().directorySyncs == 0);
        }
        assert(counters.snapshot().directorySyncs == 1 && "a pending flush nothing covered happens anyway");

        // A write in another directory covers nothing.
        counters.reset();
        {
            const fs::path elsewhere = root / "elsewhere";
            fs::create_directories(elsewhere);
            PendingDirectorySync pending(ext);
            assert(writeFileDurablyAtomicDirectoryLater(ext, "ext bytes once more"));
            const std::string other = seabass::pathToUtf8(elsewhere / "ANLZ0000.DAT");
            assert(writeFileDurablyAtomic(other, "dat bytes"));
            pending.coveredBy(other);
            assert(counters.snapshot().directorySyncs == 1);
        }
        assert(counters.snapshot().directorySyncs == 2 && "another directory's flush is not this one's");
        std::cout << "case 8 (a directory flush left for later happens exactly once) OK\n";
    }

#if defined(__linux__)
    // On FAT a renamed file's entry is empty until the filesystem is flushed
    // (#542): flushed once the file has its name, then the folder.
    {
        using seabass::infrastructure::FolderFlushStep;
        using seabass::infrastructure::setFolderFlushForTests;
        const fs::path dir = root / "fat";
        fs::create_directories(dir);
        const std::string folder = seabass::pathToUtf8(dir);
        const fs::path library = dir / "export.pdb";
        const std::string libraryPath = seabass::pathToUtf8(library);
        writeFile(library, "old");
        std::string steps;
        bool fat = true;
        int lost = 0;
        int folderSays = 0;
        std::string expected = "new";
        const auto watch = [&](FolderFlushStep step, const std::string &asked) {
            assert(asked == folder);
            if (step == FolderFlushStep::IsFat) {
                return fat ? 1 : 0;
            }
            for (const auto &entry : fs::directory_iterator(dir)) {
                assert(seabass::pathToUtf8(entry.path()).find(".tmp-") == std::string::npos && "flushed after the rename");
            }
            assert(readFile(library) == expected && "flushed after the rename");
            steps += step == FolderFlushStep::Filesystem ? "filesystem " : "folder ";
            return step == FolderFlushStep::Filesystem ? lost : folderSays;
        };
        setFolderFlushForTests(watch);
        assert(writeFileDurablyAtomic(libraryPath, "new"));
        assert(steps == "filesystem folder ");

        // Not on FAT: the folder alone, as ever.
        fat = false;
        steps.clear();
        expected = "newer";
        assert(writeFileDurablyAtomic(libraryPath, "newer"));
        assert(steps == "folder ");
        fat = true;

        // A batch: after its last rename.
        steps.clear();
        expected = "newest";
        {
            seabass::infrastructure::DeferredDurableWrites batch;
            std::string error;
            assert(batch.write(seabass::pathToUtf8(dir / "cover.jpg"), "a cover") && batch.write(libraryPath, "newest"));
            assert(steps.empty() && batch.commit(error));
        }
        assert(steps == "filesystem folder ");

        // A pair whose first file leaves the flush to the second: once.
        steps.clear();
        {
            const std::string ext = seabass::pathToUtf8(dir / "ANLZ0000.EXT");
            const std::string dat = seabass::pathToUtf8(dir / "ANLZ0000.DAT");
            PendingDirectorySync pending(ext);
            assert(writeFileDurablyAtomicDirectoryLater(ext, "ext") && steps.empty());
            assert(writeFileDurablyAtomic(dat, "dat"));
            pending.coveredBy(dat);
        }
        assert(steps == "filesystem folder ");

        // It fails: answered, with why, and the folder is flushed all the same.
        lost = EIO;
        steps.clear();
        // The system says a lost write once: a writer that flushes its files
        // later still hears of it, one on another filesystem does not.
        const seabass::infrastructure::LateCloses sameStick(seabass::pathToUtf8(root / "elsewhere"));
        const seabass::infrastructure::LateCloses otherStick("/proc");
        std::error_code why;
        assert(!seabass::infrastructure::fsyncDirectoryContaining(libraryPath, &why));
        assert(why == std::errc::io_error && steps == "filesystem folder ");

        // A filesystem that takes no flush of a folder lost nothing (#532),
        // unless its own flush did, or the folder's says so.
        for (const int none : {EINVAL, ENOTSUP, EOPNOTSUPP}) {
            folderSays = none;
            lost = 0;
            why.clear();
            assert(seabass::infrastructure::fsyncDirectoryContaining(libraryPath, &why) && !why);
            lost = EIO;
            assert(!seabass::infrastructure::fsyncDirectoryContaining(libraryPath, &why) && why == std::errc::io_error);
        }
        lost = 0;
        folderSays = EIO;
        why.clear();
        assert(!seabass::infrastructure::fsyncDirectoryContaining(libraryPath, &why) && why == std::errc::io_error);
        folderSays = 0;
        assert(sameStick.failure() == std::errc::io_error && !otherStick.failure());
        std::error_code later;
        assert(seabass::infrastructure::flushFilesystemOfChecked(seabass::pathToUtf8(root), later, &sameStick)
               == FilesystemFlush::Failed);

        // The same for a flush of the whole filesystem that fails. Whose
        // flush it was has the answer, and its next one starts anew.
        lost = 0;
        {
            const std::string rootPath = seabass::pathToUtf8(root);
            const seabass::infrastructure::LateCloses asker(rootPath);
            const seabass::infrastructure::LateCloses beside(seabass::pathToUtf8(root / "elsewhere"));
            seabass::infrastructure::LateCloses byFile;
            byFile.add(libraryPath);
            const seabass::infrastructure::DeviceWriteErrorWatch onStick(rootPath);
            const seabass::infrastructure::DeviceWriteErrorWatch onAnother(rootPath + "-other");
            seabass::infrastructure::setFilesystemFlushForTests([](const std::string &, std::error_code &error) {
                error = std::make_error_code(std::errc::io_error);
                return FilesystemFlush::Failed;
            });
            assert(seabass::infrastructure::flushFilesystemOfChecked(rootPath, later, &asker) == FilesystemFlush::Failed);
            seabass::infrastructure::setFilesystemFlushForTests({});
            assert(byFile.failure() == std::errc::io_error && beside.failure() == std::errc::io_error);
            assert(!asker.failure() && !otherStick.failure());
            assert(onStick.lostFlushes() == 1 && !onStick.lostForRoom() && onAnother.lostFlushes() == 0);
            assert(seabass::infrastructure::flushFilesystemOfChecked(rootPath, later, &asker) == FilesystemFlush::Done);
        }
        setFolderFlushForTests({});
        std::cout << "case 8b (on FAT the filesystem is flushed after a rename) OK\n";
    }
#endif

    // A durable write closes its file later and on another thread (on a FAT
    // stick mounted with "flush" every close sleeps a tenth of a second),
    // never an SQLite file's, and flushFilesystemOf() waits for the closes.
    // Each close waits a while here, so one still pending can be seen.
    {
#if !defined(_WIN32)
        drainDeferredCloses();
        setDeferredCloseDelayForTesting(300);
        const std::string anlz = seabass::pathToUtf8(root / "ANLZ0001.DAT");
        assert(writeFileDurablyAtomic(anlz, "analysis bytes"));
        assert(deferredClosesPending() == 1 && "the close of a flushed file comes later");
        assert(readFile(seabass::pathFromUtf8(anlz)) == "analysis bytes" && "the file is whole under its name meanwhile");
        drainDeferredCloses();
        assert(deferredClosesPending() == 0);

        const std::string catalog = seabass::pathToUtf8(root / "catalog.bin");
        assert(writeFileDurablyAtomic(catalog, std::string("SQLite format 3\0rest of a database", 35)));
        assert(deferredClosesPending() == 0 && "an SQLite file by its bytes is closed at once");
        for (const char *name : {"m.db", "m.db-journal", "exportLibrary.db-wal", "x.db-shm", "Library.SQLITE3", "store.db3"}) {
            assert(writeFileDurablyAtomic(seabass::pathToUtf8(root / name), "not a header"));
            assert(deferredClosesPending() == 0 && "an SQLite file by its name is closed at once");
        }

        for (int i = 0; i < 3; ++i) {
            assert(writeFileDurablyAtomic(seabass::pathToUtf8(root / ("cover" + std::to_string(i) + ".jpg")), "jpeg"));
        }
        assert(deferredClosesPending() > 0);
        flushFilesystemOf(seabass::pathToUtf8(root));
        assert(deferredClosesPending() == 0 && "the flush at the end of a save leaves no file open");
        setDeferredCloseDelayForTesting(0);
        std::cout << "case 9 (a durable write closes later, never a database, and the flush waits for it) OK\n";
#else
        assert(deferredClosesPending() == 0);
        std::cout << "case 9 (Windows closes where it writes) OK\n";
#endif
    }

#if !defined(_WIN32)
    // A close the pool could not make is counted and said, never lost:
    // here a descriptor number nothing has open.
    {
        drainDeferredCloses();
        const auto failedBefore = WorkCounters::instance().snapshot().failedDeferredCloses;
        closeLater(1'000'000, seabass::pathToUtf8(root / "never.DAT"), "not a header");
        drainDeferredCloses();
        assert(WorkCounters::instance().snapshot().failedDeferredCloses == failedBefore + 1);
        std::cout << "case 10 (a failed deferred close is counted) OK\n";
    }

    // A flush says a close that failed for the files it was asked about, and
    // only for those: of two folders written at once, as two sticks are, one
    // whose closes fail does not stop the other, and the other's flush does
    // not use its failure up. Nor does one wait for the other's closes.
    {
        drainDeferredCloses();
        const std::string one = seabass::pathToUtf8(root / "one");
        const std::string two = seabass::pathToUtf8(root / "two");
        const std::string beside = seabass::pathToUtf8(root / "two more");  // starts with the name of `two`
        for (const std::string &folder : {one, two, beside}) {
            fs::create_directories(seabass::pathFromUtf8(folder));
        }
        const auto handOver = [](const std::string &file) {
            const int fd = ::open(file.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
            assert(fd >= 0);
            closeLater(fd, file, "not a header");
        };
        std::mutex lock;
        std::condition_variable changed;
        bool hangs = true;
        setDeferredCloseFailureForTesting([&](const std::string &name) {
            if (name.compare(0, two.size() + 1, two + "/") != 0) {
                return 0;
            }
            std::unique_lock<std::mutex> guard(lock);
            changed.wait(guard, [&] { return !hangs; });
            return EIO;
        });
        const LateCloses ofOne(one + "/");
        const LateCloses ofTwo(two);
        const LateCloses ofBeside(beside);
        LateCloses named;
        named.add(two + "/b.DAT");
        handOver(two + "/b.DAT");
        handOver(one + "/a.DAT");
        handOver(beside + "/c.DAT");
        std::error_code error;
        assert(flushFilesystemOfChecked(one, error, &ofOne) == FilesystemFlush::Done && !error);
        assert(deferredClosesPending() > 0 && "the other folder's close was not waited for");
        {
            const std::lock_guard<std::mutex> guard(lock);
            hangs = false;
        }
        changed.notify_all();
        std::string why;
        assert(!flushWrittenFiles(two, {two + "/b.DAT"}, why, &ofTwo));
        assert(why.find(std::generic_category().message(EIO)) != std::string::npos);
        std::string file;
        assert(ofTwo.failure(&file) == std::errc::io_error && file == two + "/b.DAT");
        assert(named.failure() == std::errc::io_error);
        assert(flushWrittenFiles(one, {one + "/a.DAT"}, why, &ofOne) && !ofOne.failure());
        assert(flushWrittenFiles(beside, {beside + "/c.DAT"}, why, &ofBeside) && !ofBeside.failure());
        // It stays until its own writer is gone; one that starts later is not told.
        assert(flushFilesystemOfChecked(two, error, &ofTwo) == FilesystemFlush::Failed && error == std::errc::io_error);
        assert(!LateCloses(two).failure());

        // A batch fails for a close of its own files, not for another's.
        DeferredDurableWrites batchOne;
        DeferredDurableWrites batchTwo;
        assert(batchOne.write(one + "/cover.jpg", "jpeg") && batchTwo.write(two + "/cover.jpg", "jpeg"));
        assert(batchOne.commit(why) && fs::exists(seabass::pathFromUtf8(one + "/cover.jpg")));
        assert(!batchTwo.commit(why) && why.find(std::generic_category().message(EIO)) != std::string::npos);
        assert(!fs::exists(seabass::pathFromUtf8(two + "/cover.jpg")));

        // An SQLite file is closed at once, and its failure told all the same.
        const LateCloses ofDatabase(two);
        handOver(two + "/m.db");
        assert(ofDatabase.failure() == std::errc::io_error);
        setDeferredCloseFailureForTesting({});
        std::cout << "case 10a (a close that failed fails the flush of its own files, and no other) OK\n";
    }
#endif

#if !defined(_WIN32)
    // A wait on the deferred closes that goes on says so (#144): with 64 files
    // queued and every close sleeping, the writer of the next one waits for
    // room, and each slice of that wait names the queue and the files being
    // closed, instead of a save that stops for good without a word.
    {
        drainDeferredCloses();
        std::mutex said;
        std::vector<std::string> told;
        setDeferredCloseStallObserverForTesting([&](const std::string &text) {
            const std::lock_guard<std::mutex> guard(said);
            told.push_back(text);
        });
        setDeferredWaitSliceForTesting(50);
        setDeferredCloseDelayForTesting(400);
        // Descriptors handed over at once, with no write beside them: how fast the disk is decides nothing.
        // Eight are being closed (each sleeps 400 ms) and 64 wait, so the 73rd waits for room.
        for (int i = 0; i < 80; ++i) {
            const int fd = ::open("/dev/null", O_RDONLY);
            assert(fd >= 0);
            closeLater(fd, seabass::pathToUtf8(root / ("stall" + std::to_string(i) + ".jpg")), "not a header");
        }
        setDeferredCloseDelayForTesting(0);
        drainDeferredCloses();
        setDeferredWaitSliceForTesting(5000);
        setDeferredCloseStallObserverForTesting({});
        const std::lock_guard<std::mutex> guard(said);
        for (const std::string &text : told) {
            std::cout << "  said: " << text.substr(0, 200) << "\n";
        }
        assert(!told.empty() && "a writer kept waiting for room says so");
        bool named = false;
        for (const std::string &text : told) {
            named = named || (text.find("waits for room") != std::string::npos && text.find("stall") != std::string::npos
                              && text.find("queue 64") != std::string::npos && text.find("closing now: ") != std::string::npos);
        }
        assert(named && "and names the queue and the files");
        std::cout << "case 10b (a deferred-close wait that goes on says so) OK\n";
    }
#endif

    // 11. Names past the 260 characters of Windows' MAX_PATH. The writes
    //     reach them with the prefix only at the system calls, and the names
    //     the wait watches and a test hook is asked about stay plain: with
    //     the prefix in them the save's checkpoint no longer matches.
    {
        fs::path deep = fs::absolute(root / "long");
        for (char c = 'a'; c < 'g'; ++c) {
            deep /= std::string(40, c);
        }
        fs::create_directories(longPathSafe(deep));
        const fs::path target = deep / "library.db";
        assert(seabass::pathToUtf8(target).size() > 260);
        {
            std::ofstream out(longPathSafe(target), std::ios::binary);
            out << "old";
            assert(out.good());
        }

        std::vector<std::string> asked;
        fileIsOpenForTesting() = [&asked](const std::string &path) {
            asked.push_back(path);
            return false;  // an observer: the real check answers
        };
#if defined(_WIN32)
        // Another program holds it for a moment, as a virus scanner does.
        HANDLE held = CreateFileW(longPathSafe(target).c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        assert(held != INVALID_HANDLE_VALUE);
        std::thread letGo([held] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            CloseHandle(held);
        });
#endif
        const bool wrote = writeFileDurablyAtomic(seabass::pathToUtf8(target), "new", WhenOpen::Wait);
#if defined(_WIN32)
        letGo.join();
#endif
        assert(wrote && "a long name written while another program has it open");
        assert(readFile(longPathSafe(target)) == "new");
        assert(!fs::exists(longPathSafe(fs::path(target.native() + fs::path(".tmp-seabass-write").native()))));
        for (const std::string &path : asked) {
            assert(path.rfind("\\\\?\\", 0) != 0 && "the hook is given the plain name");
        }
#if defined(_WIN32)
        assert(!asked.empty() && "the hold was seen");
#endif
        fileIsOpenForTesting() = nullptr;

        const std::string log = seabass::pathToUtf8(deep / "manifest.log");
        assert(appendToFileDurably(log, "one\n") && appendToFileDurably(log, "two\n"));
        assert(readFile(longPathSafe(seabass::pathFromUtf8(log))) == "one\ntwo\n");

        const std::string batched = seabass::pathToUtf8(deep / "batched.db");
        DeferredDurableWrites batch;
        assert(batch.write(batched, "batched"));
        std::string error;
        assert(batch.commit(error) && error.empty());
        assert(readFile(longPathSafe(seabass::pathFromUtf8(batched))) == "batched");
        removeTreeBestEffort(root / "long");
        std::cout << "case 11 (long names: the prefix only at the system calls) OK\n";
    }

    // A rename that failed, then a later round refused before its try: the
    // failed try's error is not why the write ended (#416). A full stick's
    // ENOSPC kept there would say "the stick is full" for a changed file.
    // The rename fails here because the target is a directory with a file.
    {
        const fs::path target = root / "is-a-directory";
        fs::create_directories(target);
        writeFile(target / "inside", "x");
        const fs::path source = root / "source-12";
        writeFile(source, "new");
        const std::string from = seabass::pathToUtf8(source);
        const std::string to = seabass::pathToUtf8(target);

        int asked = 0;
        const bool refusedWrite = copyFileDurablyAtomic(from, to, WhenOpen::Wait, [&asked] {
            return ++asked == 1 ? MayReplace::Yes : MayReplace::Changed;
        });
        assert(!refusedWrite);
        assert(asked == 2 && "the second round was refused before its try");
        assert(!lastDurableWriteFailure() && "a refusal keeps no earlier try's error");

        // The control: the same failed rename as the last thing tried keeps
        // its error, so the check above is not empty for another reason.
        const bool failedWrite = copyFileDurablyAtomic(from, to, WhenOpen::Wait, [] { return MayReplace::Yes; });
        assert(!failedWrite);
        assert(lastDurableWriteFailure() && "the failed rename's error is kept");
        assert(fs::is_directory(target) && readFile(target / "inside") == "x");
        std::cout << "case 12 (a refusal after a failed rename keeps no old error) OK\n";
    }

    // 13. Why a write failed, in plain words (#418).
    {
        const std::string file = seabass::pathToUtf8(root / "why");
        for (const auto &[error, why] : {std::pair{ENOSPC, "the stick is full"}, std::pair{EIO, "it could not be written"}}) {
            setDurableStepFailureForTests([error = error](const std::string &, DurableStep) { return error; });
            assert(!writeFileDurablyAtomic(file, "x"));
            setDurableStepFailureForTests(nullptr);
            assert(whyNotWritten() == why);
        }
        // Nobody is blamed for a file that could not be looked at.
        assert(!writeFileDurablyAtomic(file, "x", WhenOpen::Wait, [] { return MayReplace::CannotTell; }));
        assert(whyNotWritten() == "Seabass could not check it for changes first");
        assert(writeFileDurablyAtomic(file, "x"));
        assert(whyNotWritten() == "it could not be written" && "the next write forgets it");
        std::cout << "case 13 (why a write failed) OK\n";
    }

    // 14. A library file Windows can't say who has open (#520): a replace
    //     that waits takes it for held and waits, and never opens it shared
    //     with nobody to find out. That open would keep the program that
    //     owns the library from opening it in that instant, every time round.
    {
        const fs::path target = root / "Engine Library" / "Database2" / "m.db";
        fs::create_directories(target.parent_path());
        writeFile(target, "before");
        whoHasOpenForTesting() = [&target](const std::string &path) -> std::optional<FileHolders> {
            if (seabass::pathFromUtf8(path) != target) {
                return std::nullopt;
            }
            return FileHolders{FileHolders::Answer::CannotTell, {}};
        };
        int asked = 0;
        const std::uint64_t opens = opensWithoutSharing();
        const bool written = writeFileDurablyAtomic(seabass::pathToUtf8(target), "after", WhenOpen::Wait,
                                                    [&asked] { return ++asked < 4 ? MayReplace::NotNow : MayReplace::Yes; });
        if (!written || readFile(target) != "after" || asked != 4) {
            std::cerr << "FAILED: case 14, a library file Windows can't tell about is waited for as a held one: written " << written
                      << ", asked " << asked << std::endl;
            return 1;
        }
        if (opensWithoutSharing() != opens) {
            std::cerr << "FAILED: case 14, the wait opened it shared with nobody " << (opensWithoutSharing() - opens) << " times"
                      << std::endl;
            return 1;
        }
        // Another program Windows names: the refusal names it too.
        whoHasOpenForTesting() = [&target](const std::string &path) -> std::optional<FileHolders> {
            if (seabass::pathFromUtf8(path) != target) {
                return std::nullopt;
            }
            return FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}};
        };
        {
            const NeverWait once;
            const bool refused = !writeFileDurablyAtomic(seabass::pathToUtf8(target), "theirs", WhenOpen::Wait, [] { return MayReplace::NotNow; });
            if (!refused || lastReplaceNote() != " (Engine DJ has it open)" || whyNotWritten() != "Engine DJ has it open") {
                std::cerr << "FAILED: case 14, the refusal names the program: \"" << lastReplaceNote() << "\" / \"" << whyNotWritten() << "\""
                          << std::endl;
                return 1;
            }
        }
        // One Windows can't name: "another program", as before.
        whoHasOpenForTesting() = [&target](const std::string &path) -> std::optional<FileHolders> {
            if (seabass::pathFromUtf8(path) != target) {
                return std::nullopt;
            }
            return FileHolders{FileHolders::Answer::Others, {{4242, ""}}};
        };
        {
            const NeverWait once;
            (void)writeFileDurablyAtomic(seabass::pathToUtf8(target), "theirs", WhenOpen::Wait, [] { return MayReplace::NotNow; });
            if (lastReplaceNote() != " (another program has it open)") {
                std::cerr << "FAILED: case 14, an unnamed program: \"" << lastReplaceNote() << "\"" << std::endl;
                return 1;
            }
        }
        whoHasOpenForTesting() = nullptr;
        // A folder in the way of a library file is nobody's open file: not
        // waited for, can't tell or not.
        const fs::path folder = root / "Engine Library" / "Database2" / "folder.db";
        fs::create_directories(folder / "inside");
        whoHasOpenForTesting() = [&folder](const std::string &path) -> std::optional<FileHolders> {
            return seabass::pathFromUtf8(path) == folder ? std::optional<FileHolders>(FileHolders{FileHolders::Answer::CannotTell, {}}) : std::nullopt;
        };
        const auto started = std::chrono::steady_clock::now();
        const bool overFolder = writeFileDurablyAtomic(seabass::pathToUtf8(folder), "x");
        whoHasOpenForTesting() = nullptr;
        if (overFolder || lastReplaceFoundFileOpen() || std::chrono::steady_clock::now() - started > std::chrono::seconds(2)) {
            std::cerr << "FAILED: case 14, a folder in the way is refused at once" << std::endl;
            return 1;
        }
        std::cout << "case 14 (a library file Windows can't tell about) OK\n";
    }

    // Case 15: something else at the temporary name right before the rename,
    // a folder, a file of another size, or a link to a file of the very size
    // written (only a look that does not follow links tells that one apart).
    // Nothing takes the file's place, and
    // what is there stays: it is not Seabass's to remove (#535). Swapped in
    // where the rename asks whether the file is open, the last look before it.
    {
        enum class Other { Folder, File, Link };
        const fs::path linkedTo = root / "case15_linked_to";
        const auto swapsTemp = [linkedTo](const fs::path &temp, Other other) {
            return [temp, other, linkedTo, swapped = false](const std::string &) mutable {
                if (!swapped) {
                    swapped = true;
                    fs::remove(temp);
                    if (other == Other::Folder) {
                        fs::create_directory(temp);
                    } else if (other == Other::File) {
                        writeFile(temp, "another program's bytes, longer than ours");
                    } else {
                        fs::create_symlink(linkedTo, temp);
                    }
                }
                return false;
            };
        };
        // As long as each new content: "new", "new two".
        const auto stillThere = [linkedTo](const fs::path &temp, Other other) {
            switch (other) {
            case Other::Folder:
                return fs::is_directory(fs::symlink_status(temp));
            case Other::File:
                return readFile(temp) == "another program's bytes, longer than ours";
            case Other::Link:
                return fs::is_symlink(fs::symlink_status(temp)) && fs::read_symlink(temp) == linkedTo;
            }
            return false;
        };
        const auto fails = [](const std::string &what) {
            std::cerr << "FAILED: case 15, " << what << std::endl;
            return 1;
        };
        const std::string reason = "another program changed what Seabass wrote before it was put in place";
        for (const Other folder : {Other::Folder, Other::File, Other::Link}) {
            const std::string kind = folder == Other::Folder ? "a folder"
                                     : folder == Other::File ? "a file of another size"
                                                             : "a link to a file of the same size";
            const fs::path target = root / "case15_single.db";
            fs::path temp = target;
            temp += ".tmp-seabass-write";
            fs::remove_all(temp);
            writeFile(linkedTo, "new");
            writeFile(target, "old content");
            fileIsOpenForTesting() = swapsTemp(temp, folder);
            const bool wrote = writeFileDurablyAtomic(seabass::pathToUtf8(target), "new");
            fileIsOpenForTesting() = nullptr;
            if (wrote || readFile(target) != "old content") {
                return fails(kind + " at the temporary name took the file's place");
            }
            if (!stillThere(temp, folder)) {
                return fails(kind + " at the temporary name was removed");
            }
            if (whyNotWritten() != reason || lastReplaceNote() != " (" + reason + ")") {
                return fails(kind + ": the reason is not said: " + whyNotWritten());
            }
            fs::remove_all(temp);

            // In a batch: the files before it keep their new names, the one
            // after it goes, and what is at its temporary name stays.
            const fs::path first = root / "case15_first.dat";
            const fs::path second = root / "case15_second.dat";
            const fs::path third = root / "case15_third.dat";
            fs::path secondTemp = second;
            secondTemp += ".tmp-seabass-write";
            fs::path thirdTemp = third;
            thirdTemp += ".tmp-seabass-write";
            for (const fs::path &file : {first, second, third}) {
                writeFile(file, "old");
            }
            std::string error;
            {
                DeferredDurableWrites batch;
                if (!batch.write(seabass::pathToUtf8(first), "new one") || !batch.write(seabass::pathToUtf8(second), "new two")
                    || !batch.write(seabass::pathToUtf8(third), "new three")) {
                    return fails(kind + ": the batch was not written");
                }
                writeFile(linkedTo, "new two");  // the size the batch wrote there
                auto swap = swapsTemp(secondTemp, folder);
                fileIsOpenForTesting() = [swap, second](const std::string &path) mutable {
                    return seabass::pathFromUtf8(path) == second ? swap(path) : false;
                };
                const bool committed = batch.commit(error);
                fileIsOpenForTesting() = nullptr;
                if (committed) {
                    return fails(kind + ": the batch was committed");
                }
            }
            if (readFile(first) != "new one" || readFile(second) != "old" || readFile(third) != "old" || fs::exists(thirdTemp)) {
                return fails(kind + ": the batch did not stop at the second file: " + readFile(second));
            }
            if (!stillThere(secondTemp, folder)) {
                return fails(kind + " at the second temporary name was removed");
            }
            if (error.find(reason) == std::string::npos) {
                return fails(kind + ": the batch does not say why: " + error);
            }
            fs::remove_all(secondTemp);
        }
        fs::remove(linkedTo);
        std::cout << "case 15 (something else at the temporary name) OK\n";
    }

    // Case 16: a link or a folder at the temporary name BEFORE the write,
    // as case 15 leaves one. The next write of the file does not go through
    // the link (it would empty the file it names), leaves what is there, and
    // says which name to remove; once that is gone, the write goes through
    // (#535 review S1, m1).
    {
        const auto fails = [](const std::string &what) {
            std::cerr << "FAILED: case 16, " << what << std::endl;
            return 1;
        };
        const fs::path someonesFile = root / "case16_someones_file";
        const fs::path target = root / "case16.db";
        fs::path temp = target;
        temp += ".tmp-seabass-write";
        const std::string tempName = seabass::pathToUtf8(temp);
        const std::string reason = "something that is not Seabass's is at " + tempName
                                   + ", the name Seabass writes through first. Remove it, then save again";
        for (const bool link : {true, false}) {
            const std::string kind = link ? "a link" : "a folder with a file in it";
            writeFile(someonesFile, "somebody's own content");
            writeFile(target, "old content");
            if (link) {
                fs::create_symlink(someonesFile, temp);
            } else {
                fs::create_directory(temp);
                writeFile(temp / "inside", "x");
            }
            const auto stillThere = [&]() {
                return link ? fs::is_symlink(fs::symlink_status(temp)) && fs::read_symlink(temp) == someonesFile
                            : fs::is_directory(fs::symlink_status(temp)) && readFile(temp / "inside") == "x";
            };
            if (writeFileDurablyAtomic(seabass::pathToUtf8(target), "new")) {
                return fails(kind + ": written through what is at the temporary name");
            }
            if (readFile(someonesFile) != "somebody's own content") {
                return fails(kind + ": the linked file lost its content: \"" + readFile(someonesFile) + "\"");
            }
            if (readFile(target) != "old content" || !stillThere()) {
                return fails(kind + ": the file or what is at the temporary name changed");
            }
            if (whyNotWritten() != reason || lastReplaceNote() != " (" + reason + ")" || !lastReplaceFoundFileOpen()
                || lastReplaceFoundFileChanged()) {
                return fails(kind + ": the reason does not name the temporary name: " + whyNotWritten());
            }

            // In a batch: refused at its write, nothing of it noted, and
            // what is there stays when the batch is discarded.
            {
                DeferredDurableWrites batch;
                if (batch.write(seabass::pathToUtf8(target), "new")) {
                    return fails(kind + ": the batch wrote through it");
                }
                if (whyNotWritten() != reason || batch.size() != 0) {
                    return fails(kind + ": the batch does not say why: " + whyNotWritten());
                }
                batch.discard();
            }
            if (readFile(someonesFile) != "somebody's own content" || !stillThere()) {
                return fails(kind + ": the batch's discard took it away or emptied the linked file");
            }

            // Not stuck for good: removed as the reason says, the next write
            // goes through.
            fs::remove_all(temp);
            if (!writeFileDurablyAtomic(seabass::pathToUtf8(target), "new") || readFile(target) != "new") {
                return fails(kind + ": removed, the write still does not go through: " + whyNotWritten());
            }
        }
        fs::remove(someonesFile);
        std::cout << "case 16 (a link or folder at the temporary name before the write) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all cases passed\n";
    return 0;
}
