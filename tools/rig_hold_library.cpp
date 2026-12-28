// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A program that has a library open as Engine DJ does, for the held-open
// round (tools/rig-held-open.sh, #520). CMake names the binary "Engine DJ",
// the name Seabass has to show for it.
//
//   "Engine DJ" <m.db> <stop file> <wal|rollback> <idle|write|poke|attributes|reopen N|rename N>
//
// idle:       opens the database through SQLite and keeps it open.
// write:      the same, then, once <stop>.go exists, commits one write of the
//             same size into the table "t" (row 1), and keeps it open.
// poke:       opens the file itself, shared for reading and writing, and
//             once <stop>.go exists writes 8 bytes in its middle and keeps it
//             open: the same size and the same first bytes, so only the
//             content tells, and on FAT the time stays until it lets go
//             (#520's very case).
// attributes: opens the file for its attributes only, shared with
//             everybody, as an indexer or a scanner's service may, and keeps
//             it open (Windows only).
// reopen:     opens and closes it N times as fast as it can, each time with
//             one read, and counts the opens SQLite refused.
// rename:     writes a new file beside it and renames that over it N times,
//             as a program that saves by replacing does, and counts the
//             renames that were refused.
//
// Says where it is in files beside the stop file: <stop>.open once it has
// the database, <stop>.wrote after its write, <stop>.failed with the count
// of refused opens or renames. Lets go once <stop> exists (at most ten
// minutes).

#include <sqlite3.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{

// From UTF-8, as std::filesystem::u8path did before it was deprecated.
std::filesystem::path utf8Path(const std::string &text)
{
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

void say(const std::string &file, const std::string &what)
{
    std::ofstream(utf8Path(file), std::ios::binary | std::ios::trunc) << what << "\n";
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
        return std::filesystem::exists(utf8Path(stop), ec);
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
    if (mode == "rename") {
        const int times = argc > 5 ? std::stoi(argv[5]) : 1200;
        const std::filesystem::path target = utf8Path(path);
        std::filesystem::path fresh = target;
        fresh += ".new";
        int failed = 0;
        for (int i = 0; i < times && !stopped(); ++i) {
            std::ofstream(fresh, std::ios::binary | std::ios::trunc) << "a whole new library, round " << i << "\n";
            std::error_code ec;
            // MoveFileExW with MOVEFILE_REPLACE_EXISTING under MSVC and MinGW.
            std::filesystem::rename(fresh, target, ec);
            failed += ec ? 1 : 0;
        }
        std::error_code ec;
        std::filesystem::remove(fresh, ec);
        say(stop + ".failed", std::to_string(failed));
        return 0;
    }
    const auto holdUntilStopped = [&stopped] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::minutes(10);
        while (!stopped() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    };
    const auto waitForGo = [&stop] {
        const auto go = std::chrono::steady_clock::now() + std::chrono::minutes(1);
        std::error_code ec;
        while (!std::filesystem::exists(utf8Path(stop + ".go"), ec) && std::chrono::steady_clock::now() < go) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    if (mode == "poke") {
        // An fstream shares the file for reading and writing on Windows, as
        // SQLite does, though not for deleting.
        std::fstream file(utf8Path(path), std::ios::in | std::ios::out | std::ios::binary);
        file.seekg(0, std::ios::end);
        const std::streamoff size = file.tellg();
        if (!file || size < 4096) {
            std::cerr << "Engine DJ (rig): could not open " << path << " to write in it\n";
            return 1;
        }
        say(stop + ".open", "yes");
        waitForGo();
        const std::streamoff middle = size / 2;
        std::string bytes(8, '\0');
        file.seekg(middle);
        file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        for (char &c : bytes) {
            c = static_cast<char>(c ^ 0x5A);
        }
        file.seekp(middle);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        // To the system, not only to this program's buffer: Windows has the
        // write then, and only the file's time waits for the close.
        file.flush();
        if (!file) {
            std::cerr << "Engine DJ (rig): could not write in " << path << "\n";
            return 1;
        }
        say(stop + ".wrote", "yes");
        holdUntilStopped();
        return 0;
    }
    if (mode == "attributes") {
#if defined(_WIN32)
        HANDLE file = CreateFileW(utf8Path(path).wstring().c_str(), FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            std::cerr << "Engine DJ (rig): could not open " << path << " for its attributes\n";
            return 1;
        }
        say(stop + ".open", "yes");
        holdUntilStopped();
        CloseHandle(file);
        return 0;
#else
        std::cerr << "Engine DJ (rig): attributes only on Windows\n";
        return 1;
#endif
    }

    sqlite3 *db = openLibrary(path, wal);
    if (!db) {
        std::cerr << "Engine DJ (rig): could not open " << path << "\n";
        return 1;
    }
    say(stop + ".open", "yes");
    if (mode == "write") {
        waitForGo();
        // The same size: the size tells nothing, only the content does.
        if (!exec(db, "UPDATE t SET v = CASE WHEN v = 'aaaaaaaa' THEN 'bbbbbbbb' ELSE 'aaaaaaaa' END WHERE id = 1")) {
            sqlite3_close(db);
            return 1;
        }
        say(stop + ".wrote", "yes");
    }
    holdUntilStopped();
    sqlite3_close(db);
    return 0;
}
