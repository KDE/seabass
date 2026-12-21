// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// StickJobGate (#402): which paths a held stick covers, by the project's
// own path rule, and the SQLite open for writing the gate refuses for
// every writer that opens a database itself.

#include <sqlite3.h>

#include <filesystem>
#include <iostream>
#include <string>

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
            const fs::path elsewhere = scratch / "elsewhere.db";
            check(run(elsewhere, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, "CREATE TABLE t(x)") == SQLITE_OK,
                  "a database off the stick is written as before");
        }
        check(run(db, SQLITE_OPEN_READWRITE, "INSERT INTO Track VALUES(1)") == SQLITE_OK,
              "written once the restore is over");
        std::cout << "case 2 (a writer that opens SQLite itself is refused while a job has the stick) OK\n";
    }

    fs::remove_all(scratch, ec);
    if (failures != 0) {
        std::cerr << failures << " failed\n";
        return 1;
    }
    std::cout << "stick_job_gate_test: all passed\n";
    return 0;
}
