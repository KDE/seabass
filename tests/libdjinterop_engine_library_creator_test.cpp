// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <cmath>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>

#include <sqlite3.h>

#include "application/use_cases/scan_library.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"

namespace
{

// Presses Cancel after the first track of the build phase.
class CancelOnFirstTick : public seabass::application::ProgressReporter
{
public:
    explicit CancelOnFirstTick(seabass::application::CancellationToken token) : m_token(std::move(token)) {}
    void start(const std::string &, size_t) override {}
    void tick(size_t) override { m_token.cancel(); }
    void finish() override {}
    void warn(const std::string &) override {}

private:
    seabass::application::CancellationToken m_token;
};

// Presses Cancel as the playlist pass starts: every track is already in
// the scratch library, and nothing has reached the target yet.
class CancelAtPlaylists : public seabass::application::ProgressReporter
{
public:
    explicit CancelAtPlaylists(seabass::application::CancellationToken token) : m_token(std::move(token)) {}
    void start(const std::string &label, size_t) override
    {
        if (label.find("playlist") != std::string::npos) {
            m_token.cancel();
            sawPlaylistPass = true;
        }
    }
    void tick(size_t) override {}
    void finish() override {}
    void warn(const std::string &) override {}
    bool sawPlaylistPass = false;

private:
    seabass::application::CancellationToken m_token;
};

}  // namespace
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/process_liveness.hpp"

#include "scratch_path.hpp"

using namespace seabass::infrastructure::engine;
using seabass::domain::CuePoint;
using seabass::domain::Track;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

Track makeTrack(std::string id, std::string title, std::string artist, std::string filePath, double bpm = 128.0,
                 std::string key = "F#m", double duration = 300.0)
{
    Track t;
    t.sourceId = std::move(id);
    t.title = std::move(title);
    t.artist = std::move(artist);
    t.filePath = std::move(filePath);
    t.bpm = bpm;
    t.key = std::move(key);
    t.durationSeconds = duration;
    t.bitrate = 320;
    t.rating = 4;
    t.comment = "banger";
    t.fileSizeBytes = 12345;
    t.cues = {
        {CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"},
        {CuePoint::Kind::Memory, 0, 500.0, "", ""},
    };
    return t;
}

}  // namespace

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_engine_library_creator_test";
    fs::remove_all(root);
    fs::create_directories(root);
    fs::path enginePath = root / "Engine Library";

    // Case 1: creates tracks + cues, verified by reading them back via
    // the same, already-proven LibdjinteropEngineReader.
    {
        std::vector<Track> tracks = {
            makeTrack("r1", "Song One", "Artist One", pathToUtf8(root / "song1.mp3")),
            makeTrack("r2", "Song Two", "Artist Two", pathToUtf8(root / "song2.mp3"), 140.0, "Gbm", 200.0),
        };
        auto result = EngineLibraryCreator::create(pathToUtf8(enginePath), tracks, EngineSchemaGeneration::V2, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 2);
        assert(result.tracksSkipped == 0);
        assert(result.cuesCopied == 4);

        LibdjinteropEngineReader reader(pathToUtf8(enginePath));
        auto readBack = seabass::application::ScanLibrary(reader).execute();
        assert(readBack.size() == 2);

        bool foundOne = false, foundTwo = false;
        for (const auto &t : readBack) {
            if (t.title == "Song One") {
                foundOne = true;
                assert(t.artist == "Artist One");
                assert(t.bitrate == 320);
                assert(t.rating.has_value() && *t.rating == 4);
                assert(t.comment == "banger");
                assert(t.cues.size() == 2);
            }
            if (t.title == "Song Two") {
                foundTwo = true;
                // "Gbm" and "F#m" are enharmonically the same key --
                // both tracks should read back with a non-empty key
                // string (exact spelling is libdjinterop's own choice).
                assert(!t.key.empty());
            }
        }
        assert(foundOne && foundTwo);
        std::cout << "case 1 (create + read back tracks/cues/metadata) OK\n";
    }

    // Case 2: refuses to overwrite an existing Engine Library.
    {
        std::vector<Track> tracks = {makeTrack("r3", "Song Three", "Artist Three", pathToUtf8(root / "song3.mp3"))};
        auto result = EngineLibraryCreator::create(pathToUtf8(enginePath), tracks, EngineSchemaGeneration::V2, {});
        assert(!result.errorMessage.empty());
        assert(result.tracksCreated == 0);
        std::cout << "case 2 (refuses to overwrite an existing library) OK\n";
    }

    // Case 3: a track with no resolved local file is skipped, not
    // fabricated into the new library.
    {
        fs::path secondEnginePath = root / "Engine Library 2";
        Track noFile = makeTrack("r4", "No File", "Nobody", "");
        std::vector<Track> tracks = {noFile};
        auto result = EngineLibraryCreator::create(pathToUtf8(secondEnginePath), tracks, EngineSchemaGeneration::V2, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 0);
        assert(result.tracksSkipped == 1);
        std::cout << "case 3 (track with no local file is skipped) OK\n";
    }

    // Case 4: the Information row is where Engine keeps it -- exactly one,
    // at id 1 -- at every schema generation this feature offers.
    //
    // Not a detail. That table is where the schema version lives, so it is
    // the first thing anything reading the library looks at, and a Prime 4
    // rejected a real stick as corrupt over it. libdjinterop's 3.0.2
    // creator used to seed the table's AUTOINCREMENT counter before
    // inserting the row, landing it at id 2, and this project corrected it
    // afterwards; the fix is upstream now (17ea4f70) and the correction is
    // gone. What is left guards the vendored checkout itself: if a bump
    // ever brings the bug back, or a new schema generation grows its own
    // version of it, this fails before any hardware sees it.
    {
        const EngineSchemaGeneration generations[] = {EngineSchemaGeneration::V1, EngineSchemaGeneration::V2,
                                                       EngineSchemaGeneration::V3};
        int which = 0;
        for (EngineSchemaGeneration generation : generations) {
            fs::path path = root / ("Engine Library gen" + std::to_string(++which));
            std::vector<Track> tracks = {makeTrack("r1", "Song One", "Artist One", pathToUtf8(root / "song1.mp3"))};
            auto result = EngineLibraryCreator::create(pathToUtf8(path), tracks, generation, {});
            if (!result.errorMessage.empty()) {
                // Say which generation and why: an assertion that hides the
                // reason costs an hour every time this fires. On cerr, because
                // abort() throws away whatever is still sitting in cout.
                std::cerr << "generation " << which << " failed: " << result.errorMessage << "\n";
            }
            assert(result.errorMessage.empty());
            assert(result.tracksCreated == 1);

            // 1.x keeps m.db at the library root, 2.x and 3.x under Database2.
            fs::path dbFile = path / "Database2" / "m.db";
            if (!fs::exists(dbFile)) {
                dbFile = path / "m.db";
            }
            assert(fs::exists(dbFile));

            sqlite3 *db = nullptr;
            const std::string dbPath = pathToUtf8(dbFile);
            assert(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(db, "SELECT count(*), coalesce(min(id), 0) FROM Information;", -1, &stmt,
                                       nullptr)
                   == SQLITE_OK);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            const int rows = sqlite3_column_int(stmt, 0);
            const int firstId = sqlite3_column_int(stmt, 1);
            sqlite3_finalize(stmt);
            sqlite3_close(db);
            assert(rows == 1);
            assert(firstId == 1);
        }
        std::cout << "case 4 (Information row at id 1, every schema generation) OK\n";
    }

    // Case 4b (issue #42): a library made from a rekordbox export records
    // that export's sequence as imported, at every schema generation that
    // has the column, so a player does not offer on first insert to
    // import the rekordbox library over the one just made. Without a
    // sequence it stays at what libdjinterop writes, which is 0.
    for (const auto generation : {EngineSchemaGeneration::V2, EngineSchemaGeneration::V3}) {
        const fs::path given = root / ("Engine Library seq " + std::to_string(static_cast<int>(generation)));
        const fs::path none = root / ("Engine Library noseq " + std::to_string(static_cast<int>(generation)));
        std::vector<Track> tracks = {makeTrack("s1", "Seq", "Artist", pathToUtf8(root / "song1.mp3"))};
        auto result = EngineLibraryCreator::create(pathToUtf8(given), tracks, generation, {},
                                                   seabass::application::NullProgressReporter::instance(),
                                                   seabass::application::CancellationToken::none(), 777);
        assert(result.errorMessage.empty() && result.rekordboxImportRecorded);
        assert(seabass::infrastructure::engine::readRekordboxImportState(pathToUtf8(given), {}).engineCounter == 777);
        auto plain = EngineLibraryCreator::create(pathToUtf8(none), tracks, generation, {});
        assert(plain.errorMessage.empty() && !plain.rekordboxImportRecorded);
        assert(seabass::infrastructure::engine::readRekordboxImportState(pathToUtf8(none), {}).engineCounter == 0);
    }
    std::cout << "case 4b (a created library records the export it was made from as imported) OK\n";

    // Case 5: playlists come across, with their folder structure and in
    // the order the source recorded -- a playlist is not a set, and a DJ
    // notices immediately when it is treated as one.
    {
        fs::path path = root / "Engine Library playlists";
        Track first = makeTrack("r1", "Opener", "Artist One", pathToUtf8(root / "song1.mp3"));
        Track second = makeTrack("r2", "Closer", "Artist Two", pathToUtf8(root / "song2.mp3"), 140.0, "Gbm", 200.0);
        Track third = makeTrack("r3", "Middle", "Artist Three", pathToUtf8(root / "song3.mp3"));
        // Deliberately out of order in the input, and in two playlists
        // that share one folder, so both the ordering and the folder
        // reuse are actually exercised. Memberships name their playlist
        // by its id in the source tree, not by its spelled path.
        first.playlists = {{"Techno/Peak Time", 0, 2}};
        third.playlists = {{"Techno/Peak Time", 1, 2}};
        second.playlists = {{"Techno/Peak Time", 2, 2}, {"Techno/Warm Up", 0, 3}};
        std::vector<Track> tracks = {second, third, first};
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            {"Techno", true, 1, 0, "Techno"},
            {"Techno/Peak Time", false, 2, 1, "Peak Time"},
            {"Techno/Warm Up", false, 3, 1, "Warm Up"},
        };

        auto result = EngineLibraryCreator::create(pathToUtf8(path), tracks, EngineSchemaGeneration::V2, tree,
                                                   seabass::application::NullProgressReporter::instance(),
                                                   seabass::application::CancellationToken::none(), std::nullopt, {}, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 3);
        // Two playlists plus the "Techno" folder they share.
        assert(result.playlistsCreated == 3);

        LibdjinteropEngineReader reader(pathToUtf8(path));
        auto readBack = seabass::application::ScanLibrary(reader).execute();
        assert(readBack.size() == 3);

        std::map<int, std::string> peakTime;
        bool warmUpHasCloser = false;
        for (const auto &t : readBack) {
            for (const auto &membership : t.playlists) {
                if (membership.name == "Techno/Peak Time") {
                    peakTime[membership.position] = t.title;
                }
                if (membership.name == "Techno/Warm Up" && t.title == "Closer") {
                    warmUpHasCloser = true;
                }
            }
        }
        assert(peakTime.size() == 3);
        assert(peakTime[0] == "Opener");
        assert(peakTime[1] == "Middle");
        assert(peakTime[2] == "Closer");
        assert(warmUpHasCloser);
        std::cout << "case 5 (playlists, their folders and their order) OK\n";
    }

    // Case 6 (issue #326): the new library's tree is built from the source
    // tree's nodes (ids and parents), never from joined path strings, and
    // whatever cannot be created is counted and named in the result.
    {
        fs::path path = root / "Engine Library shapes";
        Track twin1 = makeTrack("s1", "Twin One", "Artist", pathToUtf8(root / "song1.mp3"));
        Track twin2 = makeTrack("s2", "Twin Two", "Artist", pathToUtf8(root / "song2.mp3"));
        Track slash = makeTrack("s3", "Slashy", "Artist", pathToUtf8(root / "song3.mp3"));
        Track semi = makeTrack("s4", "Semicolon", "Artist", pathToUtf8(root / "song4.mp3"));
        Track child = makeTrack("s5", "Child", "Artist", pathToUtf8(root / "song5.mp3"));
        twin1.playlists = {{"Twin", 0, 10}};
        twin2.playlists = {{"Twin", 0, 11}};            // same path as id 10, another playlist
        slash.playlists = {{"A/B", 0, 20}};              // a "/" inside the name
        semi.playlists = {{"Bad;Name", 0, 30}};          // a ";" inside the name
        child.playlists = {{"No;Folder/Child", 0, 41}};  // under a folder that cannot be created
        Track deep = makeTrack("s6", "Deep", "Artist", pathToUtf8(root / "song6.mp3"));
        deep.playlists = {{"Deep/Deeper/Deepest", 0, 72}};  // three levels down
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            {"Twin", false, 10, 0, "Twin"},
            {"Twin", false, 11, 0, "Twin"},
            {"A/B", false, 20, 0, "A/B"},
            {"Bad;Name", false, 30, 0, "Bad;Name"},
            {"No;Folder", true, 40, 0, "No;Folder"},
            {"No;Folder/Child", false, 41, 40, "Child"},
            {"Empty", false, 50, 0, "Empty"},  // a playlist with no tracks at all
            // A folder and a playlist with one name in one parent: Engine
            // keeps one sibling of a name whatever it is, the first in the
            // source's order (here the folder, by id) is created and the
            // playlist is named as not created.
            {"Mix", true, 60, 0, "Mix"},
            {"Mix", false, 61, 0, "Mix"},
            {"Deep", true, 70, 0, "Deep"},
            {"Deep/Deeper", true, 71, 70, "Deeper"},
            {"Deep/Deeper/Deepest", false, 72, 71, "Deepest"},
        };
        std::vector<Track> tracks = {twin1, twin2, slash, semi, child, deep};

        auto result = EngineLibraryCreator::create(pathToUtf8(path), tracks, EngineSchemaGeneration::V2, tree,
                                                   seabass::application::NullProgressReporter::instance(),
                                                   seabass::application::CancellationToken::none(), std::nullopt, {}, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 6);
        // Created: the first "Twin" and "A/B", "Empty", the "Mix" folder
        // and the three levels of "Deep" (see below). Engine allows only one
        // sibling of a given name, so the second "Twin" cannot be created;
        // Engine refuses a ";" in a title, so "Bad;Name" and the "No;Folder"
        // folder cannot either, and with the folder gone its child has no
        // place to go.
        assert(result.playlistsCreated == 7);
        assert(result.playlistsNotCreated.size() == 5);
        using Why = seabass::infrastructure::engine::PlaylistNotCreatedWhy;
        assert(result.playlistsNotCreated[0].path == "Twin" && "the uncreatable twin is named, not merged");
        assert(result.playlistsNotCreated[0].why == Why::SameNameInFolder);
        assert(result.playlistsNotCreated[1].path == "Bad;Name");
        assert(result.playlistsNotCreated[1].why == Why::NameNotAccepted);
        assert(result.playlistsNotCreated[2].path == "No;Folder");
        assert(result.playlistsNotCreated[3].path == "No;Folder/Child" && "the child is named, not moved to the top");
        assert(result.playlistsNotCreated[3].why == Why::FolderNotCreated);
        assert(result.playlistsNotCreated[4].path == "Mix");
        assert(result.playlistsNotCreated[4].why == Why::SameNameInFolder);
        assert(seabass::infrastructure::engine::describePlaylistNotCreated(result.playlistsNotCreated[0])
               == "Twin (same name as another playlist in that folder)");

        sqlite3 *db = nullptr;
        const std::string dbPath = pathToUtf8(path / "Database2" / "m.db");
        assert(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        const auto countOf = [db](const std::string &sql) {
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            const int value = sqlite3_column_int(stmt, 0);
            sqlite3_finalize(stmt);
            return value;
        };
        // A "/" in a name is part of the name: one root playlist titled
        // "A/B", not a folder "A" with a child "B".
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'A/B' AND parentListId = 0;") == 1);
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'A';") == 0);
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'B';") == 0);
        // Its track landed in it.
        assert(countOf("SELECT count(*) FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title = "
                       "'A/B' AND parentListId = 0);")
               == 1);
        // Twin paths: one Engine playlist, holding only the first twin's
        // track -- the second was reported, not merged in.
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Twin' AND parentListId = 0;") == 1);
        assert(countOf("SELECT count(*) FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title = "
                       "'Twin' AND parentListId = 0);")
               == 1);
        // A ";" in a name: no such playlist, and it is in the result.
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Bad;Name';") == 0);
        // The child of an uncreatable folder did not land at the top level.
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Child';") == 0);
        // An empty playlist is created, with no entries.
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Empty' AND parentListId = 0;") == 1);
        assert(countOf("SELECT count(*) FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title = "
                       "'Empty');")
               == 0);
        // Folder "Mix" and playlist "Mix" in one parent: one Engine playlist
        // of that name, the folder (first in the source's order).
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Mix';") == 1);
        // Three levels deep: each under the one above, the track in the last.
        assert(countOf("SELECT count(*) FROM Playlist c JOIN Playlist b ON c.parentListId = b.id JOIN Playlist a ON "
                       "b.parentListId = a.id WHERE a.title = 'Deep' AND a.parentListId = 0 AND b.title = 'Deeper' "
                       "AND c.title = 'Deepest';")
               == 1);
        assert(countOf("SELECT count(*) FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title = "
                       "'Deepest');")
               == 1);
        sqlite3_close(db);
        std::cout << "case 6 (the tree is built from ids and parents; uncreatable nodes are named) OK\n";
    }

    // Case 7 (issue #326 follow-up): nothing is dropped silently when the
    // tree and the memberships disagree, a node whose parent the tree lacks
    // is named by its own path, and siblings are created in the source's
    // sort order, which Engine's own sibling list then reads back in.
    {
        using Why = seabass::infrastructure::engine::PlaylistNotCreatedWhy;
        fs::path path = root / "Engine Library disagreeing";
        Track one = makeTrack("t1", "One", "Artist", pathToUtf8(root / "song1.mp3"));
        Track two = makeTrack("t2", "Two", "Artist", pathToUtf8(root / "song2.mp3"));
        one.playlists = {{"Ghost", 0, 999}, {"No id", 0, 0}, {"Zed", 0, 2}};  // 999 is no node, 0 is no id
        two.playlists = {{"Ghost", 0, 999}};
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            // id order is Mid, Zed, Alpha; alphabetical is Alpha, Mid, Zed;
            // the source's own order (sortOrder) is Zed, Alpha, Mid.
            {"Mid", false, 1, 0, "Mid", 2},
            {"Zed", false, 2, 0, "Zed", 0},
            {"Alpha", false, 3, 0, "Alpha", 1},
            // The parent id 500 is not in the tree: named by its own path.
            {"Gone/Orphan", false, 81, 500, "Orphan", 0},
        };
        auto result = EngineLibraryCreator::create(pathToUtf8(path), {one, two}, EngineSchemaGeneration::V2, tree);
        assert(result.errorMessage.empty());
        assert(result.playlistsCreated == 3);
        std::set<std::string> named;
        for (const auto &entry : result.playlistsNotCreated) {
            named.insert(entry.path);
            assert(entry.path == "Gone/Orphan" ? entry.why == Why::FolderNotCreated : entry.why == Why::NotInSourceTree);
        }
        assert((named == std::set<std::string>{"Ghost", "No id", "Gone/Orphan"}));
        assert(result.playlistsNotCreated.size() == 3 && "one entry per playlist, not per membership");

        // A caller that has no tree is told about every playlist, not silently
        // given none.
        fs::path bare = root / "Engine Library no tree";
        auto noTree = EngineLibraryCreator::create(pathToUtf8(bare), {one}, EngineSchemaGeneration::V2, {});
        assert(noTree.playlistsCreated == 0);
        assert(noTree.playlistsNotCreated.size() == 3);

        // Sibling order, read back through Engine's own nextListId chain.
        sqlite3 *db = nullptr;
        const std::string dbPath = pathToUtf8(path / "Database2" / "m.db");
        assert(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        std::map<int, std::pair<std::string, int>> byId;  // id -> title, next
        sqlite3_stmt *stmt = nullptr;
        assert(sqlite3_prepare_v2(db, "SELECT id, title, nextListId FROM Playlist WHERE parentListId = 0;", -1, &stmt,
                                  nullptr) == SQLITE_OK);
        std::set<int> successors;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            byId[sqlite3_column_int(stmt, 0)] = {reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1)),
                                                sqlite3_column_int(stmt, 2)};
            successors.insert(sqlite3_column_int(stmt, 2));
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        assert(byId.size() == 3);
        std::vector<std::string> order;
        for (const auto &[id, row] : byId) {
            if (successors.count(id) == 0) {  // nobody points at it: the head
                for (int at = id; at != 0 && order.size() < 4; at = byId.count(at) ? byId[at].second : 0) {
                    order.push_back(byId[at].first);
                }
            }
        }
        assert((order == std::vector<std::string>{"Zed", "Alpha", "Mid"}));
        std::cout << "case 7 (disagreements are named; siblings follow the source's order) OK\n";
    }

    // The player is asked to do the analysis itself. This project has no
    // waveform to give -- no rekordbox->Engine waveform conversion exists
    // yet -- and libdjinterop marks every track it creates as analysed,
    // which leaves a player believing there is nothing to do and drawing
    // an empty waveform for ever. A created library therefore goes out in
    // the state Engine's own rekordbox import leaves behind: unanalysed,
    // with the analysis columns empty and the cues still there.
    {
        const EngineSchemaGeneration modern[] = {EngineSchemaGeneration::V2, EngineSchemaGeneration::V3};
        int which = 0;
        for (EngineSchemaGeneration generation : modern) {
            fs::path path = root / ("Engine Library analysis" + std::to_string(++which));
            std::vector<Track> tracks = {makeTrack("r1", "Song One", "Artist One", pathToUtf8(root / "song1.mp3"))};
            auto result = EngineLibraryCreator::create(pathToUtf8(path), tracks, generation, {});
            assert(result.errorMessage.empty());
            assert(result.tracksCreated == 1);
            assert(result.tracksLeftForDeviceAnalysis == result.tracksCreated);

            sqlite3 *db = nullptr;
            const std::string dbPath = pathToUtf8(path / "Database2" / "m.db");
            assert(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
            const auto count = [db](const char *sql) {
                sqlite3_stmt *stmt = nullptr;
                assert(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK);
                assert(sqlite3_step(stmt) == SQLITE_ROW);
                const int value = sqlite3_column_int(stmt, 0);
                sqlite3_finalize(stmt);
                return value;
            };
            assert(count("SELECT count(*) FROM Track;") == 1);
            assert(count("SELECT count(*) FROM Track WHERE isAnalyzed <> 0;") == 0);
            assert(count("SELECT count(*) FROM PerformanceData WHERE trackData IS NOT NULL "
                          "OR overviewWaveFormData IS NOT NULL OR beatData IS NOT NULL;")
                   == 0);
            // The cues are not analysis output and must survive it.
            assert(count("SELECT count(*) FROM PerformanceData WHERE quickCues IS NOT NULL;") == 1);
            sqlite3_close(db);

            // And the library still reads back, NULL analysis columns and all,
            // exactly as a Denon-written stick full of them does.
            LibdjinteropEngineReader reader(pathToUtf8(path));
            auto readBack = seabass::application::ScanLibrary(reader).execute();
            assert(readBack.size() == 1);
            assert(readBack.front().title == "Song One");
            assert(readBack.front().cues.size() == 2);
        }

        // A 1.x library keeps this flag somewhere else entirely, and no 1.x
        // hardware has been available to check it, so it is left alone --
        // and says so rather than claiming tracks it did not touch.
        fs::path v1Path = root / "Engine Library analysis v1";
        std::vector<Track> v1Tracks = {makeTrack("r1", "Song One", "Artist One", pathToUtf8(root / "song1.mp3"))};
        auto v1Result = EngineLibraryCreator::create(pathToUtf8(v1Path), v1Tracks, EngineSchemaGeneration::V1, {});
        assert(v1Result.errorMessage.empty());
        assert(v1Result.tracksCreated == 1);
        assert(v1Result.tracksLeftForDeviceAnalysis == 0);
        std::cout << "case (tracks handed to the player for analysis) OK\n";
    }

    // Cover art: pointed at on EVERY schema generation, and named from
    // the bytes rather than from whatever the source file was called.
    //
    // Both halves shipped broken. The UPDATE said `albumArtId`, which is
    // the 2.x/3.x spelling; a V1 library declares [idAlbumArt], so on V1
    // the image was copied and the AlbumArt row inserted and then the
    // UPDATE threw into a per-track catch -- covers under Artwork/ that
    // nothing referenced, orphan rows, and artworkCopied == 0, which
    // reads as "this library had no art to copy". And the extension came
    // from the source's own name, so a PNG called cover.jpg was written
    // as <hash>.jpg: a file whose name promises a format it does not
    // hold, to a player that has only the name to go on.
    {
        // A real PNG and a real JPEG, each deliberately misnamed.
        const std::string pngBytes = std::string("\x89PNG\r\n\x1a\n", 8) + "not really a png body";
        const std::string jpegBytes = std::string("\xFF\xD8\xFF", 3) + "not really a jpeg body";
        const auto write = [](const fs::path &at, const std::string &bytes) {
            std::ofstream out(at, std::ios::binary);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        };
        write(root / "cover.jpg", pngBytes);   // PNG bytes, .jpg name
        write(root / "cover.PNG", jpegBytes);  // JPEG bytes, .PNG name
        write(root / "cover.webp", "RIFFxxxxWEBPVP8 nonsense");  // neither

        const EngineSchemaGeneration all[] = {EngineSchemaGeneration::V1, EngineSchemaGeneration::V2,
                                              EngineSchemaGeneration::V3};
        int which = 0;
        for (EngineSchemaGeneration generation : all) {
            fs::path path = root / ("Engine Library artwork" + std::to_string(++which));
            std::vector<Track> tracks = {
                makeTrack("r1", "Song One", "Artist One", pathToUtf8(root / "song1.mp3")),
                makeTrack("r2", "Song Two", "Artist Two", pathToUtf8(root / "song2.mp3")),
                makeTrack("r3", "Song Three", "Artist Three", pathToUtf8(root / "song3.mp3")),
            };
            tracks[0].artworkPath = pathToUtf8(root / "cover.jpg");
            tracks[1].artworkPath = pathToUtf8(root / "cover.PNG");
            tracks[2].artworkPath = pathToUtf8(root / "cover.webp");

            auto result = EngineLibraryCreator::create(pathToUtf8(path), tracks, generation, {});
            assert(result.errorMessage.empty());

            // Two of the three: the third is neither JPEG nor PNG, so it
            // is skipped rather than named for a player that cannot be
            // promised it reads it.
            assert(result.artworkCopied == 2);

            // Named for what they are, not for what they were called.
            int png = 0;
            int jpg = 0;
            int other = 0;
            for (const auto &entry : fs::directory_iterator(path / "Artwork")) {
                const fs::path ext = entry.path().extension();
                if (ext == ".png") {
                    ++png;
                } else if (ext == ".jpg") {
                    ++jpg;
                } else {
                    ++other;
                }
            }
            assert(png == 1);
            assert(jpg == 1);
            assert(other == 0);

            // And the rows actually point at them -- the part that was
            // silently false on V1.
            // A 1.x library keeps m.db at the library root; 2.x and 3.x
            // put it under Database2/.
            sqlite3 *db = nullptr;
            const fs::path modern = path / "Database2" / "m.db";
            const std::string dbPath = pathToUtf8(fs::exists(modern) ? modern : path / "m.db");
            assert(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
            const std::string column = generation == EngineSchemaGeneration::V1 ? "idAlbumArt" : "albumArtId";
            const auto countOf = [db](const std::string &sql) {
                sqlite3_stmt *stmt = nullptr;
                assert(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK);
                assert(sqlite3_step(stmt) == SQLITE_ROW);
                const int value = sqlite3_column_int(stmt, 0);
                sqlite3_finalize(stmt);
                return value;
            };
            // Pointing at a row is not the test: libdjinterop gives every
            // track an empty AlbumArt row (hash '', blob NULL) to start
            // with, and the skipped webp must stay on it. What matters is
            // how many tracks reach a row carrying a real hash -- the
            // rows this function inserted and named a file after.
            const int withRealArt = countOf("SELECT count(*) FROM Track JOIN AlbumArt ON AlbumArt.id = Track."
                                            + column + " WHERE length(AlbumArt.hash) > 0;");
            const int realRows = countOf("SELECT count(*) FROM AlbumArt WHERE length(hash) > 0;");
            sqlite3_close(db);

            assert(withRealArt == 2);
            // And no row was inserted that nothing points at, which is
            // what the V1 failure left behind.
            assert(realRows == 2);
        }
        std::cout << "case (cover art is pointed at on every generation, and named from its bytes) OK\n";
    }

    // Cancel between two tracks: nothing at all lands on the target
    // (the scratch build is thrown away), and the result says so.
    {
        fs::path cancelledPath = root / "cancelled" / "Engine Library";
        fs::create_directories(cancelledPath.parent_path());
        std::vector<Track> tracks = {
            makeTrack("r1", "Song One", "Artist One", pathToUtf8(root / "song1.mp3")),
            makeTrack("r2", "Song Two", "Artist Two", pathToUtf8(root / "song2.mp3"), 140.0, "Gbm", 200.0),
        };
        seabass::application::CancellationToken cancel;
        CancelOnFirstTick reporter(cancel);
        auto result = EngineLibraryCreator::create(pathToUtf8(cancelledPath), tracks, EngineSchemaGeneration::V2, {},
                                                   reporter, cancel);
        assert(result.cancelled);
        assert(result.errorMessage.empty());
        assert(result.tracksTotal == 2);
        assert(result.tracksCreated == 1);
        assert(!fs::exists(cancelledPath));
        std::cout << "case (cancelled build: nothing created on the target) OK\n";
    }

    // Cancel during the PLAYLIST pass, one step later. createPlaylists()
    // stopped on the flag, but nothing after it looked: the scratch
    // library -- every track, however many playlists existed at that
    // moment -- was copied onto the target and reported as created.
    {
        fs::path cancelledPath = root / "cancelled-at-playlists" / "Engine Library";
        fs::create_directories(cancelledPath.parent_path());
        Track first = makeTrack("r1", "Song One", "Artist One", pathToUtf8(root / "song1.mp3"));
        Track second = makeTrack("r2", "Song Two", "Artist Two", pathToUtf8(root / "song2.mp3"), 140.0, "Gbm", 200.0);
        first.playlists = {{"Set/Opening", 0, 7}};
        second.playlists = {{"Set/Opening", 1, 7}};
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            {"Set", true, 6, 0, "Set"},
            {"Set/Opening", false, 7, 6, "Opening"},
        };
        seabass::application::CancellationToken cancel;
        CancelAtPlaylists reporter(cancel);
        auto result = EngineLibraryCreator::create(pathToUtf8(cancelledPath), {first, second},
                                                   EngineSchemaGeneration::V2, tree, reporter, cancel, std::nullopt, {}, {});
        assert(reporter.sawPlaylistPass && "the cancel really landed in the playlist pass");
        assert(result.tracksCreated == 2 && "every track was built before it");
        assert(result.cancelled && "a cancel during the playlists is still a cancel");
        assert(!fs::exists(cancelledPath) && "and nothing reaches the target");
        std::cout << "case (cancelled during the playlists: nothing created on the target) OK\n";
    }

    // A hot LOOP stays a loop.
    //
    // Engine keeps hot loops in their own 8-slot array. This built only
    // the hot-cue array, so a rekordbox hot loop came through as an
    // ordinary pad with its out point discarded -- and was counted in
    // cuesCopied, so the run reported it carried over. The cue writer in
    // the file next door has routed isLoop to set_loops() all along, so
    // the two Engine write paths disagreed and this was the one that
    // lost them.
    {
        fs::path loopRoot = root / "loops";
        fs::create_directories(loopRoot);
        fs::path loopLibrary = loopRoot / "Engine Library";

        Track track = makeTrack("r1", "Looper", "An Artist", pathToUtf8(loopRoot / "song.mp3"));
        track.cues = {
            {CuePoint::Kind::Hot, 1, 4000.0, "#00FF00", "the loop"},
            {CuePoint::Kind::Hot, 2, 9000.0, "#0000FF", "a plain pad"},
        };
        track.cues[0].isLoop = true;
        track.cues[0].loopEndMs = 12000.0;

        auto created = EngineLibraryCreator::create(pathToUtf8(loopLibrary), {track}, EngineSchemaGeneration::V2, {});
        assert(created.errorMessage.empty());
        assert(created.tracksCreated == 1);

        // Read back through the app's own reader, so this asserts what
        // Seabass will see rather than what libdjinterop stored.
        LibdjinteropEngineReader reader(pathToUtf8(loopLibrary));
        const auto readBack = reader.readAll();
        assert(readBack.size() == 1);

        const CuePoint *loop = nullptr;
        const CuePoint *plain = nullptr;
        for (const auto &cue : readBack[0].cues) {
            if (cue.hotCueNumber == 1) {
                loop = &cue;
            } else if (cue.hotCueNumber == 2) {
                plain = &cue;
            }
        }
        assert(loop != nullptr && plain != nullptr && "both pads came back");
        assert(loop->isLoop && "the loop is still a loop");
        assert(!plain->isLoop && "and the pad beside it did not become one");

        // The out point survived, which is the whole difference between
        // a loop and a cue.
        assert(std::abs(loop->positionMs - 4000.0) < 2.0);
        assert(std::abs(loop->loopEndMs - 12000.0) < 2.0);
        std::cout << "case (a hot loop is written as a loop, with its out point) OK\n";
    }

    // The library is built in a folder named for this process
    // (makeOwnFolder()), not for the time alone (#244).
    {
        namespace system = seabass::infrastructure::system;
        const std::string own = "seabass-engine-build-" + std::to_string(system::currentPid()) + "-"
            + std::to_string(system::currentProcessStartId()) + "-";
        std::string builtIn;
        const std::vector<Track> tracks = {makeTrack("o1", "Own", "Artist", pathToUtf8(root / "song1.mp3"))};
        const auto result = EngineLibraryCreator::create(
            pathToUtf8(root / "own folder" / "Engine Library"), tracks, EngineSchemaGeneration::V2, {},
            seabass::application::NullProgressReporter::instance(), seabass::application::CancellationToken::none(),
            std::nullopt, {}, [&](const std::string &scratch, const auto &) { builtIn = scratch; });
        assert(result.errorMessage.empty());
        assert(builtIn.find(own) != std::string::npos);
        std::cout << "case (the library is built in a folder of its own) OK\n";
    }

    fs::remove_all(root);
    std::cout << "All libdjinterop_engine_library_creator tests passed.\n";

    return 0;
}
