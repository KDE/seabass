// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// FileLibraryEditLockStore: the local edit-lock cookie every instance
// consults before editing a library. Liveness and clock are injected so
// "the owner is dead" and "the foreign heartbeat is old" are exact;
// case 9 uses the real liveness against a forked child for the one
// thing a fake cannot prove.

#include <cassert>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <thread>
#include <utility>

#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/local/flat_json.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/process_liveness.hpp"

#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "hang_limit.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::local;
using seabass::application::EditLockStatus;
using seabass::application::LibraryEditLock;
using seabass::pathToUtf8;
namespace fs = std::filesystem;
namespace sys = seabass::infrastructure::system;

namespace
{

LibraryEditLock lockFor(const std::string &instance, std::int64_t pid, const std::string &host = "thishost")
{
    LibraryEditLock lock;
    lock.libraryId = "EB9F-F032";
    lock.instanceId = instance;
    lock.hostname = host;
    lock.stickLabel = "A3";
    lock.mountPoint = "/media/A3";
    lock.pid = pid;
    lock.processStartId = 777;
    return lock;
}

}  // namespace

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_library_edit_lock_store_test";
    fs::remove_all(root);
    fs::create_directories(root);

    std::set<std::int64_t> alivePids = {100, 200};
    std::int64_t now = 1'700'000'000;
    auto liveness = [&](std::int64_t pid, std::uint64_t) { return alivePids.count(pid) > 0; };
    auto clock = [&]() { return now; };
    FileLibraryEditLockStore store(root / "edit-locks", liveness, clock, "thishost");

    // 1. Round trip through the on-disk format, including a label with
    //    characters that need escaping.
    {
        LibraryEditLock lock = lockFor("A", 100);
        lock.stickLabel = "My \"Stick\"\\n";
        auto back = FileLibraryEditLockStore::deserialize(FileLibraryEditLockStore::serialize(lock));
        assert(back);
        assert(back->libraryId == "EB9F-F032" && back->instanceId == "A" && back->pid == 100);
        assert(back->processStartId == 777 && back->stickLabel == lock.stickLabel);
        assert(!FileLibraryEditLockStore::deserialize("{not json"));
        assert(!FileLibraryEditLockStore::deserialize("{\"instanceId\":\"A\"}"));  // no libraryId
        auto numbers = parseFlatObject("{\"a\": 12, \"b\":true,\"c\":\"\\u00e9\"}");
        assert(numbers && (*numbers)["a"] == "12" && (*numbers)["b"] == "true" && (*numbers)["c"] == "\xC3\xA9");
        std::cout << "case 1 (serialisation) OK\n";
    }

    // 2. Free -> acquire -> probes from both sides -> listAll.
    {
        assert(store.probe("EB9F-F032", "A").status == EditLockStatus::Free);
        assert(store.tryAcquire(lockFor("A", 100)));
        auto mine = store.probe("EB9F-F032", "A");
        assert(mine.status == EditLockStatus::HeldByThisInstance);
        auto theirs = store.probe("EB9F-F032", "B");
        assert(theirs.status == EditLockStatus::HeldByOther);
        assert(theirs.holder && theirs.holder->instanceId == "A" && theirs.holder->stickLabel == "A3");
        assert(theirs.holder->heartbeatUnix == now && !theirs.holder->startedAtUtc.empty());
        assert(store.listAll().size() == 1);
        std::cout << "case 2 (acquire and probe) OK\n";
    }

    // 3. A live holder refuses a second instance; the file is untouched.
    {
        assert(!store.tryAcquire(lockFor("B", 200)));
        assert(store.probe("EB9F-F032", "B").holder->instanceId == "A");
        std::cout << "case 3 (second instance refused) OK\n";
    }

    // 4. release() only ever removes our own cookie; re-acquiring our own
    //    is fine (a new session in the same instance).
    {
        store.release("EB9F-F032", "B");
        assert(store.probe("EB9F-F032", "B").status == EditLockStatus::HeldByOther);
        assert(store.tryAcquire(lockFor("A", 100)));
        store.release("EB9F-F032", "A");
        assert(store.probe("EB9F-F032", "A").status == EditLockStatus::Free);
        assert(store.listAll().empty());
        std::cout << "case 4 (release) OK\n";
    }

    // 5. A cookie whose process is gone is Stale and gets replaced.
    {
        assert(store.tryAcquire(lockFor("A", 100)));
        alivePids.erase(100);
        auto probe = store.probe("EB9F-F032", "B");
        assert(probe.status == EditLockStatus::Stale && probe.holder && probe.holder->instanceId == "A");
        assert(store.tryAcquire(lockFor("B", 200)));
        assert(store.probe("EB9F-F032", "C").holder->instanceId == "B");
        alivePids.insert(100);
        std::cout << "case 5 (stale cookie replaced) OK\n";
    }

    // 6. heartbeat() moves only the heartbeat, only for the owner.
    {
        now += 100;
        store.heartbeat("EB9F-F032", "A");  // not the owner: nothing changes
        assert(store.probe("EB9F-F032", "C").holder->heartbeatUnix == now - 100);
        store.heartbeat("EB9F-F032", "B");
        auto probe = store.probe("EB9F-F032", "C");
        assert(probe.holder->heartbeatUnix == now && probe.holder->instanceId == "B");
        std::cout << "case 6 (heartbeat) OK\n";
    }

    // 7. forceRemove() ("Remove Lock") ignores ownership.
    {
        store.forceRemove("EB9F-F032");
        assert(store.probe("EB9F-F032", "C").status == EditLockStatus::Free);
        std::cout << "case 7 (forceRemove) OK\n";
    }

    // 8. A cookie from another host cannot be checked by pid: it is held
    //    while its heartbeat is fresh, stale once ten minutes have passed.
    {
        assert(store.tryAcquire(lockFor("X", 4242, "otherhost")));
        alivePids.erase(4242);  // irrelevant: the pid lives elsewhere
        assert(store.probe("EB9F-F032", "A").status == EditLockStatus::HeldByOther);
        now += FileLibraryEditLockStore::ForeignHostStaleAfterSeconds + 1;
        assert(store.probe("EB9F-F032", "A").status == EditLockStatus::Stale);
        assert(store.tryAcquire(lockFor("A", 100)));
        store.release("EB9F-F032", "A");
        std::cout << "case 8 (foreign host heartbeat) OK\n";
    }

    // 9. An unparseable cookie (torn, or mid-write by another instance)
    //    counts as held while young, stale once it is old.
    {
        fs::path path = store.pathFor("EB9F-F032");
        { std::ofstream(path) << ""; }
        assert(store.probe("EB9F-F032", "A").status == EditLockStatus::HeldByOther);
        assert(!store.tryAcquire(lockFor("A", 100)));
        fs::last_write_time(path, fs::file_time_type::clock::now() - std::chrono::hours(1));
        assert(store.probe("EB9F-F032", "A").status == EditLockStatus::Stale);
        assert(store.tryAcquire(lockFor("A", 100)));
        store.release("EB9F-F032", "A");
        std::cout << "case 9 (unparseable cookie) OK\n";
    }

    // 10. Real process liveness: this process is alive with its own start
    //     id, dead with a wrong one (where start ids exist), and a pid
    //     nothing can have is dead.
    {
        std::int64_t self = sys::currentPid();
        std::uint64_t start = sys::currentProcessStartId();
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
        // Every platform the app ships on records one; 0 would quietly
        // turn the recycled-pid check off.
        assert(start != 0);
#endif
        assert(sys::isProcessAlive(self, start));
        assert(sys::isProcessAlive(self, 0));
        if (start != 0) {
            assert(!sys::isProcessAlive(self, start + 1));
        }
        assert(!sys::isProcessAlive(1LL << 30, 0));
        assert(!sys::isProcessAlive(0, 0));
        assert(!sys::hostName().empty());
        std::cout << "case 10 (process liveness) OK\n";
    }

#if !defined(_WIN32)
    // 11. Two real processes: a forked child acquires with its real pid and
    //     the real liveness check; after it is killed its cookie is stale.
    {
        FileLibraryEditLockStore real(root / "real-locks");
        pid_t child = ::fork();
        assert(child >= 0);
        if (child == 0) {
            FileLibraryEditLockStore childStore(root / "real-locks");
            LibraryEditLock lock;
            lock.libraryId = "CHILD-LIB";
            lock.instanceId = "child";
            lock.pid = sys::currentPid();
            lock.processStartId = sys::currentProcessStartId();
            if (!childStore.tryAcquire(lock)) {
                _exit(2);
            }
            ::pause();
            _exit(0);
        }
        // Wait for the child's cookie to appear.
        seabass::tests::holdUntil("the case, until the child has taken its lock",
                                  [&] { return real.probe("CHILD-LIB", "parent").status != EditLockStatus::Free; });
        auto held = real.probe("CHILD-LIB", "parent");
        assert(held.status == EditLockStatus::HeldByOther);
        assert(held.holder && held.holder->pid == child);
        LibraryEditLock mine;
        mine.libraryId = "CHILD-LIB";
        mine.instanceId = "parent";
        mine.pid = sys::currentPid();
        mine.processStartId = sys::currentProcessStartId();
        assert(!real.tryAcquire(mine));

        ::kill(child, SIGKILL);
        int status = 0;
        ::waitpid(child, &status, 0);
        assert(real.probe("CHILD-LIB", "parent").status == EditLockStatus::Stale);
        assert(real.tryAcquire(mine));
        assert(real.probe("CHILD-LIB", "parent").status == EditLockStatus::HeldByThisInstance);
        real.release("CHILD-LIB", "parent");
        std::cout << "case 11 (forked holder, killed) OK\n";
    }
#endif

    // 12. Ids with an identity of their own keep the cookie names they have
    //     always had (#330): a filesystem UUID, a FAT serial, a Windows
    //     volume serial, a folder id.
    {
        for (const std::string id : {"3f2504e0-4f89-11d3-9a0c-0305e82c3301", "EB9F-F032", "1A2B3C4D",
                                     "folder-0123456789abcdef", "CHILD-LIB"}) {
            assert(store.pathFor(id) == root / "edit-locks" / (id + ".json"));
        }
        std::cout << "case 12 (UUID-keyed cookies keep their names) OK\n";
    }

    // 13. Sticks keyed by label and capacity: labels that differ only in
    //     case, or in a character the old names flattened to '_', keep
    //     their cookies apart, on a case-insensitive file system too (#330).
    {
        const auto lower = [](std::string text) {
            for (char &c : text) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return text;
        };
        for (const auto &[one, two] : {std::pair<std::string, std::string>{"Main-32000", "MAIN-32000"},
                                       std::pair<std::string, std::string>{"A B-32000", "A_B-32000"}}) {
            assert(lower(pathToUtf8(store.pathFor(one).filename())) != lower(pathToUtf8(store.pathFor(two).filename())));
            LibraryEditLock a = lockFor("A", 100);
            a.libraryId = one;
            LibraryEditLock b = lockFor("B", 200);
            b.libraryId = two;
            assert(store.tryAcquire(a));
            assert(store.probe(two, "B").status == EditLockStatus::Free);
            assert(store.tryAcquire(b));
            store.release(one, "A");
            assert(store.probe(two, "A").status == EditLockStatus::HeldByOther);
            store.release(two, "B");
        }
        std::cout << "case 13 (label-keyed sticks keep their cookies apart) OK\n";
    }

    // 14. A cookie an older build wrote under the old name ('_' for every
    //     other character): found, held while its owner lives, removed once
    //     it is stale. One that names another stick is left alone (#330).
    {
        const fs::path old = root / "edit-locks" / "A_B-32000.json";
        LibraryEditLock older = lockFor("OLD", 300);
        older.libraryId = "A B-32000";
        alivePids.insert(300);
        { std::ofstream(old) << FileLibraryEditLockStore::serialize(older); }
        assert(store.probe("A B-32000", "A").status == EditLockStatus::HeldByOther);
        LibraryEditLock mine = lockFor("A", 100);
        mine.libraryId = "A B-32000";
        assert(!store.tryAcquire(mine));
        alivePids.erase(300);
        assert(store.probe("A B-32000", "A").status == EditLockStatus::Stale);
        store.forceRemove("A B-32000");
        assert(!fs::exists(old));
        assert(store.probe("A B-32000", "A").status == EditLockStatus::Free);

        // A stale one is also cleared by taking the lock.
        { std::ofstream(old) << FileLibraryEditLockStore::serialize(older); }
        assert(store.tryAcquire(mine));
        assert(!fs::exists(old));
        store.release("A B-32000", "A");

        // forceRemove keeps an older build's live cookie.
        alivePids.insert(300);
        { std::ofstream(old) << FileLibraryEditLockStore::serialize(older); }
        store.forceRemove("A B-32000");
        assert(fs::exists(old));
        alivePids.erase(300);
        store.forceRemove("A B-32000");
        assert(!fs::exists(old));

        // Another stick's, under the name this one's would have had.
        LibraryEditLock foreign = lockFor("OLD", 300);
        foreign.libraryId = "A_B-32000";
        { std::ofstream(old) << FileLibraryEditLockStore::serialize(foreign); }
        assert(store.probe("A B-32000", "A").status == EditLockStatus::Free);
        store.forceRemove("A B-32000");
        assert(fs::exists(old));
        fs::remove(old);
        std::cout << "case 14 (old-named cookies) OK\n";
    }

    fs::remove_all(root);
    std::cout << "library_edit_lock_store_test: all cases passed\n";
    return 0;
}
