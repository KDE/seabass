// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A read of m.db never touches a journal (#266).
//
// Undo, and a large save, rename a new m.db over the old one. A read that
// was open keeps the old file, and finds the journal of the next write by
// name: no lock on its own file, so to SQLite that is a crashed write. Open
// read-write, the read rolled it back into the old file and deleted it. The
// write failed with "disk I/O error", and a stick pulled just then kept a
// half-written m.db with nothing to repair it from.
//
// Here the swap and the write happen at the tenth row of each read that
// stays open for long. The journal has to be there afterwards, and both
// ends of the write good: committed, and broken off and rolled back.
//
// Once that write is over, the library read starts again by itself and
// gives the new library.
//
// Windows refuses to replace a file that is open. There the swap has to
// fail, the read has to give every row, and the same swap has to work once
// the read is over.
//
// A library a pulled stick left mid-write is still read, whichever read
// meets it first, and the library read puts it back. And Engine 1.x still
// reads.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <sqlite3.h>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_sample_rates.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/sqlite_pending_journal.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure;

namespace
{

#ifdef _WIN32
constexpr bool OpenFileIsKept = true;
#else
constexpr bool OpenFileIsKept = false;
#endif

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

constexpr const char *Half = "SELECT count(*) FROM Track WHERE comment LIKE 'half written%'";

bool journalBeside(const std::string &file)
{
    std::error_code ec;
    return fs::file_size(pathFromUtf8(file + "-journal"), ec) > 0 && !ec;
}

// A write to m.db that has reached the file, and has not been committed.
class HalfWritten
{
public:
    explicit HalfWritten(const std::string &file)
    {
        const bool ok = sqlite3_open_v2(file.c_str(), &m_db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK
            && sqlite3_exec(m_db,
                            // cache_spill is what makes the pages reach the file before
                            // COMMIT (and the journal get its live header); cache_size
                            // alone spills nothing on Apple's SQLite, whose cache_spill
                            // default is 20000 pages.
                            "PRAGMA cache_size = 5; PRAGMA cache_spill = 5; BEGIN IMMEDIATE;"
                            "UPDATE Track SET comment = 'half written ' || hex(zeroblob(400));",
                            nullptr, nullptr, nullptr)
                == SQLITE_OK;
        if (!ok || !journalBeside(file) || !hasPendingJournal(pathFromUtf8(file))) {
            std::cerr << "the write could not be started: " << sqlite3_errmsg(m_db) << "\n";
            std::abort();
        }
    }
    ~HalfWritten() { sqlite3_close(m_db); }

    std::string commit()
    {
        return sqlite3_exec(m_db, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK
            ? std::string()
            : sqlite3_errmsg(m_db) + std::string(", code ") + std::to_string(sqlite3_extended_errcode(m_db));
    }

private:
    sqlite3 *m_db = nullptr;
};

// Calls back once, at the tenth row of the stretch named.
class AtTenthRow : public application::ProgressReporter
{
public:
    AtTenthRow(std::string stretch, std::function<void()> then) : m_stretch(std::move(stretch)), m_then(std::move(then)) {}
    void start(const std::string &label, size_t) override { m_in = label == m_stretch; }
    void tick(size_t current) override
    {
        if (m_in && m_then && current >= 10) {
            std::exchange(m_then, nullptr)();
        }
    }
    void finish() override {}
    void warn(const std::string &) override {}

private:
    std::string m_stretch;
    std::function<void()> m_then;
    bool m_in = false;
};

// m.db and its journal as a stick pulled now would hold them.
void copyAsPulled(const std::string &file, const fs::path &library)
{
    fs::create_directories(library / "Database2");
    for (const char *suffix : {"", "-journal"}) {
        std::error_code ec;
        fs::copy_file(pathFromUtf8(file + suffix), library / "Database2" / (std::string("m.db") + suffix),
                      fs::copy_options::overwrite_existing, ec);
    }
}

std::string dbOf(const fs::path &library)
{
    return pathToUtf8(library / "Database2" / "m.db");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_stale_read_test <anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = fs::path(argv[1]) / "engine";
    const fs::path scratch = testing::scratchRoot() / "seabass_engine_stale_read_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);

    // Each read, given what to do at its tenth row. Returns how much it
    // read, 0 when it says it could not.
    using Then = std::function<void()>;
    const std::vector<std::pair<std::string, std::function<std::size_t(const std::string &, const Then &)>>> reads = {
        {"the library read",
         [](const std::string &root, const Then &then) {
             AtTenthRow reporter("Scanning Engine tracks", then);
             engine::LibdjinteropEngineReader reader(root);
             reader.setProgressReporter(reporter);
             return reader.readTracks().size();
         }},
        {"the sample rate audit",
         [](const std::string &root, const Then &then) {
             AtTenthRow reporter("Checking sample rates", then);
             const auto audit = engine::auditSampleRates(root, {}, application::CancellationToken::none(), reporter);
             return audit.error.empty() ? static_cast<std::size_t>(audit.tracksChecked) : 0;
         }},
        {"the beat grids",
         [](const std::string &root, const Then &then) {
             std::vector<std::string> ids;
             for (int id = 1; id < 60; ++id) {
                 ids.push_back(std::to_string(id));
             }
             int asked = 0;
             std::string error;
             const std::size_t grids = engine::readBeatGrids(root, ids, [&] {
                 if (++asked == 10) {
                     then();
                 }
                 return false;
             }, &error).size();
             return error.empty() ? grids : 0;
         }},
    };
    int n = 0;
    fs::path pulled;
    for (const auto &[name, read] : reads) {
        const fs::path library = scratch / ("stale" + std::to_string(++n));
        fs::copy(fixture, library, fs::copy_options::recursive);
        const std::string file = dbOf(library);
        const std::string undone = pathToUtf8(scratch / "undone.db");
        fs::copy_file(pathFromUtf8(file), pathFromUtf8(undone), fs::copy_options::overwrite_existing);
        const std::size_t undisturbed = OpenFileIsKept ? read(pathToUtf8(library), [] {}) : 0;
        std::unique_ptr<HalfWritten> write;
        std::string said = "read to the end";
        std::size_t got = 0;
        bool refused = false;
        try {
            got = read(pathToUtf8(library), [&] {
                const bool replaced = copyFileDurablyAtomic(undone, file);
                if (OpenFileIsKept) {
                    refused = !replaced;
                    return;
                }
                check(replaced, name + ": m.db is replaced while it reads");
                write = std::make_unique<HalfWritten>(file);
            });
        } catch (const std::exception &e) {
            said = e.what();
        }
        if (OpenFileIsKept) {
            check(refused, name + ": m.db is not replaced while it reads");
            check(got > 0 && got == undisturbed,
                  name + ": reads " + std::to_string(got) + " of " + std::to_string(undisturbed) + " (" + said + ")");
            check(copyFileDurablyAtomic(undone, file), name + ": m.db is replaced once it is over");
            write = std::make_unique<HalfWritten>(file);
        }
        if (!write) {
            check(false, name + ": never came to its tenth row: " + said);
            continue;
        }
        check(journalBeside(file), name + ": leaves the journal of the next write alone (" + said + ")");
        pulled = scratch / ("pulled" + std::to_string(n));
        copyAsPulled(file, pulled);
        const std::string error = write->commit();
        check(error.empty(), name + ": the write is committed: " + error);
        write.reset();
        check(scalar(file, Half) == scalar(file, "SELECT count(*) FROM Track"), name + ": and is whole");

        // The same moment with the stick pulled: every row as it was.
        std::string unread;
        std::size_t rows = 0;
        try {
            rows = engine::LibdjinteropEngineReader(pathToUtf8(pulled)).readTracks().size();
        } catch (const std::exception &e) {
            unread = e.what();
        }
        check(rows > 0 && scalar(dbOf(pulled), Half) == 0,
              name + ": a stick pulled then reads, with nothing half written: " + unread);
    }

    {
        const fs::path library = scratch / "again";
        fs::copy(fixture, library, fs::copy_options::recursive);
        const std::string file = dbOf(library);
        const std::int64_t rows = scalar(file, "SELECT count(*) FROM Track");
        const std::string undone = pathToUtf8(scratch / "undone.db");
        std::thread writer;
        AtTenthRow reporter("Scanning Engine tracks", [&] {
            const bool replaced = copyFileDurablyAtomic(undone, file);
            check(replaced != OpenFileIsKept, OpenFileIsKept ? "m.db is not replaced while the library is read"
                                                             : "m.db is replaced while the library is read");
            if (OpenFileIsKept) {
                return;
            }
            auto write = std::make_unique<HalfWritten>(file);
            writer = std::thread([write = std::move(write)]() mutable {
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                write.reset();
            });
        });
        std::string error;
        std::size_t read = 0;
        try {
            engine::LibdjinteropEngineReader reader(pathToUtf8(library));
            reader.setProgressReporter(reporter);
            read = reader.readTracks().size();
        } catch (const std::exception &e) {
            error = e.what();
        }
        if (writer.joinable()) {
            writer.join();
        }
        check(static_cast<std::int64_t>(read) == rows,
              (OpenFileIsKept ? "the library read has every row: " : "the library read starts again after the write: ")
                  + error);
        check(copyFileDurablyAtomic(undone, file), "m.db is replaced once the library read is over");
    }

    // A journal a pulled stick left, met by a read that is not the library
    // read: answered from a copy with the journal rolled back.
    const fs::path source = scratch / "source";
    fs::copy(fixture, source, fs::copy_options::recursive);
    const std::int64_t first = scalar(dbOf(source), "SELECT min(id) FROM Track");
    const std::size_t playlists = engine::listEnginePlaylists(pathToUtf8(source)).size();
    HalfWritten write(dbOf(source));
    const std::vector<std::pair<std::string, std::function<bool(const std::string &)>>> meets = {
        {"one track",
         [&](const std::string &root) {
             return engine::LibdjinteropEngineReader(root).readTrack(std::to_string(first)).has_value();
         }},
        {"the playlists",
         [&](const std::string &root) { return playlists > 0 && engine::listEnginePlaylists(root).size() == playlists; }},
    };
    for (const auto &[name, read] : meets) {
        const fs::path library = scratch / ("hot" + std::to_string(++n));
        copyAsPulled(dbOf(source), library);
        const std::uint64_t copiesBefore = readCopiesMade();
        std::string error;
        bool answered = false;
        try {
            answered = read(pathToUtf8(library));
        } catch (const std::exception &e) {
            error = e.what();
        }
        check(answered, name + ": read from a library left mid-write: " + error);
        // From a copy, not in place: a read copy was made, and the stick's
        // own journal is still the hot one it was.
        const std::uint64_t copies = readCopiesMade() - copiesBefore;
        check(copies > 0, name + ": answered from a copy: " + std::to_string(copies) + " made");
        check(journalBeside(dbOf(library)) && hasPendingJournal(pathFromUtf8(dbOf(library))),
              name + ": from a copy, the stick left as it was");
    }

    // A journal that cannot be rolled back, as its copy cannot be kept: a
    // file is in the way. The read says so after one try. The folder's
    // name is in the error, and is what readTracks() starts over for.
    {
        const fs::path library = scratch / "unkept";
        copyAsPulled(dbOf(source), library);
        const fs::path home = scratch / "attempt to write a readonly database";
        fs::create_directories(home);
        std::ofstream(home / "recovered") << "in the way";
        paths::setLocalRootOverride(home);
        const std::uint64_t before = pendingJournalCopiesStarted();
        std::string error;
        try {
            engine::LibdjinteropEngineReader(pathToUtf8(library)).readTracks();
        } catch (const std::exception &e) {
            error = e.what();
        }
        paths::setLocalRootOverride({});
        const std::uint64_t tries = pendingJournalCopiesStarted() - before;
        check(error.find("could not be put back: could not keep a copy") != std::string::npos,
              "a library left mid-write whose copy cannot be kept: " + error);
        check(journalBeside(dbOf(library)), "its journal is left alone");
        check(tries == 1, "and it is tried once: " + std::to_string(tries));
    }

    {
        const fs::path old = scratch / "engine1";
        djinterop::engine::create_database(pathToUtf8(old), djinterop::engine::engine_schema::schema_1_18_0_os)
            .create_root_crate("Kept");
        std::string error;
        bool there = false;
        try {
            there = engine::LibdjinteropEngineReader(pathToUtf8(old)).readTracks().empty();
        } catch (const std::exception &e) {
            error = e.what();
        }
        check(there, "Engine 1.x reads: " + error);
    }

    fs::remove_all(scratch, ec);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
