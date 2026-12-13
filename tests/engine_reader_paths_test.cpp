// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// An Engine row with no relative path names no file.
//
// The reader used to join the Engine Library folder with the row's
// relative path unconditionally, so every row without one came out as the
// folder itself: one path shared by all of them. Anything that keys on the
// file -- hot cue choices, conflict grouping -- then took unrelated tracks
// for one. The same fallback caught streaming tracks whenever their
// streamingSource could not be read.
//
// Run over a copy of the fixture's Engine library with one row's path
// emptied and another row marked as a TIDAL track.

#include <sqlite3.h>

#include <djinterop/djinterop.hpp>

#include <cassert>
#include <filesystem>
#include <iostream>
#include <set>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "application/ports/progress_reporter.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;

namespace
{

struct RecordingReporter : seabass::application::ProgressReporter
{
    std::vector<std::string> warnings;
    void start(const std::string &, size_t) override {}
    void tick(size_t) override {}
    void finish() override {}
    void warn(const std::string &message) override { warnings.push_back(message); }
};

void exec(sqlite3 *db, const std::string &sql)
{
    char *error = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        std::cerr << "sqlite: " << (error ? error : "?") << " in: " << sql << "\n";
        sqlite3_free(error);
        assert(false);
    }
}

// Playlist.id of the row with this parent and title, straight from m.db.
std::int64_t playlistRowId(const fs::path &mdb, std::int64_t parent, const std::string &title)
{
    sqlite3 *db = nullptr;
    assert(sqlite3_open_v2(seabass::pathToUtf8(mdb).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    assert(sqlite3_prepare_v2(db, "SELECT id FROM Playlist WHERE parentListId = ? AND title = ?", -1, &stmt, nullptr)
           == SQLITE_OK);
    sqlite3_bind_int64(stmt, 1, parent);
    sqlite3_bind_text(stmt, 2, title.c_str(), -1, SQLITE_TRANSIENT);
    assert(sqlite3_step(stmt) == SQLITE_ROW);
    const std::int64_t id = sqlite3_column_int64(stmt, 0);
    assert(sqlite3_step(stmt) == SQLITE_DONE && "one row");
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return id;
}

}  // namespace

int main()
{
    const fs::path source = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine";
    const fs::path library = seabass::testing::scratchRoot() / "seabass_engine_reader_paths" / "Engine Library";
    std::error_code ec;
    fs::remove_all(library.parent_path(), ec);
    fs::create_directories(library.parent_path());
    fs::copy(source, library, fs::copy_options::recursive);

    const std::string emptiedId = "1";
    const std::string streamingId = "2";
    {
        sqlite3 *db = nullptr;
        const std::string dbPath = seabass::pathToUtf8(library / "Database2" / "m.db");
        assert(sqlite3_open(dbPath.c_str(), &db) == SQLITE_OK);
        exec(db, "UPDATE Track SET path = '' WHERE id = " + emptiedId);
        exec(db, "UPDATE Track SET streamingSource = 'TIDAL' WHERE id = " + streamingId);
        sqlite3_close(db);
    }

    RecordingReporter reporter;
    seabass::infrastructure::engine::LibdjinteropEngineReader reader(seabass::pathToUtf8(library));
    reader.setProgressReporter(reporter);
    const auto tracks = reader.readAll();
    assert(!tracks.empty());

    const std::string folder = seabass::pathToUtf8(library.lexically_normal());
    bool sawEmptied = false;
    bool sawStreaming = false;
    for (const auto &track : tracks) {
        const std::string asDirectory = seabass::pathToUtf8(seabass::pathFromUtf8(track.filePath).lexically_normal());
        if (!track.filePath.empty() && (asDirectory == folder || asDirectory == folder + "/")) {
            std::cerr << "track " << track.sourceId << " has the Engine Library folder as its file: " << track.filePath
                      << "\n";
            assert(false && "no track's file is the library folder itself");
        }
        if (track.sourceId == emptiedId) {
            sawEmptied = true;
            assert(track.filePath.empty() && "no relative path names no file");
        }
        if (track.sourceId == streamingId) {
            sawStreaming = true;
            assert(track.streamingSource == "TIDAL");
        }
    }
    assert(sawEmptied && sawStreaming);
    for (const auto &warning : reporter.warnings) {
        assert(warning.find("streaming sources") == std::string::npos
               && "streaming sources are readable here; the warning is for when they are not");
    }
    std::cout << "case 1 (an empty relative path gives no file, and streaming sources are read) OK\n";

    // Every membership the fixture's playlists give carries the Engine
    // Playlist row's own id (#324), read here from m.db. The fixture has
    // root playlists only.
    {
        std::size_t memberships = 0;
        for (const auto &track : tracks) {
            for (const auto &membership : track.playlists) {
                ++memberships;
                assert(membership.playlistId == playlistRowId(library / "Database2" / "m.db", 0, membership.name));
            }
        }
        assert(memberships > 0);
        std::cout << "case 1b (" << memberships << " memberships carry their Playlist row id) OK\n";
    }

    // Every membership the fixture's playlists give carries the Engine
    // Playlist row's id (#324), and the ids differ per playlist.
    {
        std::size_t memberships = 0;
        std::map<std::string, std::uint32_t> idOfName;
        for (const auto &track : tracks) {
            for (const auto &membership : track.playlists) {
                ++memberships;
                assert(membership.playlistId != 0 && "a membership carries its playlist id");
                const auto [it, added] = idOfName.emplace(membership.name, membership.playlistId);
                assert(it->second == membership.playlistId && "one playlist, one id");
                (void)added;
            }
        }
        assert(memberships > 0);
        std::set<std::uint32_t> distinct;
        for (const auto &entry : idOfName) {
            distinct.insert(entry.second);
        }
        assert(distinct.size() == idOfName.size() && "different playlists, different ids");
        std::cout << "case 1b (" << memberships << " memberships all carry a playlist id) OK\n";
    }

    fs::remove_all(library.parent_path(), ec);

    // An Engine 1.x library: m.db at its top level, no Database2/, and no
    // streamingSource column. Reading streaming sources must not fail there
    // -- failing now fails the whole read -- and it has nothing to warn about.
    {
        const fs::path legacy = seabass::testing::scratchRoot() / "seabass_engine_reader_paths_v1" / "Engine Library";
        fs::remove_all(legacy.parent_path(), ec);
        fs::create_directories(legacy.parent_path());
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(legacy), djinterop::engine::latest_v1_schema);
            djinterop::track_snapshot snapshot;
            snapshot.title = "Legacy";
            snapshot.relative_path = "../Music/legacy.mp3";
            db.create_track(snapshot);
        }
        assert(fs::exists(legacy / "m.db") && !fs::exists(legacy / "Database2"));

        RecordingReporter legacyReporter;
        seabass::infrastructure::engine::LibdjinteropEngineReader legacyReader(seabass::pathToUtf8(legacy));
        legacyReader.setProgressReporter(legacyReporter);
        const auto legacyTracks = legacyReader.readAll();
        assert(legacyTracks.size() == 1);
        assert(legacyTracks[0].streamingSource.empty());
        assert(!legacyTracks[0].filePath.empty());
        assert(legacyReporter.warnings.empty() && "an Engine 1.x library reads without a warning");
        fs::remove_all(legacy.parent_path(), ec);
    }
    // Two playlists of one name in different folders: a path cannot tell
    // them apart, the ids can (#324).
    {
        const fs::path dupes = seabass::testing::scratchRoot() / "seabass_engine_reader_paths_dupes" / "Engine Library";
        fs::remove_all(dupes.parent_path(), ec);
        fs::create_directories(dupes.parent_path());
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(dupes), djinterop::engine::latest_v2_schema);
            djinterop::track_snapshot snapshot;
            snapshot.title = "Member";
            snapshot.relative_path = "../Music/member.mp3";
            auto member = db.create_track(snapshot);
            for (const char *folderName : {"Folder A", "Folder B"}) {
                auto folderList = db.create_root_playlist(folderName);
                auto same = folderList.create_sub_playlist("Same");
                same.add_track_back(member);
            }
        }
        seabass::infrastructure::engine::LibdjinteropEngineReader dupesReader(seabass::pathToUtf8(dupes));
        RecordingReporter dupesReporter;
        dupesReader.setProgressReporter(dupesReporter);
        const auto dupesTracks = dupesReader.readAll();
        assert(dupesTracks.size() == 1);
        const auto &lists = dupesTracks[0].playlists;
        assert(lists.size() == 2);
        assert(lists[0].playlistId != 0 && lists[1].playlistId != 0);
        assert(lists[0].playlistId != lists[1].playlistId && "same name in two folders, two ids");
        assert(lists[0].name != lists[1].name);
        fs::remove_all(dupes.parent_path(), ec);
    }
    std::cout << "case 1c (same-named playlists in two folders get different ids) OK\n";

    // Two playlists of one name in different folders, and a title holding
    // a "/": a path cannot tell them apart, the ids can (#324).
    {
        const fs::path dupes = seabass::testing::scratchRoot() / "seabass_engine_reader_paths_dupes" / "Engine Library";
        fs::remove_all(dupes.parent_path(), ec);
        fs::create_directories(dupes.parent_path());
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(dupes), djinterop::engine::latest_v2_schema);
            djinterop::track_snapshot snapshot;
            snapshot.title = "Member";
            snapshot.relative_path = "../Music/member.mp3";
            auto member = db.create_track(snapshot);
            auto folderA = db.create_root_playlist("Folder A");
            auto folderB = db.create_root_playlist("Folder B");
            folderA.create_sub_playlist("Same").add_track_back(member);
            folderB.create_sub_playlist("Same").add_track_back(member);
            folderA.create_sub_playlist("A/B").add_track_back(member);
        }
        seabass::infrastructure::engine::LibdjinteropEngineReader dupesReader(seabass::pathToUtf8(dupes));
        RecordingReporter dupesReporter;
        dupesReader.setProgressReporter(dupesReporter);
        const auto dupesTracks = dupesReader.readAll();
        assert(dupesTracks.size() == 1);
        assert(dupesReporter.warnings.empty());
        const auto &lists = dupesTracks[0].playlists;
        assert(lists.size() == 3);
        const fs::path mdb = dupes / "Database2" / "m.db";
        const std::int64_t folderA = playlistRowId(mdb, 0, "Folder A");
        const std::int64_t folderB = playlistRowId(mdb, 0, "Folder B");
        std::set<std::uint32_t> seen;
        for (const auto &membership : lists) {
            std::int64_t expected = 0;
            if (membership.name == "Folder A/Same") {
                expected = playlistRowId(mdb, folderA, "Same");
            } else if (membership.name == "Folder B/Same") {
                expected = playlistRowId(mdb, folderB, "Same");
            } else {
                assert(membership.name == "Folder A/A/B" && "a title holding a slash stays one node");
                expected = playlistRowId(mdb, folderA, "A/B");
            }
            assert(expected != 0 && membership.playlistId == expected);
            seen.insert(membership.playlistId);
        }
        assert(seen.size() == 3);
        fs::remove_all(dupes.parent_path(), ec);
        std::cout << "case 1c (same name in two folders, and a slash title, get their own ids) OK\n";
    }

    std::cout << "case 2 (an Engine 1.x library reads, with no streaming sources to find) OK\n";

    std::cout << "engine_reader_paths_test passed\n";
    return 0;
}
