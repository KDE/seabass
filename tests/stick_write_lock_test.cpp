// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/durable_file_write.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::backup;
namespace fs = std::filesystem;

int main()
{
    seabass::testing::everyScratchFolderIsAStick();
    fs::path root = seabass::testing::scratchRoot() / "seabass_stick_write_lock_test";
    fs::remove_all(root);
    fs::create_directories(root);
    fs::create_directories(root / "PIONEER");  // a stick: it holds a library (paths::isStickRoot)
    std::string lockPath = seabass::pathToUtf8(root / "Seabass" / "backups" / ".write.lock");

    // Windows (#83): a holder with the lock file open and no sharing makes
    // the open itself fail, with ERROR_SHARING_VIOLATION or
    // ERROR_LOCK_VIOLATION. That is a busy lock and is said as one; any
    // other failure to open stays a plain error. The codes are Windows',
    // checked here on every platform.
    {
        assert(windowsLockOpenErrorMeansBusy(32));  // ERROR_SHARING_VIOLATION
        assert(windowsLockOpenErrorMeansBusy(33));  // ERROR_LOCK_VIOLATION
        for (const unsigned long other : {0UL, 2UL, 3UL, 5UL, 19UL, 21UL, 112UL}) {
            // success, file not found, path not found, access denied,
            // write protected, not ready, disk full
            assert(!windowsLockOpenErrorMeansBusy(other));
        }
        std::cout << "case windows-open-error (a sharing or lock violation on open is busy, nothing else) OK\n";
    }

    // Basic acquire/release: creating and destroying a lock cleanly is
    // not itself an error, and does not leave anything held.
    {
        { StickWriteLock lock(lockPath); }
        { StickWriteLock lock(lockPath); }  // would throw if the first leaked its hold
        std::cout << "case 1 (acquire, release, re-acquire) OK\n";
    }

    // Two independent open()s of the same lock file in this same process
    // and thread must still contend -- this is the property the whole
    // in-process race fix (two controllers racing each other) depends on.
    {
        StickWriteLock first(lockPath);
        bool threw = false;
        try {
            StickWriteLock second(lockPath);
        } catch (const StickBusyError &) {
            threw = true;
        }
        assert(threw);
        std::cout << "case 2 (a second same-process lock on the same path is refused) OK\n";
    }

    // Releasing the first (scope exit) must let a new lock through.
    {
        { StickWriteLock first(lockPath); }
        StickWriteLock second(lockPath);  // would throw if case 2's lock leaked past its scope
        std::cout << "case 3 (lock released on destruction, a later lock succeeds) OK\n";
    }

    // Cross-thread: a lock held on a background thread must be visible to
    // (and refused for) this thread -- proving this is real OS-level
    // exclusion, not just a same-thread guard.
    {
        std::atomic<bool> holderReady{false};
        std::atomic<bool> releaseHolder{false};
        std::thread holder([&]() {
            StickWriteLock lock(lockPath);
            holderReady = true;
            while (!releaseHolder) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        while (!holderReady) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        bool threw = false;
        try {
            StickWriteLock lock(lockPath);
        } catch (const StickBusyError &) {
            threw = true;
        }
        assert(threw);

        releaseHolder = true;
        holder.join();

        StickWriteLock lock(lockPath);  // now free
        std::cout << "case 4 (cross-thread: held lock is refused, released lock is available) OK\n";
    }

    // Different stick, different lock file -- must never contend with
    // each other, or a write to one stick would needlessly block a write
    // to an unrelated one.
    {
        fs::create_directories(root / "other-stick");  // the stick itself is there; its Seabass folder is not yet
        std::string otherLockPath = seabass::pathToUtf8(root / "other-stick" / "Seabass" / "backups" / ".write.lock");
        StickWriteLock a(lockPath);
        StickWriteLock b(otherLockPath);  // would throw if locks weren't scoped per-path
        std::cout << "case 5 (locks for different sticks don't contend) OK\n";
    }

    // Removing the lock file: gone afterwards, the path locks again (a new
    // file), and a lock still held on the old, deleted file is not the
    // lock on the path.
    {
        std::string removedPath = seabass::pathToUtf8(root / "discarded" / "stick.zip.lock");
        {
            StickWriteLock lock(removedPath);
            assert(fs::exists(seabass::pathFromUtf8(removedPath)));
            lock.releaseAndRemoveFile();
            assert(!fs::exists(seabass::pathFromUtf8(removedPath)));
        }
        StickWriteLock again(removedPath);  // releaseAndRemoveFile left nothing held
        assert(fs::exists(seabass::pathFromUtf8(removedPath)));
        std::cout << "case 6 (releaseAndRemoveFile removes the file and holds nothing) OK\n";
    }

    // A backup in a folder named outside the Windows ANSI code page. The
    // lock took a std::string and opened it with CreateFileA, so on Windows
    // this threw "Could not open stick lock file" and the backup, compact
    // or restore behind it never started. Linux has no code page to fall
    // outside of, so here it pins the path-based contract; on Windows it
    // is the regression test.
    {
        const std::u8string folder = u8"Sicherung \u00c4rger \u65e5\u672c \u041a\u0438\u043d\u043e \U0001F3A7";
        const fs::path unicodeLock = root / fs::path(folder) / ".write.lock";
        {
            StickWriteLock first(unicodeLock);
            assert(fs::exists(unicodeLock));
            bool threw = false;
            try {
                StickWriteLock second(unicodeLock);
            } catch (const StickBusyError &e) {
                threw = true;
                // The message names the folder readably, as UTF-8.
                assert(std::string(e.what()).find(seabass::pathToUtf8(fs::path(folder))) != std::string::npos);
            }
            assert(threw);
            first.releaseAndRemoveFile();
            assert(!fs::exists(unicodeLock));
        }
        std::cout << "case 7 (a lock in a folder named outside the code page) OK\n";
    }

    // Case 8: dropHeldLocksForTesting() lets go of the OS lock behind a
    // held lock and leaves the object holding nothing (prefetch_yield_test
    // case 12 stands a pulled stick on it). After it the path can be
    // locked again, and the dropped object neither removes the new
    // holder's file nor releases its lock: not by releaseAndRemoveFile(),
    // not by going away.
    {
        const fs::path dropLock = root / "dropped" / ".write.lock";
        auto dropped = std::make_unique<StickWriteLock>(dropLock);
        const std::size_t count = StickWriteLock::dropHeldLocksForTesting();
        assert(count == 1 && "the one lock held is let go of");
        (void)count;
        const auto busy = [&dropLock] {
            try {
                StickWriteLock third(dropLock);
                return false;
            } catch (const StickBusyError &) {
                return true;
            }
        };
        StickWriteLock again(dropLock);  // throws if the drop let go of nothing
        assert(busy() && "the new holder holds it");
        dropped->releaseAndRemoveFile();
        assert(fs::exists(dropLock) && "the dropped one leaves the new holder's file");
        assert(busy() && "and its lock");
        dropped.reset();
        assert(busy() && "going away, the dropped one releases nothing either");
        const std::size_t heldNow = StickWriteLock::dropHeldLocksForTesting();
        assert(heldNow == 1 && "only the new holder is held now");
        (void)heldNow;
        std::cout << "case 8 (after a dropped lock the path is locked again, and the dropped one touches nothing) OK\n";
    }

    // A holder lets go only once every file it wrote is closed: a durable
    // write closes later and on another thread, and a file still open
    // keeps the stick from being unmounted after the save. Each close
    // waits a while here, so one still pending would be seen.
    {
        const fs::path stick = root / "closes";
        fs::create_directories(stick);
        const fs::path lockPath = stick / ".write.lock";
        seabass::infrastructure::setDeferredCloseDelayForTesting(300);
        {
            StickWriteLock lock(lockPath);
            for (int i = 0; i < 4; ++i) {
                assert(seabass::infrastructure::writeFileDurablyAtomic(
                    seabass::pathToUtf8(stick / ("ANLZ000" + std::to_string(i) + ".EXT")), "analysis"));
            }
        }
        assert(seabass::infrastructure::deferredClosesPending() == 0 && "released after the closes");
        {
            StickWriteLock lock(lockPath);
            assert(seabass::infrastructure::writeFileDurablyAtomic(seabass::pathToUtf8(stick / "ANLZ0009.DAT"), "x"));
            lock.releaseAndRemoveFile();
            assert(seabass::infrastructure::deferredClosesPending() == 0 && "removed after the closes");
        }
        seabass::infrastructure::setDeferredCloseDelayForTesting(0);
        std::cout << "case 9 (a lock lets go once every file written under it is closed) OK\n";
    }

    // Asking whether somebody holds it (#553) makes nothing and keeps nothing.
    {
        const fs::path stick = root / "asked";
        fs::create_directories(stick);
        const fs::path lockPath = stick / "Seabass" / "backups" / ".write.lock";
        assert(!stickWriteLockIsHeld(lockPath));
        assert(!fs::exists(stick / "Seabass"));
        {
            StickWriteLock lock(lockPath);
            assert(stickWriteLockIsHeld(lockPath));
            assert(stickWriteLockIsHeld(lockPath) && "and it is still held");
        }
        assert(!stickWriteLockIsHeld(lockPath));
        StickWriteLock again(lockPath);  // the asking let go of it
        std::cout << "case 10 (whether it is held) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all cases passed\n";
    return 0;
}
