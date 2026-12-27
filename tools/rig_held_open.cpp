// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The held-open round's checks on one drive (tools/rig-held-open.sh, #520):
// whether Windows tells Seabass who has a library open, on the filesystem
// at hand, and what Seabass makes of it.
//
//   rig_held_open <folder on the drive> <"Engine DJ" binary> <tsv> [--network <folder>]
//
// In <folder> it makes a folder of its own, seabass-held-open, with a small
// SQLite m.db, and takes it away again; nothing else on the drive is
// touched. For each of WAL and rollback mode, with the holder
// (tools/rig_hold_library.cpp, built as "Engine DJ"):
//   a. the question lists the holder by pid and as "Engine DJ", not us;
//   b. the holder writes, still holding it: whether the time moved is noted
//      (on FAT under Windows it should not), and LibraryWatch::mayReplace
//      answers NotNow every time, never Yes;
//   c. once it let go: Changed;
// and once:
//   d. the holder opens and closes the library 1200 times while this asks
//      without a pause: SQLite refused none of its opens;
//   e. how long one question takes, for the library and for an analysis
//      file (p50 and max);
//   f. with --network: a folder on a network drive answers CannotTell.
// Writes one line per check to <tsv> (drive, mode, check, PASS/FAIL/NOTE,
// detail) and exits 1 if any check failed. Windows only.

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/library_watch.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"

using namespace seabass;
using namespace seabass::infrastructure;
namespace fs = std::filesystem;

namespace
{

int failed = 0;
std::ofstream tsv;
std::string drive;

void record(const std::string &mode, const std::string &check, const std::string &result, const std::string &detail)
{
    failed += result == "FAIL" ? 1 : 0;
    tsv << drive << '\t' << mode << '\t' << check << '\t' << result << '\t' << detail << '\n';
    tsv.flush();
    std::cout << result << "  " << drive << " " << mode << " " << check << ": " << detail << "\n";
}

#if defined(_WIN32)

bool waitFor(const fs::path &file, std::chrono::seconds limit)
{
    const auto until = std::chrono::steady_clock::now() + limit;
    std::error_code ec;
    while (!fs::exists(file, ec)) {
        if (std::chrono::steady_clock::now() > until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

bool makeLibrary(const fs::path &db)
{
    std::error_code ec;
    for (const char *suffix : {"", "-wal", "-journal"}) {
        fs::remove(pathFromUtf8(pathToUtf8(db) + suffix), ec);
    }
    fs::create_directories(db.parent_path(), ec);
    sqlite3 *handle = nullptr;
    bool ok = sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK;
    const std::string sql = "PRAGMA journal_mode=DELETE; CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);"
                            "INSERT INTO t VALUES (1, 'aaaaaaaa');"
                            "WITH RECURSIVE n(i) AS (SELECT 2 UNION ALL SELECT i + 1 FROM n WHERE i < 2000) "
                            "INSERT INTO t SELECT i, printf('%0100d', i) FROM n;";
    ok = ok && sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(handle);
    return ok;
}

struct Holder {
    PROCESS_INFORMATION process{};
    bool started = false;
};

Holder startHolder(const fs::path &binary, const std::vector<std::string> &args)
{
    std::wstring command = L"\"" + binary.wstring() + L"\"";
    for (const std::string &arg : args) {
        command += L" \"" + pathFromUtf8(arg).wstring() + L"\"";
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    Holder holder;
    holder.started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &holder.process) != 0;
    return holder;
}

bool ends(Holder &holder)
{
    if (!holder.started) {
        return false;
    }
    const bool ended = WaitForSingleObject(holder.process.hProcess, 60000) == WAIT_OBJECT_0;
    CloseHandle(holder.process.hThread);
    CloseHandle(holder.process.hProcess);
    holder.started = false;
    return ended;
}

void heldChecks(const fs::path &root, const fs::path &binary, bool wal)
{
    const std::string mode = wal ? "wal" : "rollback";
    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    const std::string file = pathToUtf8(db);
    const std::string stop = pathToUtf8(root / ("stop-" + mode));
    std::error_code ec;
    for (const char *suffix : {"", ".open", ".wrote", ".go", ".failed"}) {
        fs::remove(pathFromUtf8(stop + suffix), ec);
    }
    if (!makeLibrary(db)) {
        record(mode, "setup", "FAIL", "could not make the test library " + file);
        return;
    }
    Holder holder = startHolder(binary, {file, stop, mode, "write"});
    if (!holder.started || !waitFor(pathFromUtf8(stop + ".open"), std::chrono::seconds(30))) {
        record(mode, "setup", "FAIL", "the holder did not open the library");
        ends(holder);
        return;
    }

    // a. Who has it.
    const FileHolders holders = whoHasOpen(file);
    bool listed = false;
    bool us = false;
    std::string name;
    for (const auto &[pid, shown] : holders.others) {
        listed = listed || pid == holder.process.dwProcessId;
        us = us || pid == GetCurrentProcessId();
        name = pid == holder.process.dwProcessId ? shown : name;
    }
    record(mode, "a-probe-lists-holder", holders.answer == FileHolders::Answer::Others && listed && !us && name == "Engine DJ" ? "PASS" : "FAIL",
           "answer " + std::to_string(static_cast<int>(holders.answer)) + ", holder listed " + std::to_string(listed) + ", named \"" + name
               + "\", us listed " + std::to_string(us) + ", shown as \"" + holderName(holders) + "\"");

    // b. It writes and keeps it open.
    LibraryWatch watch([] { return false; });
    watch.look(file);
    const std::string log = wal ? file + "-wal" : file;
    const auto before = StickDatabaseStamp::fileStamp(pathFromUtf8(log), 100);
    std::ofstream(pathFromUtf8(stop + ".go")) << "go\n";
    if (!waitFor(pathFromUtf8(stop + ".wrote"), std::chrono::seconds(30))) {
        record(mode, "b-held-write", "FAIL", "the holder did not write");
    } else {
        const auto after = StickDatabaseStamp::fileStamp(pathFromUtf8(log), 100);
        record(mode, "b-time-stays", "NOTE",
               std::string(after.modified == before.modified ? "the time of " : "the time MOVED for ") + pathToUtf8(pathFromUtf8(log).filename())
                   + " (size " + std::to_string(before.size) + " -> " + std::to_string(after.size) + ")");
        int yes = 0;
        int notNow = 0;
        for (int i = 0; i < 20; ++i) {
            std::string why;
            const MayReplace may = watch.mayReplace(file, why);
            yes += may == MayReplace::Yes ? 1 : 0;
            notNow += may == MayReplace::NotNow ? 1 : 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        record(mode, "b-may-replace-not-now", yes == 0 && notNow == 20 ? "PASS" : "FAIL",
               std::to_string(notNow) + " of 20 NotNow, " + std::to_string(yes) + " Yes");
    }

    // c. Let go of.
    std::ofstream(pathFromUtf8(stop)) << "stop\n";
    const bool ended = ends(holder);
    std::string why;
    const MayReplace may = watch.mayReplace(file, why);
    record(mode, "c-changed-after-let-go", ended && may == MayReplace::Changed ? "PASS" : "FAIL",
           std::string(ended ? "" : "the holder did not end; ") + "answer " + std::to_string(static_cast<int>(may)));
}

void reopenAndTiming(const fs::path &root, const fs::path &binary)
{
    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    const std::string file = pathToUtf8(db);
    const std::string stop = pathToUtf8(root / "stop-reopen");
    std::error_code ec;
    for (const char *suffix : {"", ".failed", ".open"}) {
        fs::remove(pathFromUtf8(stop + suffix), ec);
    }
    if (!makeLibrary(db)) {
        record("wal", "setup", "FAIL", "could not make the test library");
        return;
    }
    // d. Nobody refused while asked without a pause.
    Holder holder = startHolder(binary, {file, stop, "wal", "reopen", "1200"});
    int asked = 0;
    while (holder.started && !fs::exists(pathFromUtf8(stop + ".failed"), ec)) {
        (void)whoHasOpen(file);
        (void)whoHasOpen(file + "-wal");
        ++asked;
    }
    ends(holder);
    std::string refused;
    std::ifstream(pathFromUtf8(stop + ".failed")) >> refused;
    record("wal", "d-reopens-not-refused", refused == "0" ? "PASS" : "FAIL",
           refused.empty() ? "the holder gave no count" : refused + " of 1200 opens refused, " + std::to_string(asked) + " questions meanwhile");

    // e. How long a question takes, held and not.
    const fs::path anlz = root / "PIONEER" / "USBANLZ" / "P000" / "0000" / "ANLZ0000.DAT";
    fs::create_directories(anlz.parent_path(), ec);
    std::ofstream(anlz, std::ios::binary) << std::string(4096, 'a');
    holder = startHolder(binary, {file, stop + "-idle", "wal", "idle"});
    waitFor(pathFromUtf8(stop + "-idle.open"), std::chrono::seconds(30));
    for (const auto &[what, path] : {std::pair{std::string("library, held"), file}, std::pair{std::string("analysis file"), pathToUtf8(anlz)}}) {
        std::vector<double> took;
        for (int i = 0; i < 200; ++i) {
            const auto start = std::chrono::steady_clock::now();
            (void)whoHasOpen(path);
            took.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
        std::sort(took.begin(), took.end());
        record("wal", "e-time-per-question", "NOTE",
               what + ": p50 " + std::to_string(took[took.size() / 2]) + " ms, max " + std::to_string(took.back()) + " ms");
    }
    std::ofstream(pathFromUtf8(stop + "-idle")) << "stop\n";
    ends(holder);
}

#endif

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 4) {
        std::cerr << "usage: rig_held_open <folder on the drive> <\"Engine DJ\" binary> <tsv> [--network <folder>]\n";
        return 2;
    }
    const fs::path base = pathFromUtf8(argv[1]);
    const fs::path binary = pathFromUtf8(argv[2]);
    drive = argv[1];
    tsv.open(pathFromUtf8(argv[3]), std::ios::app);
    std::string network;
    for (int i = 4; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--network") {
            network = argv[i + 1];
        }
    }
#if defined(_WIN32)
    const fs::path root = base / "seabass-held-open";
    std::error_code ec;
    if (fs::exists(root, ec)) {
        record("-", "setup", "FAIL", pathToUtf8(root) + " is there already: left by an earlier round? Remove it and run again.");
        return 1;
    }
    for (const bool wal : {true, false}) {
        heldChecks(root, binary, wal);
    }
    reopenAndTiming(root, binary);
    if (!network.empty()) {
        const FileHolders holders = whoHasOpen(network);
        record("-", "f-network-cannot-tell", holders.answer == FileHolders::Answer::CannotTell ? "PASS" : "FAIL",
               network + ": answer " + std::to_string(static_cast<int>(holders.answer)));
    }
    fs::remove_all(root, ec);
    if (ec) {
        record("-", "cleanup", "FAIL", "could not remove " + pathToUtf8(root) + ": " + ec.message());
    }
#else
    (void)base;
    (void)binary;
    record("-", "platform", "FAIL", "the held-open round runs on Windows only");
#endif
    return failed == 0 ? 0 : 1;
}
