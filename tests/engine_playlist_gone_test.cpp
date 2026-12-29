// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The playlists of an Engine library while another connection writes them
// (#643).
//
// Seabass asked libdjinterop for all playlists and then for each one's name.
// One that a save had deleted in between has no row, and the program
// crashed. Here a second connection does just that, right after the
// statement that reads the playlists' ids, whichever code runs it: with the
// old reading this test ends in the crash.
//
// - The memberships and the listing are those of one moment, before the
//   change or after it, on Engine 2.x and 3.x.
// - They are what libdjinterop's own walk gives: the order, the paths of
//   nested folders, a song twice in a list, accented and empty names.
// - A lock that ends is waited out; one that stays fails the read with the
//   words the pages show. The full read does not go on without playlists.
// - A list whose chain has no end comes by id.
// - Songs of the playlists that do not read at all: the full read says so.
// - A playlist is deleted by its id in one transaction, and what a save asks
//   of a list without an end does not crash.
// - A track that goes while its grid is looked at lets no other grid in.
// - Engine 1.x: every playlist's songs, not only the first one's.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <djinterop/track_snapshot.hpp>
#include <sqlite3.h>

#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "unread_engine_playlists_fixture.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure;
using djinterop::engine::engine_schema;
using Clock = std::chrono::steady_clock;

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

void must(const std::string &file, const std::string &sql)
{
    Other db(file);
    if (!db.run(sql)) {
        std::cerr << sql << ": " << db.error() << "\n";
        std::abort();
    }
}

std::int64_t number(const std::string &file, const std::string &sql)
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

// (track, path, place in it, playlist id, titles), sorted by track and else
// in the order given.
using Row = std::tuple<std::int64_t, std::string, int, std::int64_t, std::vector<std::string>>;
using Rows = std::vector<Row>;

Rows sortedByTrack(Rows rows)
{
    std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return std::get<0>(a) < std::get<0>(b); });
    return rows;
}

Rows membershipsOf(const std::string &library)
{
    Rows rows;
    for (const auto &[track, playlists] : engine::enginePlaylistMemberships(library)) {
        for (const domain::PlaylistMembership &in : playlists) {
            rows.emplace_back(track, in.name, in.position, in.playlistId, in.titles);
        }
    }
    return sortedByTrack(std::move(rows));
}

Rows membershipsOfFullRead(const std::string &library)
{
    Rows rows;
    for (const domain::Track &track : engine::LibdjinteropEngineReader(library).readTracks()) {
        for (const domain::PlaylistMembership &in : track.playlists) {
            rows.emplace_back(std::stoll(track.sourceId), in.name, in.position, in.playlistId, in.titles);
        }
    }
    return sortedByTrack(std::move(rows));
}

// What libdjinterop itself says, with nobody writing.
void walk(const std::string &file, const djinterop::playlist &playlist, std::vector<std::string> titles, std::int64_t parent,
          Rows &memberships, std::vector<std::string> &paths)
{
    const std::string name = playlist.name();
    std::string quoted = name;
    for (std::size_t at = 0; (at = quoted.find('\'', at)) != std::string::npos; at += 2) {
        quoted.insert(at, 1, '\'');
    }
    const std::int64_t id = number(
        file, "SELECT id FROM Playlist WHERE parentListId = " + std::to_string(parent) + " AND title = '" + quoted + "'");
    titles.push_back(name);
    std::string path;
    for (const std::string &title : titles) {
        path = path.empty() ? title : path + "/" + title;
    }
    paths.push_back(path);
    int place = 0;
    for (const djinterop::track &track : playlist.tracks()) {
        memberships.emplace_back(track.id(), path, place++, id, titles);
    }
    for (const djinterop::playlist &child : playlist.children()) {
        walk(file, child, titles, id, memberships, paths);
    }
}

std::vector<std::string> listedPaths(const std::string &library)
{
    std::vector<std::string> paths;
    for (const domain::EnginePlaylistInfo &info : engine::listEnginePlaylists(library)) {
        paths.push_back(info.path);
    }
    return paths;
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

// Top:  Été "Gone", Sets (Peak (Late), ""), Last
Library makeLibrary(const fs::path &folder, engine_schema schema)
{
    const Library library{pathToUtf8(folder), pathToUtf8(folder / "Database2" / "m.db")};
    fs::create_directories(folder);
    {
        auto db = djinterop::engine::create_database(library.root, schema);
        std::vector<djinterop::track> songs;
        for (int n = 1; n <= 5; ++n) {
            songs.push_back(addTrack(db, n));
        }
        auto gone = db.create_root_playlist("Été \"Gone\"");
        gone.add_track_back(songs[2]);
        gone.add_track_back(songs[0]);
        auto sets = db.create_root_playlist("Sets");
        auto last = db.create_root_playlist("Last");
        last.add_track_back(songs[4]);
        last.add_track_back(songs[3]);
        last.add_track_back(songs[0]);
        auto peak = sets.create_sub_playlist("Peak");
        peak.add_track_back(songs[1]);
        auto unnamed = sets.create_sub_playlist("Unnamed");
        unnamed.add_track_back(songs[0]);
        auto late = peak.create_sub_playlist("Late / Night");
        late.add_track_back(songs[4]);
        late.add_track_back(songs[2]);
        sets.add_track_back(songs[3]);
    }
    must(library.file, "UPDATE Playlist SET title = '' WHERE title = 'Unnamed';");
    // "Last" holds its first song a second time, at the end: m.db takes that
    // from another library's uuid.
    must(library.file,
         "INSERT INTO PlaylistEntity (listId, trackId, databaseUuid, nextEntityId, membershipReference) "
         "SELECT listId, trackId, 'another', -1, 0 FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title = "
         "'Last') ORDER BY id LIMIT 1;"
         "UPDATE PlaylistEntity SET nextEntityId = (SELECT max(id) FROM PlaylistEntity) WHERE nextEntityId = 0 AND listId = "
         "(SELECT id FROM Playlist WHERE title = 'Last');"
         "UPDATE PlaylistEntity SET nextEntityId = 0 WHERE nextEntityId = -1;");
    return library;
}

void testReads(const fs::path &folder, engine_schema schema, const std::string &name)
{
    const Library library = makeLibrary(folder, schema);

    Rows expected;
    std::vector<std::string> paths;
    {
        auto db = djinterop::engine::load_database(library.root);
        for (const djinterop::playlist &playlist : db.root_playlists()) {
            walk(library.file, playlist, {}, 0, expected, paths);
        }
    }
    expected = sortedByTrack(std::move(expected));
    check(paths == std::vector<std::string>{"Été \"Gone\"", "Sets", "Sets/Peak", "Sets/Peak/Late / Night", "Sets/", "Last"},
          name + ": the library is the one meant");
    check(expected.size() == 11, name + ": with a song twice in one list: " + std::to_string(expected.size()));
    check(membershipsOf(library.root) == expected, name + ": the memberships are libdjinterop's");
    check(membershipsOfFullRead(library.root) == expected, name + ": and the full read's");
    check(listedPaths(library.root) == paths, name + ": the listing is libdjinterop's");
    check(engine::enginePlaylistTracksAtPath(library.root, "Last") == 4
              && engine::enginePlaylistTracksAtPath(library.root, "Sets/Peak/Late / Night") == 2
              && engine::enginePlaylistCountAtPath(library.root, "Sets/") == 1
              && engine::enginePlaylistCountAtPath(library.root, "Peak") == 0,
          name + ": playlists and their songs are counted by path");

    // One change in three places of what is read: a playlist goes, another
    // has a new name, and a third loses a song.
    const std::string change = "BEGIN IMMEDIATE;"
                               "DELETE FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title LIKE '%Gone%');"
                               "DELETE FROM Playlist WHERE title LIKE '%Gone%';"
                               "UPDATE Playlist SET title = 'Renamed' WHERE title = 'Peak';"
                               "DELETE FROM PlaylistEntity WHERE databaseUuid = 'another';"
                               "COMMIT;";
    // Every reader meets it, on its own copy of the library.
    const auto duringARead = [&](const std::string &what, const auto &read) {
        const fs::path copy = folder / "during" / what;
        fs::create_directories(copy);
        fs::copy(folder / "Database2", copy / "Database2", fs::copy_options::recursive);
        const std::string root = pathToUtf8(copy);
        const std::string file = pathToUtf8(copy / "Database2" / "m.db");
        const auto before = read(root);
        bool changed = false;
        auto met = before;
        {
            const AfterStatement hook(readsPlaylistIds, [&] { changed = Other(file).run(change); });
            met = read(root);
            check(hook.ran(), name + ", " + what + ": something changes m.db during the read");
        }
        if (!changed) {
            must(file, change);
        }
        const auto after = read(root);
        check(before != after, name + ", " + what + ": the change can be seen");
        check(met == (changed ? after : before), name + ", " + what + ": all of it is from one moment");
    };
    duringARead("memberships", [](const std::string &root) { return membershipsOf(root); });
    duringARead("full read", [](const std::string &root) { return membershipsOfFullRead(root); });
    duringARead("listing", [](const std::string &root) { return listedPaths(root); });

    // A list and a level without a last one, whose rows name each other the
    // other way round than by id.
    const auto idOf = [&](const std::string &title) {
        return std::to_string(number(library.file, "SELECT id FROM Playlist WHERE title = '" + title + "'"));
    };
    const std::string late = idOf("Late / Night");
    const std::string sets = idOf("Sets");
    const std::string first = std::to_string(number(library.file, "SELECT id FROM Playlist WHERE title LIKE '%Gone%'"));
    must(library.file, "UPDATE PlaylistEntity SET nextEntityId = CASE WHEN nextEntityId = 0 THEN (SELECT min(id) FROM "
                       "PlaylistEntity WHERE listId = " + late + ") ELSE 99999 END WHERE listId = " + late + ";"
                       "UPDATE Playlist SET nextListId = 99999 WHERE id = " + first + ";"
                       "UPDATE Playlist SET nextListId = " + first + " WHERE id = " + sets + ";"
                       "UPDATE Playlist SET nextListId = " + sets + " WHERE title = 'Last';");
    check(listedPaths(library.root) == paths, name + ": a level without an end comes by id");
    check(membershipsOf(library.root) == expected, name + ": and so does a list");
    // What a save asks and does there: libdjinterop read past the end.
    check(engine::engineTracksInAnyPlaylist(library.root).size() == 5, name + ": the songs of a list without an end are in a playlist");
    const std::int64_t held = number(library.file, "SELECT trackId FROM PlaylistEntity WHERE listId = " + late + " LIMIT 1");
    check(!errorOf([&] { (void)engine::removeEngineTracks(library.root, {held}); }).empty()
              && number(library.file, "SELECT count(*) FROM Track") == 5,
          name + ": and are not removed from the library");
    check(engine::deleteEnginePlaylistById(library.root, std::stoll(late)) == 1
              && number(library.file, "SELECT count(*) FROM PlaylistEntity WHERE listId = " + late) == 0,
          name + ": and that list can be deleted");
}

// Rows that do not fit together are read as libdjinterop reads them.
void testOddRows(const fs::path &folder, engine_schema schema, const std::string &name)
{
    const Library library = makeLibrary(folder, schema);
    const std::string last = std::to_string(number(library.file, "SELECT id FROM Playlist WHERE title = 'Last'"));
    // The first two of "Last" both name the third as their next, and "Peak"
    // is in a folder that is gone.
    must(library.file, "UPDATE PlaylistEntity SET nextEntityId = (SELECT id FROM PlaylistEntity WHERE listId = " + last
                           + " ORDER BY id LIMIT 1 OFFSET 2) WHERE id = (SELECT min(id) FROM PlaylistEntity WHERE listId = " + last
                           + ");"
                             "UPDATE Playlist SET parentListId = 4711 WHERE title = 'Peak';");
    Rows expected;
    std::vector<std::string> paths;
    {
        auto db = djinterop::engine::load_database(library.root);
        for (const djinterop::playlist &playlist : db.root_playlists()) {
            walk(library.file, playlist, {}, 0, expected, paths);
        }
    }
    expected = sortedByTrack(std::move(expected));
    check(paths == std::vector<std::string>{"Été \"Gone\"", "Sets", "Sets/", "Last"} && expected.size() == 7,
          name + ": the odd library is the one meant: " + std::to_string(expected.size()));
    check(membershipsOf(library.root) == expected, name + ": two rows with one next, and a parent that is gone, as libdjinterop has them");
    check(listedPaths(library.root) == paths, name + ": in the listing too");
}

// The songs of the playlists do not read, for another reason than a lock. In
// a folder whose name has the words of one.
void testUnread(const fs::path &folder, engine_schema schema, const std::string &name)
{
    const Library library = makeLibrary(folder / "BUSY locked journal", schema);
    const testing::UnreadEnginePlaylists damage(library.file);
    engine::LibdjinteropEngineReader reader(library.root);
    std::size_t tracks = 0;
    std::size_t inPlaylists = 0;
    const std::string error = errorOf([&] {
        for (const domain::Track &track : reader.readTracks()) {
            ++tracks;
            inPlaylists += track.playlists.size();
        }
    });
    check(error.empty() && tracks == 5 && inPlaylists == 0, name + ": the tracks read without their playlists: " + error);
    check(!reader.playlistsUnread().empty() && reader.playlistsUnread().find("being written") == std::string::npos,
          name + ": and the reader says so, and why: " + reader.playlistsUnread());
    const std::string alone = errorOf([&] { (void)membershipsOf(library.root); });
    check(!alone.empty() && alone.find("being written") == std::string::npos,
          name + ": the read of the playlists alone fails: " + alone);
    check(listedPaths(library.root).size() == 6, name + ": their names read");
}

// The playlists themselves do not read: the first page of their table is not
// one SQLite knows. An error, not a library with fewer of them or none (#647).
void testNamesUnread(const fs::path &folder, engine_schema schema, const std::string &name)
{
    const Library library = makeLibrary(folder, schema);
    const auto inPlayerOrder = [&] {
        std::vector<std::string> paths;
        for (const domain::EnginePlaylistInfo &info : engine::listEnginePlaylistsInPlayerOrder(library.root)) {
            paths.push_back(info.path);
        }
        return paths;
    };
    check(inPlayerOrder() == listedPaths(library.root), name + ": in the player's order the library is whole");
    const std::int64_t pageSize = number(library.file, "PRAGMA page_size");
    const std::int64_t page = number(library.file, "SELECT rootpage FROM sqlite_master WHERE type = 'table' AND name = 'Playlist'");
    check(pageSize > 0 && page > 1, name + ": the playlists have a page of their own");
    {
        std::fstream db(pathFromUtf8(library.file), std::ios::in | std::ios::out | std::ios::binary);
        db.seekp((page - 1) * pageSize);
        db << std::string(static_cast<std::size_t>(pageSize), '\xff');
        db.close();
        check(!db.fail(), name + ": the page is written over");
    }
    std::size_t listed = 0;
    const std::string error = errorOf([&] { listed = inPlayerOrder().size(); });
    check(error.find("could not read the playlists") != std::string::npos,
          name + ": playlists that do not read are an error, not " + std::to_string(listed) + " of them: " + error);
}

void testDelete(const fs::path &folder, engine_schema schema, const std::string &name)
{
    const auto treeOfTheWriter = [](const std::string &sql) {
        return sql.rfind("SELECT id, title, parentListId, nextListId FROM Playlist;", 0) == 0;
    };
    const auto idOf = [](const Library &library, const std::string &title) {
        return number(library.file, "SELECT id FROM Playlist WHERE title = '" + title + "'");
    };
    const std::string gone = "DELETE FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title LIKE '%Gone%');"
                             "DELETE FROM Playlist WHERE title LIKE '%Gone%';";
    {
        // Another playlist goes right after the ids are read. The delete by
        // rows never reads them that way; the walk did, and crashed.
        const Library library = makeLibrary(folder / "beside", schema);
        const std::int64_t last = idOf(library, "Last");
        const AfterStatement hook(readsPlaylistIds, [&] { (void)Other(library.file).run(gone); });
        const std::string error = errorOf([&] {
            check(engine::deleteEnginePlaylistById(library.root, last) == 1, name + ": one playlist is deleted");
        });
        check(error.empty() && idOf(library, "Last") == -1, name + ": while another one goes: " + error);
    }
    const Library library = makeLibrary(folder / "alone", schema);
    {
        bool changed = true;
        const AfterStatement hook(treeOfTheWriter, [&] { changed = Other(library.file).run(gone); });
        check(engine::deleteEnginePlaylistById(library.root, idOf(library, "Last")) == 1, name + ": it is deleted by its id");
        check(hook.ran() && !changed, name + ": nobody else writes between the look and the delete");
    }
    const std::int64_t sets = idOf(library, "Sets");
    check(engine::deleteEnginePlaylistById(library.root, sets) == 4, name + ": a folder goes with what is in it");
    check(number(library.file, "SELECT count(*) FROM Playlist") == 1
              && number(library.file, "SELECT count(*) FROM PlaylistEntity WHERE listId NOT IN (SELECT id FROM Playlist)") == 0
              && number(library.file, "SELECT count(*) FROM PlaylistEntity") == 2
              && number(library.file, "SELECT nextListId FROM Playlist") == 0,
          name + ": the other playlist is whole and the last of its level");
    check(engine::deleteEnginePlaylistById(library.root, sets) == 0, name + ": once more, and nothing is left to delete");

    // Two without a title in one folder: each goes by its own id.
    const Library untitled = makeLibrary(folder / "untitled", schema);
    must(untitled.file, "UPDATE Playlist SET title = NULL WHERE title IN ('Peak', '');");
    const std::int64_t second = number(untitled.file, "SELECT max(id) FROM Playlist WHERE title IS NULL");
    const std::string error = errorOf([&] {
        check(engine::deleteEnginePlaylistById(untitled.root, second) == 1, name + ": the second one without a title is deleted");
    });
    check(error.empty() && number(untitled.file, "SELECT count(*) FROM Playlist WHERE title IS NULL") == 1
              && number(untitled.file, "SELECT count(*) FROM Playlist WHERE id = " + std::to_string(second)) == 0,
          name + ": and the first one stays: " + error);
}

// A track goes while its grid and cue points are looked at for another grid,
// after each statement in turn. Never an answer that lets that grid in.
void testTrackGoes(const fs::path &folder)
{
    const fs::path whole = folder / "whole";
    fs::create_directories(whole);
    std::string id;
    {
        auto db = djinterop::engine::create_database(pathToUtf8(whole), djinterop::engine::latest_v2_schema);
        djinterop::track_snapshot snapshot;
        snapshot.relative_path = "../Contents/grid.flac";
        snapshot.title = "Grid";
        snapshot.bpm = 120.0;
        snapshot.sample_rate = 44100.0;
        snapshot.sample_count = 44100ull * 118;
        snapshot.duration = std::chrono::milliseconds(118000);
        snapshot.beatgrid = {{0, 0.0}, {236, 236 * 22050.0}};
        snapshot.hot_cues.assign(8, std::nullopt);
        snapshot.hot_cues[0] = djinterop::hot_cue{"Drop", 20 * 22050.0, djinterop::engine::standard_pad_colors::pad_1};
        id = std::to_string(db.create_track(snapshot).id());
    }
    std::vector<domain::Beat> beats;
    for (int n = 0; n < 230; ++n) {
        domain::Beat beat;
        beat.timeMs = 250.0 + 500.0 * n;  // half a beat from Engine's
        beats.push_back(beat);
    }
    using application::GridOverCues;
    const auto answerOf = [&](const std::string &root) {
        engine::LibdjinteropEngineCueWriter writer(root);
        return application::gridOverRowsCues(writer, id, {}, beats);
    };
    const auto copyTo = [&](const std::string &where) {
        fs::create_directories(folder / where);
        fs::copy(whole / "Database2", folder / where / "Database2", fs::copy_options::recursive);
        return folder / where;
    };
    check(answerOf(pathToUtf8(copyTo("kept"))) == GridOverCues::OffTheBeat, "the other grid would take the cue point off its beat");
    int goesIn = 0;
    int cannotTell = 0;
    int went = 0;
    for (int after = 0; after < 1000; ++after) {
        const fs::path copy = copyTo("after" + std::to_string(after));
        int seen = 0;
        bool deleted = false;
        bool ran = false;
        {
            const AfterStatement hook([&](const std::string &) { return seen++ == after; },
                                      [&] {
                                          deleted = Other(pathToUtf8(copy / "Database2" / "m.db"))
                                                        .run("DELETE FROM Track WHERE id = " + id + ";");
                                      });
            const GridOverCues answer = answerOf(pathToUtf8(copy));
            ran = hook.ran();
            goesIn += answer == GridOverCues::GoesIn ? 1 : 0;
            cannotTell += answer == GridOverCues::CannotTell ? 1 : 0;
        }
        went += deleted ? 1 : 0;
        std::error_code ec;
        fs::remove_all(copy, ec);
        if (!ran) {
            break;
        }
    }
    check(went > 5 && cannotTell > 0, "the track went after " + std::to_string(went) + " of the statements, " + std::to_string(cannotTell)
              + " times too early to tell");
    check(goesIn == 0, "and never was the other grid let in: " + std::to_string(goesIn));
}

void testLocks(const fs::path &folder)
{
    const Library library = makeLibrary(folder, djinterop::engine::latest_v2_schema);
    const Rows expected = membershipsOf(library.root);

    std::unique_ptr<Other> writer;
    const auto lock = [&] {
        writer = std::make_unique<Other>(library.file);
        if (!writer->run("BEGIN EXCLUSIVE;")) {
            std::cerr << "the lock could not be taken: " << writer->error() << "\n";
            std::abort();
        }
    };
    const auto stays = [&](const std::string &what, const std::function<void()> &read) {
        const AfterStatement hook(beginsARead, lock);
        const auto since = Clock::now();
        const std::string error = errorOf(read);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count();
        check(hook.ran(), what + ": m.db is locked during the read");
        check(error.find("the Engine Library is being written right now") == 0
                  && error.find("being written", 40) == std::string::npos && error.find("try again") != std::string::npos,
              what + ": a lock that stays is said: " + error);
        check(ms >= 4000 && ms < 15000, what + ": after one wait: " + std::to_string(ms) + " ms");
        writer.reset();
    };
    stays("memberships", [&] { (void)membershipsOf(library.root); });
    stays("full read", [&] { (void)membershipsOfFullRead(library.root); });
    stays("listing", [&] { (void)listedPaths(library.root); });
    stays("listing in the player's order", [&] { (void)engine::listEnginePlaylistsInPlayerOrder(library.root); });

    {
        std::thread release;
        const AfterStatement hook(beginsARead, [&] {
            lock();
            release = std::thread([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                writer.reset();
            });
        });
        Rows met;
        const std::string error = errorOf([&] { met = membershipsOf(library.root); });
        if (release.joinable()) {
            release.join();
        }
        check(hook.ran() && error.empty() && met == expected, "a lock that ends is waited out: " + error);
    }
}

void testEngine1(const fs::path &folder)
{
    const std::string root = pathToUtf8(folder);
    fs::create_directories(folder);
    std::vector<std::int64_t> songs;
    {
        auto db = djinterop::engine::create_database(root, engine_schema::schema_1_18_0_os);
        auto one = db.create_root_playlist("One");
        auto two = db.create_root_playlist("Zwölf");
        for (int n = 1; n <= 3; ++n) {
            auto song = addTrack(db, n);
            songs.push_back(song.id());
            two.add_track_back(song);
            if (n == 2) {
                one.add_track_back(song);
            }
        }
    }
    const std::string file = pathToUtf8(folder / "m.db");
    const std::int64_t one = number(file, "SELECT id FROM Playlist WHERE title = 'One'");
    const std::int64_t two = number(file, "SELECT id FROM Playlist WHERE title = 'Zwölf'");
    const Rows expected = sortedByTrack({{songs[1], "One", 0, one, {"One"}},
                                         {songs[0], "Zwölf", 0, two, {"Zwölf"}},
                                         {songs[1], "Zwölf", 1, two, {"Zwölf"}},
                                         {songs[2], "Zwölf", 2, two, {"Zwölf"}}});
    check(membershipsOfFullRead(root) == expected, "Engine 1.x: every playlist's songs are read");
    check(membershipsOf(root) == expected, "Engine 1.x: and by the read of the playlists alone");
    const std::string error = errorOf([&] { (void)engine::listEnginePlaylists(root); });
    check(error.find("Engine 1.x") != std::string::npos, "Engine 1.x: no listing to plan a write by: " + error);
}

}  // namespace

int main()
{
    const fs::path scratch = testing::scratchRoot() / "seabass_engine_playlist_gone_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    testReads(scratch / "engine2", djinterop::engine::latest_v2_schema, "Engine 2.x");
    testReads(scratch / "engine3", djinterop::engine::latest_v3_schema, "Engine 3.x");
    for (const auto &[schema, name, folder] :
         {std::tuple{djinterop::engine::latest_v2_schema, "Engine 2.x", "2"}, std::tuple{djinterop::engine::latest_v3_schema, "Engine 3.x", "3"}}) {
        testOddRows(scratch / "odd" / folder, schema, name);
        testUnread(scratch / "unread" / folder, schema, name);
        testNamesUnread(scratch / "names unread" / folder, schema, name);
        testDelete(scratch / "delete" / folder, schema, name);
    }
    testTrackGoes(scratch / "track");
    testLocks(scratch / "locks");
    testEngine1(scratch / "engine1");
    fs::remove_all(scratch, ec);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
