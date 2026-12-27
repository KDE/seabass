// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A program that has a library open as Engine DJ does, for the held-open
// round (tools/rig-held-open.sh, #520). CMake names the binary "Engine DJ",
// the name Seabass has to show for it.
//
//   "Engine DJ" <m.db> <stop file> <wal|rollback> <idle|write|reopen N>
//
// idle:    opens the database through SQLite and keeps it open.
// write:   the same, then, once <stop>.go exists, commits one write of the
//          same size into the table "t" (row 1), and keeps it open.
// reopen:  opens and closes it N times as fast as it can, each time with
//          one read, and counts the opens SQLite refused.
//
// Says where it is in files beside the stop file: <stop>.open once it has
// the database, <stop>.wrote after its write, <stop>.failed with the count
// of refused opens. Lets go once <stop> exists (at most ten minutes).

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace
{

void say(const std::string &file, const std::string &what)
{
    std::ofstream(std::filesystem::u8path(file), std::ios::binary | std::ios::trunc) << what << "\n";
}

bool exec(sqlite3 *db, const char *sql)
{
    char *error = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &error);
    if (rc != SQLITE_OK) {
        std::cerr << "Engine DJ (rig): " << sql << ": " << (error ? error : "?") << "\n";
        sqlite3_free(error);
        return false;
    }
    return true;
}

sqlite3 *openLibrary(const std::string &path, bool wal)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return nullptr;
    }
    if (!exec(db, wal ? "PRAGMA journal_mode=WAL" : "PRAGMA journal_mode=DELETE") || !exec(db, "PRAGMA synchronous=NORMAL")
        || !exec(db, "SELECT count(*) FROM t")) {
        sqlite3_close(db);
        return nullptr;
    }
    return db;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 5) {
        std::cerr << "usage: \"Engine DJ\" <m.db> <stop file> <wal|rollback> <idle|write|reopen N>\n";
        return 2;
    }
    const std::string path = argv[1];
    const std::string stop = argv[2];
    const bool wal = std::string(argv[3]) == "wal";
    const std::string mode = argv[4];
    const auto stopped = [&stop] {
        std::error_code ec;
        return std::filesystem::exists(std::filesystem::u8path(stop), ec);
    };

    if (mode == "reopen") {
        const int times = argc > 5 ? std::stoi(argv[5]) : 1200;
        int failed = 0;
        for (int i = 0; i < times && !stopped(); ++i) {
            sqlite3 *db = openLibrary(path, wal);
            failed += db ? 0 : 1;
            sqlite3_close(db);
        }
        say(stop + ".failed", std::to_string(failed));
        return 0;
    }

    sqlite3 *db = openLibrary(path, wal);
    if (!db) {
        std::cerr << "Engine DJ (rig): could not open " << path << "\n";
        return 1;
    }
    say(stop + ".open", "yes");
    if (mode == "write") {
        const auto go = std::chrono::steady_clock::now() + std::chrono::minutes(1);
        std::error_code ec;
        while (!std::filesystem::exists(std::filesystem::u8path(stop + ".go"), ec) && std::chrono::steady_clock::now() < go) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        // The same size: the size tells nothing, only the content does.
        if (!exec(db, "UPDATE t SET v = CASE WHEN v = 'aaaaaaaa' THEN 'bbbbbbbb' ELSE 'aaaaaaaa' END WHERE id = 1")) {
            sqlite3_close(db);
            return 1;
        }
        say(stop + ".wrote", "yes");
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    while (!stopped() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    sqlite3_close(db);
    return 0;
}
