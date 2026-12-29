// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Another program writes while the playlists of an Engine library are read.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <djinterop/track_snapshot.hpp>
#include <sqlite3.h>

#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure;
using djinterop::engine::engine_schema;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "FAIL  ") << what << std::endl;
    failures += ok ? 0 : 1;
}

// Another program's connection, which waits for nobody.
class Other
{
public:
    explicit Other(const std::string &file)
    {
        if (sqlite3_open_v2(file.c_str(), &m_db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            std::cerr << "cannot open " << file << "\n";
            std::abort();
        }
    }
    ~Other() { sqlite3_close(m_db); }
    Other(const Other &) = delete;
    Other &operator=(const Other &) = delete;

    bool run(const std::string &sql) { return sqlite3_exec(m_db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; }
    std::string error() const { return sqlite3_errmsg(m_db); }

private:
    sqlite3 *m_db = nullptr;
};

// While it lives, `then` runs once on this thread, right after the first
// statement `wanted` says yes to has ended, on whichever connection of the
// program: Seabass's own or libdjinterop's.
class AfterStatement
{
public:
    AfterStatement(std::function<bool(const std::string &)> wanted, std::function<void()> then)
        : m_wanted(std::move(wanted)), m_then(std::move(then))
    {
        s_now = this;
        if (sqlite3_auto_extension(reinterpret_cast<void (*)(void)>(&AfterStatement::opened)) != SQLITE_OK) {
            std::cerr << "SQLite takes no hook here\n";
            std::abort();
        }
    }
    ~AfterStatement()
    {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)(void)>(&AfterStatement::opened));
        s_now = nullptr;
    }
    AfterStatement(const AfterStatement &) = delete;
    AfterStatement &operator=(const AfterStatement &) = delete;

    bool ran() const { return m_ran; }

private:
    static int opened(sqlite3 *db, char **, const void *)
    {
        return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, &AfterStatement::ended, nullptr);
    }
    static int ended(unsigned, void *, void *statement, void *)
    {
        AfterStatement *const self = s_now;
        const char *sql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
        if (self != nullptr && !self->m_ran && sql != nullptr && self->m_wanted(sql)) {
            self->m_ran = true;
            self->m_then();
        }
        return 0;
    }

    static AfterStatement *s_now;
    std::function<bool(const std::string &)> m_wanted;
    std::function<void()> m_then;
    bool m_ran = false;
};
AfterStatement *AfterStatement::s_now = nullptr;

// libdjinterop's "SELECT id, nextListId FROM Playlist WHERE ..." and the one
// statement of Seabass's that took its place.
bool readsPlaylistIds(const std::string &sql)
{
    return sql.rfind("SELECT id", 0) == 0 && sql.find("nextListId") != std::string::npos
        && sql.find(" FROM Playlist ") != std::string::npos && sql.find("WHERE id") == std::string::npos;
}

bool beginsARead(const std::string &sql)
{
    return sql.rfind("BEGIN", 0) == 0;
}

std::string errorOf(const std::function<void()> &read)
{
    try {
        read();
    } catch (const std::exception &e) {
        return e.what();
    }
    return {};
}

djinterop::track addTrack(djinterop::database &db, int n)
{
    djinterop::track_snapshot snapshot;
    snapshot.relative_path = "../Contents/" + std::to_string(n) + ".mp3";
    snapshot.title = "Song " + std::to_string(n);
    return db.create_track(snapshot);
}

struct Library
{
    std::string root;
    std::string file;
};

// Top:  Gone, Sets (Peak (Late / Night)), Last
Library makeLibrary(const fs::path &folder, engine_schema schema)
{
    const Library library{pathToUtf8(folder), pathToUtf8(folder / "Database2" / "m.db")};
    fs::create_directories(folder);
    auto db = djinterop::engine::create_database(library.root, schema);
    std::vector<djinterop::track> songs;
    for (int n = 1; n <= 4; ++n) {
        songs.push_back(addTrack(db, n));
    }
    auto gone = db.create_root_playlist("Gone");
    gone.add_track_back(songs[2]);
    gone.add_track_back(songs[0]);
    auto sets = db.create_root_playlist("Sets");
    auto last = db.create_root_playlist("Last");
    last.add_track_back(songs[3]);
    last.add_track_back(songs[0]);
    auto peak = sets.create_sub_playlist("Peak");
    peak.add_track_back(songs[1]);
    auto late = peak.create_sub_playlist("Late / Night");
    late.add_track_back(songs[3]);
    late.add_track_back(songs[2]);
    return library;
}

// #643: another program writes for a moment while the playlists are read. That
// is no damaged library: the read either waits it out or says that it is being
// written, and the reader never has unread playlists to tell of.
void testBriefLock(const fs::path &folder)
{
    const Library library = makeLibrary(folder, djinterop::engine::latest_v2_schema);
    engine::LibdjinteropEngineReader reader(library.root);
    std::unique_ptr<Other> writer;
    std::thread release;
    std::size_t inPlaylists = 0;
    std::string error;
    {
        const AfterStatement hook([](const std::string &sql) { return beginsARead(sql) || readsPlaylistIds(sql); },
                                  [&] {
                                      writer = std::make_unique<Other>(library.file);
                                      if (!writer->run("BEGIN EXCLUSIVE;")) {
                                          std::cerr << "the lock could not be taken: " << writer->error() << "\n";
                                          std::abort();
                                      }
                                      release = std::thread([&] {
                                          std::this_thread::sleep_for(std::chrono::milliseconds(700));
                                          writer.reset();
                                      });
                                  });
        error = errorOf([&] {
            for (const domain::Track &track : reader.readTracks()) {
                inPlaylists += track.playlists.size();
            }
        });
        check(hook.ran(), "a short lock: m.db is locked during the read");
    }
    if (release.joinable()) {
        release.join();
    }
    check(reader.playlistsUnread().empty(), "a short lock is not taken for damage: " + reader.playlistsUnread());
    check(error.empty() ? inPlaylists == 7 : error.find("is being written right now") != std::string::npos,
          "a short lock: every playlist is read, or it is said: " + std::to_string(inPlaylists) + " " + error);
}

}  // namespace

int main()
{
    const fs::path scratch = testing::scratchRoot() / "seabass_engine_playlist_gone_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    testBriefLock(scratch / "brief lock");
    fs::remove_all(scratch, ec);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
