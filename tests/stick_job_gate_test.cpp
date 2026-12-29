// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// StickJobGate (#402): which paths a held stick covers, by the project's
// own path rule, and the SQLite open for writing the gate refuses for
// every writer that opens a database itself; the reads a restore's target
// refuses (#342).

#include <sqlite3.h>

#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::infrastructure::StickJobGate;
using seabass::infrastructure::holdStickForJob;

namespace
{
int failures = 0;
void check(bool ok, const char *what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

// An SQL statement on a connection opened with `flags`: SQLITE_OK or the error.
int run(const fs::path &db, int flags, const char *sql)
{
    sqlite3 *handle = nullptr;
    int rc = sqlite3_open_v2(seabass::pathToUtf8(db).c_str(), &handle, flags, nullptr);
    if (rc == SQLITE_OK) {
        rc = sqlite3_exec(handle, sql, nullptr, nullptr, nullptr);
    }
    sqlite3_close(handle);
    return rc;
}
}  // namespace

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_stick_job_gate_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);

    // Case 1: the root as the stick list spells it (composed "ü"), a path
    // as a catalog spells it (decomposed "u" + U+0308, other case): one
    // stick. A neighbour whose name starts the same is another.
    {
        const fs::path composed = seabass::pathFromUtf8(seabass::pathToUtf8(scratch) + "/M\xC3\xBCller");
        // Below the root, the stick's own file system folds case.
        const fs::path decomposedBelow =
            seabass::pathFromUtf8(seabass::pathToUtf8(scratch) + "/Mu\xCC\x88ller/SEABASS/Caches/DURATIONS.jsonl");
        // The root itself is a mount point on the computer's file system,
        // which tells case apart on Linux (#342): "MÜLLER" is another stick there.
        const fs::path otherCaseRoot =
            seabass::pathFromUtf8(seabass::pathToUtf8(scratch) + "/MU\xCC\x88LLER/Seabass/caches/durations.jsonl");
        const fs::path neighbour = seabass::pathFromUtf8(seabass::pathToUtf8(scratch) + "/M\xC3\xBCller2/Seabass");
        const auto job = holdStickForJob(composed, "backup");
        check(StickJobGate::instance().holds(composed), "the root itself is held");
        check(StickJobGate::instance().holds(decomposedBelow), "another spelling of a path on the stick is held");
        check(StickJobGate::instance().holds(otherCaseRoot) == !seabass::infrastructure::mountPointsKeepCase(),
              "a root in another case is the same stick only where the computer folds case");
        check(!StickJobGate::instance().holds(neighbour), "a stick whose name starts the same is not");
        std::cout << "case 1 (case and Unicode composition do not let a path past the gate) OK\n";
    }
    check(!StickJobGate::instance().holds(seabass::pathFromUtf8(seabass::pathToUtf8(scratch) + "/M\xC3\xBCller")), "let go of");

    // Case 2: a database on a held stick is not opened for writing by a
    // writer that opens SQLite itself; a read still is. Once the job is
    // over, the write goes through.
    {
        const fs::path stick = scratch / "stick";
        fs::create_directories(stick / "Engine Library" / "Database2");
        const fs::path db = stick / "Engine Library" / "Database2" / "m.db";
        check(run(db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, "CREATE TABLE Track(id INTEGER)") == SQLITE_OK,
              "made before the job");
        {
            const auto job = holdStickForJob(stick, "restore");
            check(run(db, SQLITE_OPEN_READWRITE, "INSERT INTO Track VALUES(1)") != SQLITE_OK,
                  "no open for writing while the restore has the stick");
            check(run(db, SQLITE_OPEN_READONLY, "SELECT count(*) FROM Track") == SQLITE_OK, "a read still opens");
            {
                const StickJobGate::OwnWrites own(stick);
                check(run(db, SQLITE_OPEN_READWRITE, "UPDATE Track SET id = id") == SQLITE_OK,
                      "the restore's own last step writes what it restored");
                int others = SQLITE_OK;
                std::thread other([&] { others = run(db, SQLITE_OPEN_READWRITE, "INSERT INTO Track VALUES(1)"); });
                other.join();
                check(others != SQLITE_OK, "another thread is refused meanwhile: the step's writes are its own");
            }
            {
                const StickJobGate::OwnWrites own(scratch / "another stick");
                check(run(db, SQLITE_OPEN_READWRITE, "INSERT INTO Track VALUES(1)") != SQLITE_OK,
                      "nor does a step on another stick write here");
            }
            check(run(db, SQLITE_OPEN_READWRITE, "INSERT INTO Track VALUES(1)") != SQLITE_OK, "and nobody after it");
            const fs::path elsewhere = scratch / "elsewhere.db";
            check(run(elsewhere, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, "CREATE TABLE t(x)") == SQLITE_OK,
                  "a database off the stick is written as before");
        }
        check(run(db, SQLITE_OPEN_READWRITE, "INSERT INTO Track VALUES(1)") == SQLITE_OK,
              "written once the restore is over");
        std::cout << "case 2 (a writer that opens SQLite itself is refused while a job has the stick) OK\n";
    }

    // Case 3: a restore replaces its target's files, so nothing on it is
    // read either (#342): StickDatabaseRead and holdStickRead() refuse,
    // saying why. Another stick reads, and so does a stick a backup has
    // (a backup only reads). Once the restore is over, the target reads.
    {
        using seabass::infrastructure::StickDatabaseRead;
        using seabass::infrastructure::StickReadRefused;
        const fs::path target = scratch / "target";
        const fs::path other = scratch / "other";
        for (const fs::path &stick : {target, other}) {
            fs::create_directories(stick / "Engine Library" / "Database2");
            check(run(stick / "Engine Library" / "Database2" / "m.db", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                      "CREATE TABLE IF NOT EXISTS Track(id INTEGER)") == SQLITE_OK,
                  "made before the job");
        }
        const std::string targetLibrary = seabass::pathToUtf8(target / "Engine Library");
        const std::string otherLibrary = seabass::pathToUtf8(other / "Engine Library");
        // What a read of `library` ends with: "" when it opened, else the refusal.
        const auto readOf = [](const std::string &library) -> std::string {
            try {
                const StickDatabaseRead read = StickDatabaseRead::engine(library);
                (void)seabass::infrastructure::holdStickRead(read.pathUtf8());
                return {};
            } catch (const StickReadRefused &e) {
                return e.what();
            }
        };
        {
            const auto job = holdStickForJob(target, "backup");
            check(readOf(targetLibrary).empty(), "a stick a backup has is read");
        }
        {
            const auto job = holdStickForJob(target, "restore");
            StickJobGate::instance().setReadsRefused(target, true);
            check(StickJobGate::instance().readsRefused(target / "PIONEER"), "the target refuses reads");
            const std::string refused = readOf(targetLibrary);
            check(refused == StickJobGate::readRefusalSentence(), "a read of the target is refused, saying why");
            bool held = false;
            try {
                (void)seabass::infrastructure::holdStickRead(seabass::pathToUtf8(target / "PIONEER" / "rekordbox"
                                                                                 / "exportLibrary.db"));
            } catch (const StickReadRefused &) {
                held = true;
            }
            check(held, "the read hold refuses a database on the target too");
            check(readOf(otherLibrary).empty(), "another stick is read meanwhile");
            {
                const StickJobGate::OwnReads own;
                check(readOf(targetLibrary).empty(), "the restore's own check reads what it wrote");
                std::string elsewhere;
                std::thread other([&] { elsewhere = readOf(targetLibrary); });
                other.join();
                check(!elsewhere.empty(), "another thread is refused meanwhile: the check's reads are its own");
            }
            check(!readOf(targetLibrary).empty(), "and nobody else, before or after it");
            check(StickJobGate::instance().readRefusedRoots().size() == 1, "one stick refuses reads");
        }
        check(!StickJobGate::instance().readsRefused(target), "let go of with the hold");
        check(readOf(targetLibrary).empty(), "the target is read again once the restore is over");
        std::cout << "case 3 (a restore's target is not read, other sticks are) OK\n";

        // A copy from another stick replaces its target the same way (#623),
        // in words of its own, and is no backup or restore, of which only
        // one runs at a time.
        {
            const auto job = holdStickForJob(target, "clone");
            StickJobGate::instance().setReadsRefused(target, true);
            const std::string refused = readOf(targetLibrary);
            check(refused.find("copying a library onto this stick") != std::string::npos
                      && refused.find("restor") == std::string::npos,
                  "a read of a copy's target is refused in words about a copy");
            check(StickJobGate::refusalSentence("clone").find("copying a library onto this stick") != std::string::npos,
                  "and so is a write");
            check(!StickJobGate::instance().firstJob().has_value(), "a copy is no backup or restore");
        }
        std::cout << "case 4 (a copy's target is not read) OK\n";
    }

    fs::remove_all(scratch, ec);
    if (failures != 0) {
        std::cerr << failures << " failed\n";
        return 1;
    }
    std::cout << "stick_job_gate_test: all passed\n";
    return 0;
}
