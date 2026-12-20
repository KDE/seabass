// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A write to an Engine library waits for a lock another connection holds for a
// moment, and gives up cleanly on one that stays.
//
// Engine's m.db has a rollback journal, and Seabass reads it where it is:
// a write cannot commit while any connection is reading. libdjinterop's
// own connections had no busy timeout, so a save that met a read failed
// at once with "database is locked" and was rolled back (seen once in
// tst_LibraryHealthHub). Each case below holds the lock on purpose for
// HoldMs while the write runs:
//
// - a playlist deleted and a comment written through libdjinterop;
// - dangling playlist entries removed, on a connection of our own.
//
// A read that meets a lock that stays, taken in the middle of it, fails
// once, after one wait, with no half-read library: every field of every row
// waited in turn, and the rows came back blank. Pages read through the
// catalog cache, which hands the error on and keeps nothing (ScanPage's
// dialog for it: tst_ScanPageTracks, test_aFailedReadIsSaidInADialog).
// The sample rate audit and the beat grids of many tracks are the same.
//
// A read that meets an ordinary write waits for it too, each of the
// library read's own connections included: one without a wait failed the
// whole read with "list Track columns: database is locked".
//
// A PerformanceData row that cannot be deleted with its track is logged and
// fails nothing.
//
// And held for good: the delete fails with "locked" after the wait, not
// at once and not much later, and m.db is as it was.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <sqlite3.h>

#include "application/ports/progress_reporter.hpp"
#include "gui/library_catalog_cache.hpp"
#include "infrastructure/engine/engine_analysis_state.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_sample_rates.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_cleanup_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure;
using Clock = std::chrono::steady_clock;

namespace
{

constexpr int HoldMs = 700;
int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "FAIL  ") << what << "\n";
    failures += ok ? 0 : 1;
}

std::int64_t scalar(const std::string &file, const std::string &sql)
{
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
    std::int64_t value = -1;
    if (sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
        && sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
        value = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return value;
}

std::string bytesOf(const std::string &file)
{
    std::ifstream in(pathFromUtf8(file), std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// A read of m.db in progress, as a page's or a scan's is.
class ReadInProgress
{
public:
    explicit ReadInProgress(const std::string &file)
    {
        bool ok = sqlite3_open_v2(file.c_str(), &m_db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK;
        ok = ok && sqlite3_exec(m_db, "BEGIN; SELECT count(*) FROM Track;", nullptr, nullptr, nullptr) == SQLITE_OK;
        if (!ok) {
            std::cerr << "the lock could not be taken\n";
            std::abort();
        }
    }
    ~ReadInProgress()
    {
        sqlite3_exec(m_db, "COMMIT;", nullptr, nullptr, nullptr);
        sqlite3_close(m_db);
    }

private:
    sqlite3 *m_db = nullptr;
};

// Runs `write` during a read of `file` that takes HoldMs. Returns what it
// threw.
std::string whileRead(const std::string &file, const std::function<void()> &write)
{
    auto lock = std::make_unique<ReadInProgress>(file);
    std::thread release([&lock] {
        std::this_thread::sleep_for(std::chrono::milliseconds(HoldMs));
        lock.reset();
    });
    std::string error;
    try {
        write();
    } catch (const std::exception &e) {
        error = e.what();
    }
    release.join();
    return error;
}

// Another program writing m.db, for as long as this lives.
class WriteInProgress
{
public:
    explicit WriteInProgress(const std::string &file)
    {
        if (sqlite3_open_v2(file.c_str(), &m_db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK
            || sqlite3_busy_timeout(m_db, 20000) != SQLITE_OK
            || sqlite3_exec(m_db, "BEGIN EXCLUSIVE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
            std::cerr << "the write lock could not be taken: " << sqlite3_errmsg(m_db) << "\n";
            std::abort();
        }
    }
    ~WriteInProgress()
    {
        sqlite3_exec(m_db, "ROLLBACK;", nullptr, nullptr, nullptr);
        sqlite3_close(m_db);
    }

private:
    sqlite3 *m_db = nullptr;
};

// Takes the write lock at the tenth row of the stretch named, on the
// thread that reads.
class LockAtTenthRow : public application::ProgressReporter
{
public:
    LockAtTenthRow(std::string file, std::string stretch) : m_file(std::move(file)), m_stretch(std::move(stretch)) {}
    void start(const std::string &label, size_t) override { m_in = label == m_stretch; }
    void tick(size_t current) override
    {
        if (m_in && !lock && current >= 10) {
            lock = std::make_unique<WriteInProgress>(m_file);
            since = Clock::now();
        }
    }
    void finish() override {}
    void warn(const std::string &) override { warnings += lock ? 1 : 0; }

    std::unique_ptr<WriteInProgress> lock;
    Clock::time_point since;
    int warnings = 0;

private:
    std::string m_file;
    std::string m_stretch;
    bool m_in = false;
};

void checkOneWait(Clock::time_point since, const std::string &what)
{
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count();
    check(ms >= 4000 && ms < 15000, what + " after one wait: " + std::to_string(ms) + " ms");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: engine_write_waits_test <anonymized_library fixture>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "seabass_engine_write_waits_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    const fs::path library = scratch / "Engine Library";
    fs::create_directories(library / "Database2");
    fs::copy_file(fixture / "engine" / "Database2" / "m.db", library / "Database2" / "m.db");
    const std::string root = pathToUtf8(library);
    const std::string file = pathToUtf8(library / "Database2" / "m.db");
    const std::string mode = [&] {
        const std::string header = bytesOf(file).substr(0, 20);
        return header.size() == 20 && header[18] == 1 ? "rollback journal" : "not a rollback journal";
    }();
    check(mode == "rollback journal", "m.db has a rollback journal, where a read keeps a commit out");

    const std::string one = std::to_string(scalar(file, "SELECT min(id) FROM Track"));

    std::string error = whileRead(
        file, [&] { engine::deleteEnginePlaylistById(root, engine::resolveEnginePlaylistId(root, std::vector<std::string>{"Playlist 001"})); });
    check(error.empty(), "a playlist is deleted: " + error);
    check(scalar(file, "SELECT count(*) FROM Playlist WHERE title = 'Playlist 001'") == 0, "and is gone");

    error = whileRead(file, [&] {
        engine::LibdjinteropEngineCueWriter(root).writeAnnotation(one, std::nullopt, std::string("waited"));
    });
    check(error.empty(), "a comment is written: " + error);
    check(scalar(file, "SELECT count(*) FROM Track WHERE comment = 'waited'") == 1, "and is there");

    error = whileRead(file, [&] {
        check(engine::removeDanglingPlaylistEntries(file) > 0, "there were dangling entries");
    });
    check(error.empty(), "dangling entries are removed: " + error);

    // Held for good.
    {
        const std::string before = bytesOf(file);
        ReadInProgress held(file);
        const auto started = Clock::now();
        std::string refused;
        try {
            engine::deleteEnginePlaylistById(root, engine::resolveEnginePlaylistId(root, std::vector<std::string>{"Playlist 003"}));
        } catch (const std::exception &e) {
            refused = e.what();
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        check(refused.find("locked") != std::string::npos, "a lock that stays fails the write: " + refused);
        check(ms >= 4000 && ms < 15000, "after the wait, once: " + std::to_string(ms) + " ms");
        check(bytesOf(file) == before, "and m.db is as it was");
    }
    // Sample rates are written row by row, a row that fails left out: on a
    // lock that stays it is the write that fails, after one wait.
    {
        ReadInProgress held(file);
        engine::SampleRateEntry first;
        first.trackId = std::stoll(one);
        first.sampleRateFromFile = 48000.0;
        std::vector<engine::SampleRateEntry> entries{first};
        while (entries.size() < 4) {
            engine::SampleRateEntry next = first;
            next.trackId = scalar(file, "SELECT min(id) FROM Track WHERE id > " + std::to_string(entries.back().trackId));
            entries.push_back(next);
        }
        const auto started = Clock::now();
        const auto repair = engine::repairSampleRates(root, entries, {}, file);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        check(repair.error.find("locked") != std::string::npos && repair.repaired == 0,
              "sample rates fail on the lock: " + repair.error);
        check(ms >= 4000 && ms < 15000, "after one wait, not four: " + std::to_string(ms) + " ms");
    }
    check(!fs::exists(pathFromUtf8(file + "-journal")), "with no journal left beside it");

    const std::int64_t rows = scalar(file, "SELECT count(*) FROM Track");
    {
        const std::vector<std::pair<std::string, std::function<bool()>>> reads = {
            {"the track count",
             [&] { return engine::LibdjinteropEngineReader(root).countTracks() == static_cast<std::size_t>(rows); }},
            {"the analysis state", [&] { return engine::auditAnalysisState(root).error.empty(); }},
            {"the import keys", [&] { return !engine::readEnginePdbImportKeys(root).empty(); }},
            {"the playlist entries no player sees", [&] { return engine::unresolvedPlaylistEntries(root), true; }},
        };
        for (const auto &[name, read] : reads) {
            auto lock = std::make_unique<WriteInProgress>(file);
            std::thread writer([&lock] {
                std::this_thread::sleep_for(std::chrono::milliseconds(HoldMs));
                lock.reset();
            });
            std::string why;
            bool ok = false;
            try {
                ok = read();
            } catch (const std::exception &e) {
                why = e.what();
            }
            writer.join();
            check(ok, name + " waits for a write: " + why);
        }
        // Short writes all the time, so that they meet every connection
        // the library read opens.
        std::atomic<bool> stop{false};
        std::thread writer([&] {
            while (!stop) {
                {
                    const WriteInProgress lock(file);
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
        int whole = 0;
        std::string why;
        for (int i = 0; i < 4; ++i) {
            try {
                whole += static_cast<std::int64_t>(engine::LibdjinteropEngineReader(root).readTracks().size()) == rows;
            } catch (const std::exception &e) {
                why = e.what();
            }
        }
        stop = true;
        writer.join();
        check(whole == 4, "the library is read between short writes: " + std::to_string(whole) + " of 4 " + why);
    }
    {
        gui::LibraryCatalogCache &cache = gui::LibraryCatalogCache::instance();
        LockAtTenthRow reporter(file, "Scanning Engine tracks");
        std::string refused;
        std::size_t read = 0;
        try {
            read = cache.tracksFor("engine", root, gui::LibraryCatalogCache::Detail::Tracks, reporter).size();
        } catch (const std::exception &e) {
            refused = e.what();
        }
        check(reporter.lock != nullptr, "the lock was taken during the read");
        check(refused.find("is being written right now") != std::string::npos && refused.find("locked") != std::string::npos,
              "the read fails: " + (refused.empty() ? std::to_string(read) + " rows" : refused));
        checkOneWait(reporter.since, "the library read");
        check(reporter.warnings == 0, "no row is read on: " + std::to_string(reporter.warnings) + " warnings");
        reporter.lock.reset();
        const auto again = cache.tracksFor("engine", root, gui::LibraryCatalogCache::Detail::Tracks);
        check(static_cast<std::int64_t>(again.size()) == rows, "the next read has every row");
    }
    {
        LockAtTenthRow reporter(file, "Checking sample rates");
        const auto audit = engine::auditSampleRates(root, {}, application::CancellationToken::none(), reporter);
        check(reporter.lock && audit.error.find("locked") != std::string::npos, "the sample rate audit fails: " + audit.error);
        checkOneWait(reporter.since, "the sample rate audit");
    }
    {
        std::vector<std::string> ids;
        for (std::int64_t id = std::stoll(one); id > 0 && ids.size() < 20;
             id = scalar(file, "SELECT coalesce(min(id), 0) FROM Track WHERE id > " + std::to_string(id))) {
            ids.push_back(std::to_string(id));
        }
        std::unique_ptr<WriteInProgress> lock;
        Clock::time_point since;
        int asked = 0;
        std::string why;
        std::vector<std::string> unreadable;
        engine::readBeatGrids(root, ids, [&] {
            if (++asked == 10) {
                lock = std::make_unique<WriteInProgress>(file);
                since = Clock::now();
            }
            return false;
        }, &why, &unreadable);
        check(why.find("locked") != std::string::npos, "the beat grids fail: " + why);
        check(unreadable.size() >= 11 && unreadable.back() == ids.back(), "the tracks left are named unreadable");
        checkOneWait(since, "the beat grids");
    }
    {
        const std::string doomed = std::to_string(scalar(file, "SELECT max(id) FROM Track"));
        sqlite3 *db = nullptr;
        const bool planted = sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK
            && sqlite3_exec(db, "CREATE TRIGGER keep_row BEFORE DELETE ON PerformanceData BEGIN SELECT RAISE(ABORT, "
                                "'kept on purpose'); END;", nullptr, nullptr, nullptr) == SQLITE_OK;
        check(planted, std::string("the trigger is planted: ") + sqlite3_errmsg(db));
        sqlite3_close(db);
        std::string logged;
        error.clear();
        try {
            engine::LibdjinteropEngineCleanupWriter(root, [&](const std::string &line) { logged += line; })
                .removeTrackReplacingWith(doomed, one);
        } catch (const std::exception &e) {
            error = e.what();
        }
        check(error.empty() && scalar(file, "SELECT count(*) FROM Track WHERE id = " + doomed) == 0,
              "the track is removed: " + error);
        check(logged.find("id=" + doomed) != std::string::npos && logged.find("kept on purpose") != std::string::npos,
              "and the row left behind is logged: " + logged);
    }

    fs::remove_all(scratch, ec);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
