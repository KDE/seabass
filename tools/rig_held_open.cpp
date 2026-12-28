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
// touched. With the holder (tools/rig_hold_library.cpp, built as "Engine DJ"):
//   a. the question lists the holder by pid and as "Engine DJ", not us
//      (WAL and rollback mode);
//   b0. it holds the library and writes nothing: LibraryWatch::mayReplace
//      answers NotNow every time, never Yes;
//   b. it commits a write through SQLite and keeps the library open: the
//      write shows (the -wal fills, the change counter in the first bytes
//      moves), so mayReplace answers Changed every time, never Yes;
//   c. once it let go: Changed;
//   p. #520's very case: it writes 8 bytes in the middle of m.db and keeps
//      it open, so size and first bytes are as they were and on FAT the time
//      too: mayReplace answers Changed every time, never Yes, and Changed
//      once it let go;
// and once:
//   d. the holder opens and closes the library 1200 times while this asks
//      without a pause: SQLite refused none of its opens;
//   e. how long one question takes, for the library and for an analysis
//      file (p50 and max);
//   f. with --network: a folder on a network drive answers CannotTell;
// and two measurements, noted and not judged, that the design depends on:
//   g. a program that has the library open for its attributes only (an
//      indexer, a scanner's service): whether the question lists it, so
//      that a save would wait for it;
//   h. a program that saves export.pdb by renaming a new file over it, 1200
//      times, once alone and once while this asks without a pause: how many
//      of its renames the question's own open made Windows refuse.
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

// Whether a holder counting N opens or renames is still at it: running, not
// done (`done` not there yet), and within `until`. One that died without
// writing `done`, or that hangs, ends the loop that waits for it; past
// `until` it is stopped.
bool stillCounting(Holder &holder, const fs::path &done, std::chrono::steady_clock::time_point until)
{
    std::error_code ec;
    if (!holder.started || fs::exists(done, ec) || WaitForSingleObject(holder.process.hProcess, 0) != WAIT_TIMEOUT) {
        return false;
    }
    if (std::chrono::steady_clock::now() > until) {
        TerminateProcess(holder.process.hProcess, 1);
        return false;
    }
    return true;
}
constexpr std::chrono::minutes CountingLimit{5};

// mayReplace asked 20 times, 100 ms apart.
struct Answers {
    int yes = 0;
    int notNow = 0;
    int changed = 0;
    std::string text() const
    {
        return std::to_string(notNow) + " NotNow, " + std::to_string(changed) + " Changed, " + std::to_string(yes) + " Yes of 20";
    }
};

Answers askTwentyTimes(LibraryWatch &watch, const std::string &file)
{
    Answers answers;
    for (int i = 0; i < 20; ++i) {
        std::string why;
        const MayReplace may = watch.mayReplace(file, why);
        answers.yes += may == MayReplace::Yes ? 1 : 0;
        answers.notNow += may == MayReplace::NotNow ? 1 : 0;
        answers.changed += may == MayReplace::Changed ? 1 : 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return answers;
}

// Clears what an earlier holder left beside `stop`, makes the library and
// starts the holder in `holderMode`; false (and a FAIL line) if it didn't
// get the library.
bool startHolding(Holder &holder, const fs::path &binary, const fs::path &db, const std::string &stop, const std::string &mode,
             const std::string &journal, const std::string &holderMode)
{
    std::error_code ec;
    for (const char *suffix : {"", ".open", ".wrote", ".go", ".failed"}) {
        fs::remove(pathFromUtf8(stop + suffix), ec);
    }
    if (!makeLibrary(db)) {
        record(mode, "setup", "FAIL", "could not make the test library " + pathToUtf8(db));
        return false;
    }
    holder = startHolder(binary, {pathToUtf8(db), stop, journal, holderMode});
    if (!holder.started || !waitFor(pathFromUtf8(stop + ".open"), std::chrono::seconds(30))) {
        record(mode, "setup", "FAIL", "the holder (" + holderMode + ") did not open the library");
        ends(holder);
        return false;
    }
    return true;
}

bool letGo(Holder &holder, const std::string &stop)
{
    std::ofstream(pathFromUtf8(stop)) << "stop\n";
    return ends(holder);
}

// b0: held, nothing written.
void idleChecks(const fs::path &root, const fs::path &binary)
{
    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    const std::string file = pathToUtf8(db);
    const std::string stop = pathToUtf8(root / "stop-idle");
    Holder holder;
    if (!startHolding(holder, binary, db, stop, "wal", "wal", "idle")) {
        return;
    }
    LibraryWatch watch([] { return false; });
    watch.look(file);
    const Answers held = askTwentyTimes(watch, file);
    record("wal", "b0-idle-not-now", held.yes == 0 && held.notNow == 20 ? "PASS" : "FAIL", held.text());
    const bool ended = letGo(holder, stop);
    std::string why;
    const MayReplace may = watch.mayReplace(file, why);
    // On FAT closing moves the time also without a write (#521), so Changed
    // is no fault here.
    record("wal", "c0-after-idle-let-go", "NOTE",
           std::string(ended ? "" : "the holder did not end; ") + "answer " + std::to_string(static_cast<int>(may))
               + " (0 Yes, 1 NotNow, 2 Changed, 3 CannotTell)");
}

void heldChecks(const fs::path &root, const fs::path &binary, bool wal)
{
    const std::string mode = wal ? "wal" : "rollback";
    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    const std::string file = pathToUtf8(db);
    const std::string stop = pathToUtf8(root / ("stop-" + mode));
    Holder holder;
    if (!startHolding(holder, binary, db, stop, mode, mode, "write")) {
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

    // b. It writes through SQLite and keeps it open. The write shows in the
    //    -wal's size or in m.db's first bytes, so the answer is Changed.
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
        const Answers held = askTwentyTimes(watch, file);
        record(mode, "b-held-write-changed", held.yes == 0 && held.changed == 20 ? "PASS" : "FAIL", held.text());
    }

    // c. Let go of.
    const bool ended = letGo(holder, stop);
    std::string why;
    const MayReplace may = watch.mayReplace(file, why);
    record(mode, "c-changed-after-let-go", ended && may == MayReplace::Changed ? "PASS" : "FAIL",
           std::string(ended ? "" : "the holder did not end; ") + "answer " + std::to_string(static_cast<int>(may)));
}

// p. Written in its middle and kept open: nothing but the content tells.
void pokeChecks(const fs::path &root, const fs::path &binary)
{
    const std::string mode = "middle";
    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    const std::string file = pathToUtf8(db);
    const std::string stop = pathToUtf8(root / "stop-middle");
    Holder holder;
    if (!startHolding(holder, binary, db, stop, mode, "rollback", "poke")) {
        return;
    }
    LibraryWatch watch([] { return false; });
    watch.look(file);
    const auto before = StickDatabaseStamp::fileStamp(db, 100);
    std::ofstream(pathFromUtf8(stop + ".go")) << "go\n";
    if (!waitFor(pathFromUtf8(stop + ".wrote"), std::chrono::seconds(30))) {
        record(mode, "p-held-write", "FAIL", "the holder did not write");
    } else {
        const auto after = StickDatabaseStamp::fileStamp(db, 100);
        // Otherwise this case is not the one it is about.
        record(mode, "p-only-the-content-tells", after.size == before.size && after.head == before.head ? "PASS" : "FAIL",
               "size " + std::to_string(before.size) + " -> " + std::to_string(after.size) + ", first bytes "
                   + (after.head == before.head ? "the same" : "DIFFER"));
        record(mode, "p-time-stays", "NOTE", after.modified == before.modified ? "the time stayed while it was held" : "the time MOVED while it was held");
        const Answers held = askTwentyTimes(watch, file);
        record(mode, "p-held-write-changed", held.yes == 0 && held.changed == 20 ? "PASS" : "FAIL", held.text());
    }
    const bool ended = letGo(holder, stop);
    std::string why;
    const MayReplace may = watch.mayReplace(file, why);
    record(mode, "p-changed-after-let-go", ended && may == MayReplace::Changed ? "PASS" : "FAIL",
           std::string(ended ? "" : "the holder did not end; ") + "answer " + std::to_string(static_cast<int>(may)));
}

// g and h: measured, not judged.
void openQuestions(const fs::path &root, const fs::path &binary)
{
    const fs::path db = root / "Engine Library" / "Database2" / "m.db";
    const std::string file = pathToUtf8(db);
    const std::string stop = pathToUtf8(root / "stop-attributes");
    Holder holder;
    if (startHolding(holder, binary, db, stop, "-", "rollback", "attributes")) {
        const FileHolders holders = whoHasOpen(file);
        bool listed = false;
        for (const auto &[pid, shown] : holders.others) {
            listed = listed || pid == holder.process.dwProcessId;
        }
        record("-", "g-attributes-only-holder", "NOTE",
               std::string(listed ? "LISTED: a save would wait for it" : "not listed") + " (answer " + std::to_string(static_cast<int>(holders.answer))
                   + ", " + std::to_string(holders.others.size()) + " other programs)");
        letGo(holder, stop);
    }

    const fs::path pdb = root / "PIONEER" / "rekordbox" / "export.pdb";
    std::error_code ec;
    fs::create_directories(pdb.parent_path(), ec);
    std::ofstream(pdb, std::ios::binary) << std::string(4096, 'p');
    const std::string renames = pathToUtf8(root / "stop-rename");
    const auto renameRound = [&](bool asking, int &questions) {
        for (const char *suffix : {"", ".failed"}) {
            fs::remove(pathFromUtf8(renames + suffix), ec);
        }
        Holder renamer = startHolder(binary, {pathToUtf8(pdb), renames, "rollback", "rename", "1200"});
        questions = 0;
        const auto until = std::chrono::steady_clock::now() + CountingLimit;
        while (stillCounting(renamer, pathFromUtf8(renames + ".failed"), until)) {
            if (asking) {
                (void)whoHasOpen(pathToUtf8(pdb));
                ++questions;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        ends(renamer);
        std::string refused;
        std::ifstream(pathFromUtf8(renames + ".failed")) >> refused;
        return refused.empty() ? std::string("no count (it ended, or was stopped after five minutes)") : refused;
    };
    int none = 0;
    int questions = 0;
    const std::string alone = renameRound(false, none);
    const std::string asked = renameRound(true, questions);
    record("-", "h-rename-over-while-asked", "NOTE",
           asked + " of 1200 renames over export.pdb refused while asked (" + std::to_string(questions) + " questions), " + alone + " of 1200 alone");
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
    const auto until = std::chrono::steady_clock::now() + CountingLimit;
    while (stillCounting(holder, pathFromUtf8(stop + ".failed"), until)) {
        (void)whoHasOpen(file);
        (void)whoHasOpen(file + "-wal");
        ++asked;
    }
    ends(holder);
    std::string refused;
    std::ifstream(pathFromUtf8(stop + ".failed")) >> refused;
    record("wal", "d-reopens-not-refused", refused == "0" ? "PASS" : "FAIL",
           refused.empty() ? "the holder gave no count (it ended, or was stopped after five minutes)" : refused + " of 1200 opens refused, " + std::to_string(asked) + " questions meanwhile");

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
    idleChecks(root, binary);
    for (const bool wal : {true, false}) {
        heldChecks(root, binary, wal);
    }
    pokeChecks(root, binary);
    reopenAndTiming(root, binary);
    openQuestions(root, binary);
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
