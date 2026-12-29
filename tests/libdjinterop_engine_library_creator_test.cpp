// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include <sqlite3.h>
#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

#include "application/use_cases/scan_library.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"
#include "read_stops.hpp"
#include "folder_link.hpp"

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

// Presses Cancel at the first tick of the copy onto the target: files
// of the new library are on the target by then.
class CancelInTheCopy : public seabass::application::ProgressReporter
{
public:
    explicit CancelInTheCopy(seabass::application::CancellationToken token) : m_token(std::move(token)) {}
    void start(const std::string &label, size_t) override { m_inCopy = label == "Copying to stick"; }
    void tick(size_t) override
    {
        if (m_inCopy) {
            m_token.cancel();
            pressed = true;
        }
    }
    void finish() override { m_inCopy = false; }
    void warn(const std::string &) override {}
    bool pressed = false;

private:
    seabass::application::CancellationToken m_token;
    bool m_inCopy = false;
};

// What the copy onto the target reports: its count, its ticks and the
// speeds sent while it runs.
class RecordsTheCopy : public seabass::application::ProgressReporter
{
public:
    void start(const std::string &label, size_t total) override
    {
        inCopy = label == "Copying to stick";
        if (inCopy) {
            ++copyStarts;
            copyTotal = total;
        }
    }
    void tick(size_t current) override
    {
        if (inCopy) {
            ticks.push_back(current);
        }
    }
    void finish() override { inCopy = false; }
    void warn(const std::string &) override {}
    void throughput(double bytesPerSecond) override
    {
        if (inCopy) {
            speeds.push_back(bytesPerSecond);
        }
    }
    bool inCopy = false;
    int copyStarts = 0;
    size_t copyTotal = 0;
    std::vector<size_t> ticks;
    std::vector<double> speeds;
};

}  // namespace
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/process_liveness.hpp"

#include "engine_rates_fixture.hpp"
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
    if (!t.filePath.empty()) {
        seabass::testing::writeFileAtRate(seabass::pathFromUtf8(t.filePath), 44100);  // no cues without a rate (#433)
    }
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

using seabass::testing::ReadStops;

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
        assert(result.copyBegan && "the library went onto the target");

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
        assert(!result.copyBegan && "refused before anything went onto the target (#232)");
        std::cout << "case 2 (refuses to overwrite an existing library) OK\n";
    }

    // Case 2b: a library folder whose m.db is not a database (a stick the
    // library cannot read) ends as an error message, not as an exception.
    {
        fs::path brokenPath = root / "Engine Library Broken";
        fs::create_directories(brokenPath / "Database2");
        {
            std::ofstream out(brokenPath / "Database2" / "m.db", std::ios::binary);
            out << "this is not a sqlite database, only text in its place, long enough to be read as a header";
        }
        std::vector<Track> tracks = {makeTrack("r3b", "Song 3b", "Artist", pathToUtf8(root / "song3.mp3"))};
        auto result = EngineLibraryCreator::create(pathToUtf8(brokenPath), tracks, EngineSchemaGeneration::V2, {});
        assert(result.errorMessage.find("that Seabass could not read") != std::string::npos);
        assert(result.errorMessage.find("Nothing was changed there") != std::string::npos);
        assert(result.errorMessage.find("move that Engine Library folder away") != std::string::npos);
        assert(result.errorMessage.find("try again") != std::string::npos);
        assert(result.tracksCreated == 0);
        std::cout << "case 2b (an unreadable library folder is an error message) OK\n";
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

    // Case 3b (#506): a track whose artist, album or key export.pdb could
    // not read goes in with what could be read, and is counted, so the
    // page can say so and what to do.
    {
        fs::path unreadPath = root / "Engine Library Unread Names";
        Track unread = makeTrack("r4b", "Unread Names", "", pathToUtf8(root / "song1.mp3"));
        unread.namesUnread = true;
        std::vector<Track> tracks = {unread, makeTrack("r4c", "Whole", "Artist", pathToUtf8(root / "song2.mp3"))};
        auto result = EngineLibraryCreator::create(pathToUtf8(unreadPath), tracks, EngineSchemaGeneration::V2, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 2);
        assert(result.tracksWithNamesUnread == 1);
        std::cout << "case 3b (a track with unread names is counted) OK\n";
    }

    // Case 3c (#508): a track whose cover export.pdb could not read goes
    // in without one, and is counted, as the names are.
    {
        fs::path unreadPath = root / "Engine Library Unread Cover";
        Track unread = makeTrack("r4d", "Unread Cover", "Artist", pathToUtf8(root / "song1.mp3"));
        unread.artworkUnread = true;
        std::vector<Track> tracks = {unread, makeTrack("r4e", "Whole", "Artist", pathToUtf8(root / "song2.mp3"))};
        auto result = EngineLibraryCreator::create(pathToUtf8(unreadPath), tracks, EngineSchemaGeneration::V2, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 2);
        assert(result.tracksWithArtworkUnread == 1);
        assert(result.tracksWithNamesUnread == 0);
        std::cout << "case 3c (a track with an unread cover is counted) OK\n";
    }

    // Case 3d (#508): so are tracks whose cues or comment did not read.
    {
        fs::path unreadPath = root / "Engine Library Unread Cues";
        Track cues = makeTrack("r4f", "Unread Cues", "Artist", pathToUtf8(root / "song1.mp3"));
        cues.cuesDamaged = true;
        Track comment = makeTrack("r4g", "Unread Comment", "Artist", pathToUtf8(root / "song2.mp3"));
        comment.commentUnread = true;
        std::vector<Track> tracks = {cues, comment};
        auto result = EngineLibraryCreator::create(pathToUtf8(unreadPath), tracks, EngineSchemaGeneration::V2, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 2);
        assert(result.tracksWithCuesUnread == 1 && "unread cues counted");
        assert(result.tracksWithCommentUnread == 1 && "an unread comment counted");
        assert(result.tracksWithArtworkUnread == 0 && result.tracksWithNamesUnread == 0);
        std::cout << "case 3d (tracks with unread cues or comment are counted) OK\n";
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
    // tree's nodes (ids and parents), never from joined path strings, and a
    // name Engine cannot hold as it is gets a changed name, said in the
    // result: nothing is left out.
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
        child.playlists = {{"No;Folder/Child", 0, 41}};  // under a folder whose name has a ";"
        Track deep = makeTrack("s6", "Deep", "Artist", pathToUtf8(root / "song6.mp3"));
        deep.playlists = {{"Deep/Deeper/Deepest", 0, 72}};  // three levels down
        Track unnamed = makeTrack("s7", "Unnamed", "Artist", pathToUtf8(root / "song7.mp3"));
        unnamed.playlists = {{"", 0, 91}};
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            {"Twin", false, 10, 0, "Twin"},
            {"Twin", false, 11, 0, "Twin"},
            // A sibling really called "Twin (2)" keeps its own name, so the
            // second "Twin" takes the next free one, "Twin (3)".
            {"Twin (2)", false, 12, 0, "Twin (2)"},
            {"A/B", false, 20, 0, "A/B"},
            {"Bad;Name", false, 30, 0, "Bad;Name"},
            {"No;Folder", true, 40, 0, "No;Folder"},
            {"No;Folder/Child", false, 41, 40, "Child"},
            {"Empty", false, 50, 0, "Empty"},  // a playlist with no tracks at all
            // A folder and a playlist with one name in one parent: Engine
            // keeps one sibling of a name whatever it is, so the first in
            // the source's order (here the folder, by id) keeps the name.
            {"Mix", true, 60, 0, "Mix"},
            {"Mix", false, 61, 0, "Mix"},
            {"Deep", true, 70, 0, "Deep"},
            {"Deep/Deeper", true, 71, 70, "Deeper"},
            {"Deep/Deeper/Deepest", false, 72, 71, "Deepest"},
            {"Deep/", false, 73, 70, ""},  // no name, inside a folder
            {"", false, 90, 0, ""},        // no name, twice at the top
            {"", false, 91, 0, ""},
        };
        std::vector<Track> tracks = {twin1, twin2, slash, semi, child, deep, unnamed};

        auto result = EngineLibraryCreator::create(pathToUtf8(path), tracks, EngineSchemaGeneration::V2, tree,
                                                   seabass::application::NullProgressReporter::instance(),
                                                   seabass::application::CancellationToken::none(), std::nullopt, {}, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 7);
        // Every node of the source is created, under a changed name where
        // Engine cannot hold its own.
        assert(result.playlistsCreated == static_cast<int>(tree.size()));
        assert(result.playlistsNotCreated.empty() && "nothing is left out");
        using seabass::infrastructure::engine::describePlaylistRenamed;
        std::vector<std::string> said;
        for (const auto &entry : result.playlistsRenamed) {
            said.push_back(describePlaylistRenamed(entry));
        }
        const std::vector<std::string> expected = {
            "Twin was renamed to Twin (3), because another playlist at the top level has the same name",
            "Bad;Name was renamed to Bad,Name, because Engine does not take a \";\" in a name",
            "No;Folder was renamed to No,Folder, because Engine does not take a \";\" in a name",
            "Mix was renamed to Mix (2), because another playlist at the top level has the same name",
            "A playlist without a name in Deep is now called Untitled playlist, because Engine needs a name",
            "A playlist without a name is now called Untitled playlist, because Engine needs a name",
            "A playlist without a name is now called Untitled playlist (2), because Engine needs a name",
        };
        for (const auto &line : said) {
            std::cout << "  renamed: " << line << "\n";
        }
        assert(said == expected);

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
        const auto entriesOf = [&countOf](const std::string &title, const std::string &parentTitle) {
            return countOf("SELECT count(*) FROM PlaylistEntity WHERE listId = (SELECT p.id FROM Playlist p WHERE "
                           "p.title = '" + title + "' AND " +
                           (parentTitle.empty() ? std::string("p.parentListId = 0")
                                                : "p.parentListId = (SELECT id FROM Playlist WHERE title = '" +
                                                      parentTitle + "')") +
                           ");");
        };
        // A "/" in a name is part of the name: one root playlist titled
        // "A/B", not a folder "A" with a child "B".
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'A/B' AND parentListId = 0;") == 1);
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'A';") == 0);
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'B';") == 0);
        assert(entriesOf("A/B", "") == 1 && "its track landed in it");
        // Twin paths: two Engine playlists, each holding its own twin's
        // track, nothing merged; the real "Twin (2)" is there, empty.
        assert(entriesOf("Twin", "") == 1);
        assert(entriesOf("Twin (3)", "") == 1);
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Twin (2)' AND parentListId = 0;") == 1);
        assert(entriesOf("Twin (2)", "") == 0);
        // A ";" in a name: there as ",", with its track.
        assert(countOf("SELECT count(*) FROM Playlist WHERE title LIKE '%;%';") == 0);
        assert(entriesOf("Bad,Name", "") == 1);
        // The folder with a ";" is there as ",", its child in it, not at
        // the top level.
        assert(entriesOf("Child", "No,Folder") == 1);
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Child' AND parentListId = 0;") == 0);
        // The unnamed playlists: two at the top, one in "Deep", the
        // track in the one the membership means (id 91, the second).
        assert(entriesOf("Untitled playlist (2)", "") == 1);
        assert(entriesOf("Untitled playlist", "") == 0);
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Untitled playlist' AND parentListId = "
                       "(SELECT id FROM Playlist WHERE title = 'Deep');") == 1);
        // An empty playlist is created, with no entries.
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Empty' AND parentListId = 0;") == 1);
        assert(countOf("SELECT count(*) FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title = "
                       "'Empty');")
               == 0);
        // Folder "Mix" and playlist "Mix" in one parent: the folder keeps
        // the name (first in the source's order), the playlist is "Mix (2)".
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Mix';") == 1);
        assert(countOf("SELECT count(*) FROM Playlist WHERE title = 'Mix (2)';") == 1);
        // Three levels deep: each under the one above, the track in the last.
        assert(countOf("SELECT count(*) FROM Playlist c JOIN Playlist b ON c.parentListId = b.id JOIN Playlist a ON "
                       "b.parentListId = a.id WHERE a.title = 'Deep' AND a.parentListId = 0 AND b.title = 'Deeper' "
                       "AND c.title = 'Deepest';")
               == 1);
        assert(countOf("SELECT count(*) FROM PlaylistEntity WHERE listId = (SELECT id FROM Playlist WHERE title = "
                       "'Deepest');")
               == 1);
        sqlite3_close(db);
        std::cout << "case 6 (the tree is built from ids and parents; names Engine cannot hold are changed and said) OK\n";
    }

    // Case 7 (issue #326 follow-up): nothing is dropped silently when the
    // tree and the memberships disagree, a node whose parent the tree lacks
    // or that sits inside itself is named by its own path and created
    // nowhere, and siblings are created in the source's sort order, which
    // Engine's own sibling list then reads back in.
    {
        using Why = seabass::infrastructure::engine::PlaylistNotCreatedWhy;
        fs::path path = root / "Engine Library disagreeing";
        Track one = makeTrack("t1", "One", "Artist", pathToUtf8(root / "song1.mp3"));
        Track two = makeTrack("t2", "Two", "Artist", pathToUtf8(root / "song2.mp3"));
        one.playlists = {{"Ghost", 0, 999}, {"No id", 0, 0}, {"Zed", 0, 2}};  // 999 is no node, 0 is no id
        two.playlists = {{"Ghost", 0, 999}, {"Loop A/Under", 0, 103}};        // 103 sits under a cycle
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            // id order is Mid, Zed, Alpha; alphabetical is Alpha, Mid, Zed;
            // the source's own order (sortOrder) is Zed, Alpha, Mid.
            {"Mid", false, 1, 0, "Mid", 2},
            {"Zed", false, 2, 0, "Zed", 0},
            {"Alpha", false, 3, 0, "Alpha", 1},
            // The parent id 500 is not in the tree: named by its own path.
            {"Gone/Orphan", false, 81, 500, "Orphan", 0},
            // A parent cycle of two folders, a folder that is its own
            // parent, and a playlist under the cycle: none has a place.
            {"Loop A", true, 100, 101, "Loop A", 0},
            {"Loop B", true, 101, 100, "Loop B", 0},
            {"Self", true, 102, 102, "Self", 0},
            {"Loop A/Under", false, 103, 100, "Under", 0},
        };
        auto result = EngineLibraryCreator::create(pathToUtf8(path), {one, two}, EngineSchemaGeneration::V2, tree);
        assert(result.errorMessage.empty());
        assert(result.playlistsCreated == 3);
        assert(result.playlistsRenamed.empty());
        std::map<std::string, Why> named;
        for (const auto &entry : result.playlistsNotCreated) {
            named[entry.path] = entry.why;
        }
        assert((named == std::map<std::string, Why>{
                             {"Ghost", Why::NotInSourceTree},
                             {"No id", Why::NotInSourceTree},
                             {"Gone/Orphan", Why::ParentNotInSource},
                             {"Loop A", Why::InParentCycle},
                             {"Loop B", Why::InParentCycle},
                             {"Self", Why::InParentCycle},
                             {"Loop A/Under", Why::FolderNotCreated},
                         }));
        assert(result.playlistsNotCreated.size() == 7 && "one entry per playlist, not per membership");
        assert(seabass::infrastructure::engine::describePlaylistNotCreated({"Gone/Orphan", Why::ParentNotInSource})
               == "Gone/Orphan (its folder is not in the source)");
        assert(seabass::infrastructure::engine::describePlaylistNotCreated({"Self", Why::InParentCycle})
               == "Self (the source lists it inside itself)");

        // A caller that has no tree is told about every playlist, not silently
        // given none.
        fs::path bare = root / "Engine Library no tree";
        auto noTree = EngineLibraryCreator::create(pathToUtf8(bare), {one}, EngineSchemaGeneration::V2, {});
        assert(noTree.playlistsCreated == 0);
        assert(noTree.playlistsNotCreated.size() == 3);

        {
            // Nothing of the cycle or the orphan is anywhere in the library.
            sqlite3 *db = nullptr;
            const std::string dbPath = pathToUtf8(path / "Database2" / "m.db");
            assert(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(db,
                                      "SELECT count(*) FROM Playlist WHERE title IN ('Loop A', 'Loop B', 'Self', "
                                      "'Under', 'Orphan', 'Gone');",
                                      -1, &stmt, nullptr) == SQLITE_OK);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            assert(sqlite3_column_int(stmt, 0) == 0);
            sqlite3_finalize(stmt);
            sqlite3_close(db);
        }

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
        std::cout << "case 7 (disagreements, orphans and parent cycles are named; siblings follow the source's order) OK\n";
    }

    // Case 8 (issue #326 follow-up): the reasons a playlist is not created
    // are said plainly. Engine 1.x has no folders: the folder is created, a
    // playlist inside it is listed with that reason (not flattened). An
    // unnamed folder becomes "Untitled folder", and a membership that has
    // no id and no name is listed as a playlist without a name.
    {
        using Why = seabass::infrastructure::engine::PlaylistNotCreatedWhy;
        using seabass::infrastructure::engine::describePlaylistNotCreated;
        using seabass::infrastructure::engine::describePlaylistRenamed;
        Track one = makeTrack("t1", "One", "Artist", pathToUtf8(root / "song1.mp3"));
        one.playlists = {{"", 0, 0}};
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            {"Folder", true, 1, 0, "Folder", 0},
            {"Folder/Child", false, 2, 1, "Child", 0},
        };
        fs::path v1 = root / "Engine Library no folders";
        auto result = EngineLibraryCreator::create(pathToUtf8(v1), {one}, EngineSchemaGeneration::V1, tree);
        assert(result.errorMessage.empty());
        assert(result.playlistsCreated == 1);
        std::map<std::string, Why> named;
        for (const auto &entry : result.playlistsNotCreated) {
            named[entry.path] = entry.why;
        }
        assert((named == std::map<std::string, Why>{{"Folder/Child", Why::NoFoldersInThisEngine},
                                                    {"a playlist without a name", Why::NotInSourceTree}}));
        assert(describePlaylistNotCreated({"Folder/Child", Why::NoFoldersInThisEngine})
               == "Folder/Child (this Engine library version has no folders)");
        assert(describePlaylistNotCreated({"a playlist without a name", Why::NotInSourceTree})
               == "a playlist without a name (it is not in the source's playlist list)");

        const std::vector<seabass::domain::PlaylistInfo> unnamedTree = {
            {"", true, 1, 0, "", 0},
            {"/Child", false, 2, 1, "Child", 0},
        };
        fs::path v2 = root / "Engine Library unnamed folder";
        auto second = EngineLibraryCreator::create(pathToUtf8(v2), {one}, EngineSchemaGeneration::V2, unnamedTree);
        assert(second.errorMessage.empty());
        assert(second.playlistsCreated == 2);
        assert(second.playlistsRenamed.size() == 1);
        assert(second.playlistsRenamed[0].newName == "Untitled folder");
        assert(describePlaylistRenamed(second.playlistsRenamed[0])
               == "A folder without a name is now called Untitled folder, because Engine needs a name");
        // A twin at the top level is not "in that folder".
        assert(describePlaylistRenamed({"Twin", "", "Twin (2)", false, true, false, false})
               == "Twin was renamed to Twin (2), because another playlist at the top level has the same name");
        // A twin inside a folder is "in that folder".
        assert(describePlaylistRenamed({"F/Twin", "F", "Twin (2)", false, true, false, false})
               == "F/Twin was renamed to Twin (2), because another playlist in that folder has the same name");
        std::cout << "case 8 (reasons for playlists not created are plain) OK\n";
    }

    // Case 9 (issue #326): memberships naming a playlist the tree does not
    // have are keyed by their own id, so two unknown ids with no name count
    // as two playlists, not one "a playlist without a name".
    {
        fs::path path = root / "Engine Library unplaced playlists";
        Track unknown = makeTrack("u1", "Unplaced", "Artist", pathToUtf8(root / "song1.mp3"));
        unknown.playlists = {{"", 0, 991},  // two unknown ids, no name
                             {"", 0, 992}};
        auto result = EngineLibraryCreator::create(pathToUtf8(path), {unknown}, EngineSchemaGeneration::V2, {});
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 1);
        int namelessCount = 0;
        for (const auto &entry : result.playlistsNotCreated) {
            if (entry.path == "a playlist without a name") {
                ++namelessCount;
            }
        }
        assert(namelessCount == 2);
        std::cout << "case 9 (nameless unknown playlist ids count each) OK\n";
    }

    // Case 10 (issue #339): a track that is in one source playlist more than
    // once keeps one entry (Engine holds one entry per track in a playlist),
    // and the extra ones are counted and named, one sentence per track, not
    // one per drop.
    {
        using seabass::infrastructure::engine::describePlaylistEntryNotAdded;
        fs::path path = root / "Engine Library duplicate entries";
        Track twice = makeTrack("d1", "On Twice", "Artist", pathToUtf8(root / "song1.mp3"));
        twice.playlists = {{"Techno/Peak Time", 0, 2}, {"Techno/Peak Time", 1, 2}};
        Track untitled = makeTrack("d2", "", "", pathToUtf8(root / "song2.mp3"));
        untitled.playlists = {{"Techno/Peak Time", 2, 2},
                              {"Techno/Peak Time", 3, 2},
                              {"Techno/Peak Time", 4, 2}};
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            {"Techno", true, 1, 0, "Techno"},
            {"Techno/Peak Time", false, 2, 1, "Peak Time"},
        };
        auto result = EngineLibraryCreator::create(pathToUtf8(path), {twice, untitled}, EngineSchemaGeneration::V2, tree);
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 2);
        assert(result.playlistsCreated == 2);
        // One entry per track: twice, and three times (two drops) with no
        // artist and no title, so the file name.
        assert(result.playlistEntriesNotAdded.size() == 2);
        std::set<std::string> said;
        for (const auto &entry : result.playlistEntriesNotAdded) {
            said.insert(describePlaylistEntryNotAdded(entry));
        }
        assert((said
                == std::set<std::string>{
                    "On Twice by Artist is in Techno/Peak Time twice. Engine keeps one entry, so you can remove the extra ones in "
                    "rekordbox if you like",
                    "song2.mp3 is in Techno/Peak Time 3 times. Engine keeps one entry, so you can remove the extra ones in "
                    "rekordbox if you like"}));
        // Another refusal is said per playlist, in our words. No cheap way
        // exists to make libdjinterop's add_track_back() fail other than
        // with a duplicate (the tracks are created by the same call), so only
        // the sentence is checked here, not the catch that records it.
        {
            seabass::infrastructure::engine::PlaylistEntryNotAdded many;
            many.playlistPath = "Techno/Peak Time";
            many.failedTracks = 5;
            many.failedExamples = {"A", "B", "C"};
            many.failedReason = "disk full";
            assert(describePlaylistEntryNotAdded(many)
                   == "5 tracks (A, B, C and 2 more) could not be added to Techno/Peak Time, the first because the library said: "
                      "disk full. They are in the library, so you can add them to the playlist by hand");
            seabass::infrastructure::engine::PlaylistEntryNotAdded one;
            one.playlistPath = "Techno/Peak Time";
            one.failedTracks = 1;
            one.failedExamples = {"A"};
            one.failedReason = "disk full";
            assert(describePlaylistEntryNotAdded(one)
                   == "One track (A) could not be added to Techno/Peak Time, because the library said: disk full. It is in the library, so you can add it "
                      "to the playlist by hand");
        }
        // And Engine really kept only one entry per track in the playlist.
        {
            sqlite3 *db = nullptr;
            const std::string dbPath = pathToUtf8(path / "Database2" / "m.db");
            assert(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(db,
                                      "SELECT count(*) FROM PlaylistEntity pe JOIN Playlist p ON p.id = pe.listId "
                                      "WHERE p.title = 'Peak Time';",
                                      -1, &stmt, nullptr) == SQLITE_OK);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            assert(sqlite3_column_int(stmt, 0) == 2);
            sqlite3_finalize(stmt);
            sqlite3_close(db);
        }
        std::cout << "case 10 (a track listed twice or three times in one playlist is named once) OK\n";
    }

    // Case 11 (issue #336): a track whose playlist could not be created is
    // named in the summary with its playlist and the reason, the same way
    // #326 names the playlist itself, not dropped without a word. Here
    // the source playlist's folder is not in the source tree, so the
    // playlist is refused (ParentNotInSource); the two tracks listed in it
    // are named in one sentence, and both stay in the library. One of them
    // is listed twice and still counts once. The track sentence already
    // names the playlist and its reason, so the summary leaves out the
    // playlist's own line for it; an empty refused playlist keeps its own.
    {
        using seabass::infrastructure::engine::PlaylistNotCreatedWhy;
        using seabass::infrastructure::engine::describePlaylistEntryNotAdded;
        fs::path path = root / "Engine Library not-created playlist";
        Track one = makeTrack("n1", "One", "Artist", pathToUtf8(root / "song1.mp3"));
        one.playlists = {{"Orphan", 0, 2}, {"Orphan", 2, 2}};  // listed twice
        Track two = makeTrack("n2", "Two", "Artist", pathToUtf8(root / "song2.mp3"));
        two.playlists = {{"Orphan", 1, 2}};
        const std::vector<seabass::domain::PlaylistInfo> tree = {
            {"Orphan", false, 2, 99, "Orphan", 0},  // its folder (99) is not in the tree
            {"Lonely", false, 3, 98, "Lonely", 1},  // nor is this one's (98); no tracks
        };
        auto result = EngineLibraryCreator::create(pathToUtf8(path), {one, two}, EngineSchemaGeneration::V2, tree);
        assert(result.errorMessage.empty());
        assert(result.tracksCreated == 2);
        assert(result.playlistsCreated == 0);
        assert(result.playlistsNotCreated.size() == 2);
        const auto refused = [&](const std::string &name) {
            const auto it = std::find_if(result.playlistsNotCreated.begin(), result.playlistsNotCreated.end(),
                                         [&](const auto &p) { return p.path == name; });
            assert(it != result.playlistsNotCreated.end());
            return *it;
        };
        assert(refused("Orphan").why == PlaylistNotCreatedWhy::ParentNotInSource);
        assert(refused("Orphan").tracksNamed && "its tracks' sentence names it; no second line");
        assert(refused("Lonely").why == PlaylistNotCreatedWhy::ParentNotInSource);
        assert(!refused("Lonely").tracksNamed && "an empty refused playlist keeps its own line");
        // Both tracks named with their playlist, in one entry for it.
        assert(result.playlistEntriesNotAdded.size() == 1);
        const auto &entry = result.playlistEntriesNotAdded[0];
        assert(entry.playlistNotCreated);
        assert(entry.notCreatedWhy == PlaylistNotCreatedWhy::ParentNotInSource);
        assert(entry.playlistPath == "Orphan");
        assert(entry.failedTracks == 2);
        assert((entry.failedExamples == std::vector<std::string>{"One", "Two"}));
        assert(describePlaylistEntryNotAdded(entry)
               == "2 tracks (One, Two) could not be added to Orphan, because that playlist could not be created "
                  "(its folder is not in the source). They are in the library itself");
        // The one-track wording, and another reason.
        seabass::infrastructure::engine::PlaylistEntryNotAdded single;
        single.playlistNotCreated = true;
        single.notCreatedWhy = PlaylistNotCreatedWhy::FolderNotCreated;
        single.playlistPath = "Folder/Child";
        single.failedTracks = 1;
        single.failedExamples = {"One"};
        assert(describePlaylistEntryNotAdded(single)
               == "One track (One) could not be added to Folder/Child, because that playlist could not be created "
                  "(its folder could not be created). It is in the library itself");
        // Both tracks are in the library; no playlist entry was made anywhere.
        {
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
            assert(count("SELECT count(*) FROM Track;") == 2);
            assert(count("SELECT count(*) FROM PlaylistEntity;") == 0);
            sqlite3_close(db);
        }
        std::cout << "case 11 (a track whose playlist was not created is named with it, #336) OK\n";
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

    // The copy onto the target counts bytes and ticks as they land: the
    // bar sat full for the whole copy, one unit for the lot (a library of
    // 841 tracks showed 841 / 841 for two minutes). A file of a few MiB
    // put into the scratch library makes a copy long enough to tick more
    // than once. Where the device can be flushed it is, and the speed
    // sent is of what it took.
    {
        const fs::path target = root / "copy progress" / "Engine Library";
        const std::vector<Track> tracks = {makeTrack("c1", "Copied", "Artist", pathToUtf8(root / "song1.mp3"))};
        RecordsTheCopy reporter;
        const auto result = EngineLibraryCreator::create(
            pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {}, reporter,
            seabass::application::CancellationToken::none(), std::nullopt, {},
            [](const std::string &scratch, const auto &) {
                std::ofstream filler(seabass::pathFromUtf8(scratch) / "filler.bin", std::ios::binary);
                const std::string mebibyte(1 << 20, 'x');
                for (int i = 0; i < 5; ++i) {
                    filler << mebibyte;
                }
            });
        assert(result.errorMessage.empty());
        std::uintmax_t landed = 0;
        for (const auto &entry : fs::recursive_directory_iterator(target)) {
            if (entry.is_regular_file()) {
                landed += entry.file_size();
            }
        }
        assert(reporter.copyStarts == 1 && "the copy keeps its one label");
        assert(reporter.copyTotal == landed && "the copy counts the bytes that land");
        assert(reporter.ticks.size() > 1 && "and ticks while it runs");
        for (size_t i = 1; i < reporter.ticks.size(); ++i) {
            assert(reporter.ticks[i] > reporter.ticks[i - 1] && "forward only");
        }
        assert(reporter.ticks.back() == landed && "ending on its count");
#ifndef _WIN32
        assert(!reporter.speeds.empty() && "a flushed copy says how fast it went");
#endif
        for (double speed : reporter.speeds) {
            assert(speed > 0.0);
        }
        std::cout << "case (the copy to the target ticks by bytes, with the speed the device took them at) OK\n";
    }

    // A file already where the copy must write one is refused before
    // anything is written over it, and the refusal says why and what to
    // do. The thing in the way stays as it was.
    {
        const fs::path target = root / "copy refused" / "Engine Library";
        fs::create_directories(target / "filler.bin");
        const std::vector<Track> tracks = {makeTrack("r1", "Refused", "Artist", pathToUtf8(root / "song1.mp3"))};
        const auto result = EngineLibraryCreator::create(
            pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {}, seabass::application::NullProgressReporter::instance(),
            seabass::application::CancellationToken::none(), std::nullopt, {},
            [](const std::string &scratch, const auto &) {
                std::ofstream(seabass::pathFromUtf8(scratch) / "filler.bin", std::ios::binary) << "filler";
            });
        const std::string &said = result.errorMessage;
        assert(said.find("filler.bin is already there") != std::string::npos && said.c_str());
        assert(said.find("remove it") != std::string::npos && said.find("try again") != std::string::npos
               && "the refusal says what to do next");
        assert(fs::is_directory(target / "filler.bin") && "what was in the way is left alone");
        std::cout << "case (a file in the way of the copy is refused, with why and what next) OK\n";
    }

#ifndef _WIN32
    // A write onto the stick that fails part way says what the system
    // said and what to do next, and the file it was writing goes: a cut
    // off file is not left for the player, nor in the way of a retry. The
    // failure is the system's own, a file size limit of 1 MiB set once the
    // scratch library is built, against a file of 5 MiB.
    {
        const fs::path target = root / "copy fails" / "Engine Library";
        const std::vector<Track> tracks = {makeTrack("f1", "Failed", "Artist", pathToUtf8(root / "song1.mp3"))};
        rlimit before{};
        assert(::getrlimit(RLIMIT_FSIZE, &before) == 0);
        const auto previousSignal = std::signal(SIGXFSZ, SIG_IGN);
        const auto result = EngineLibraryCreator::create(
            pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {}, seabass::application::NullProgressReporter::instance(),
            seabass::application::CancellationToken::none(), std::nullopt, {},
            [&](const std::string &scratch, const auto &) {
                {
                    // Copied whole before filler.bin is begun.
                    std::ofstream earlier(seabass::pathFromUtf8(scratch) / "earlier.bin", std::ios::binary);
                    earlier << "copied before the write that fails";
                }
                {
                    std::ofstream filler(seabass::pathFromUtf8(scratch) / "filler.bin", std::ios::binary);
                    const std::string mebibyte(1 << 20, 'x');
                    for (int i = 0; i < 5; ++i) {
                        filler << mebibyte;
                    }
                }
                rlimit capped = before;
                capped.rlim_cur = rlim_t{1} << 20;
                assert(::setrlimit(RLIMIT_FSIZE, &capped) == 0);
            });
        assert(::setrlimit(RLIMIT_FSIZE, &before) == 0);
        std::signal(SIGXFSZ, previousSignal);
        const std::string &said = result.errorMessage;
        assert(said.find("filler.bin") != std::string::npos && said.c_str());
        assert(said.find(std::generic_category().message(EFBIG)) != std::string::npos && "the reason is kept");
        assert(said.find("plug it in again") != std::string::npos && said.find("try again") != std::string::npos
               && "and what to do next");
        assert(!fs::exists(fs::symlink_status(target / "filler.bin")) && "the partial file is removed");
        assert(!fs::exists(fs::symlink_status(target / "earlier.bin"))
               && "and so is the file copied whole before it: nothing is in the way of a retry");
        assert(said.find("earlier.bin") == std::string::npos && said.c_str());
        assert(!fs::exists(target / "Database2" / "m.db") && "no database names a file that is not there");
        assert(!fs::exists(fs::symlink_status(target.parent_path())) && "and the folders the run made are gone");
        std::cout << "case (a failed write onto the stick keeps its reason and leaves no partial file) OK\n";
    }
#endif

    // Nothing of a copy that did not finish stays: not a file, not the
    // target folder, not the folder above it, which the run made as well
    // (each case's target is root / "<case>" / "Engine Library").
    const auto nothingLeft = [](const fs::path &target) {
        return !fs::exists(fs::symlink_status(target.parent_path()));
    };
    using seabass::infrastructure::FilesystemFlush;
    using seabass::infrastructure::setFilesystemFlushForTests;

    // The flush after the last file fails: the files are all written,
    // and still none of them stays, so a retry finds nothing in its way
    // and the words do not send the user off to remove files by hand.
    {
        const fs::path target = root / "last flush fails" / "Engine Library";
        const std::vector<Track> tracks = {makeTrack("l1", "Last flush", "Artist", pathToUtf8(root / "song1.mp3"))};
        int flushes = 0;
        bool databaseWasThere = false;
        const auto result = EngineLibraryCreator::create(
            pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {}, seabass::application::NullProgressReporter::instance(),
            seabass::application::CancellationToken::none(), std::nullopt, {},
            [&](const std::string &, const auto &) {
                setFilesystemFlushForTests([&](const std::string &, std::error_code &error) {
                    ++flushes;
                    databaseWasThere = fs::exists(target / "Database2" / "m.db");
                    error = std::make_error_code(std::errc::io_error);
                    return FilesystemFlush::Failed;
                });
            });
        setFilesystemFlushForTests({});
        const std::string &said = result.errorMessage;
        assert(flushes == 1 && "the copy stops at the flush that failed");
        assert(databaseWasThere && "it was the flush after the last file");
        assert(said.find("making sure it had reached the stick failed") != std::string::npos && said.c_str());
        assert(said.find(std::generic_category().message(EIO)) != std::string::npos && "the reason is kept");
        assert(said.find("try again") != std::string::npos && "and what to do next");
        assert(said.find("could not be removed") == std::string::npos && said.c_str());
        assert(nothingLeft(target) && "a failed last flush leaves nothing on the target");
        std::cout << "case (a failed last flush takes back the whole copy) OK\n";
    }

    // A flush part way through fails: the copy stops there, sends
    // nothing more, and takes back what it had written.
    {
        const fs::path target = root / "flush fails part way" / "Engine Library";
        const std::vector<Track> tracks = {makeTrack("m1", "Part way", "Artist", pathToUtf8(root / "song1.mp3"))};
        int flushes = 0;
        bool databaseWasThere = false;
        const auto result = EngineLibraryCreator::create(
            pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {}, seabass::application::NullProgressReporter::instance(),
            seabass::application::CancellationToken::none(), std::nullopt, {},
            [&](const std::string &scratch, const auto &) {
                {
                    // More than one flush window, and copied before any database.
                    std::ofstream filler(seabass::pathFromUtf8(scratch) / "filler.bin", std::ios::binary);
                    const std::string mebibyte(1 << 20, 'x');
                    for (int i = 0; i < 17; ++i) {
                        filler << mebibyte;
                    }
                }
                setFilesystemFlushForTests([&](const std::string &, std::error_code &error) {
                    ++flushes;
                    databaseWasThere = fs::exists(target / "Database2" / "m.db");
                    error = std::make_error_code(std::errc::io_error);
                    return FilesystemFlush::Failed;
                });
            });
        setFilesystemFlushForTests({});
        const std::string &said = result.errorMessage;
        assert(flushes == 1 && "nothing is flushed again after a flush failed");
        assert(!databaseWasThere && "it was a flush part way, before the database went over");
        assert(said.find("making sure it had reached the stick failed") != std::string::npos && said.c_str());
        assert(nothingLeft(target) && "a failed flush part way leaves nothing on the target");
        std::cout << "case (a failed flush part way stops the copy and takes it back) OK\n";
    }

    // The target folder was there already, empty: a copy that fails takes
    // back its own files and folders and leaves that folder where it was.
    {
        const fs::path target = root / "the user's own empty folder" / "Engine Library";
        fs::create_directories(target);
        const std::vector<Track> tracks = {makeTrack("o1", "Own folder", "Artist", pathToUtf8(root / "song1.mp3"))};
        bool foldersWereMade = false;
        const auto result = EngineLibraryCreator::create(
            pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {}, seabass::application::NullProgressReporter::instance(),
            seabass::application::CancellationToken::none(), std::nullopt, {},
            [&](const std::string &, const auto &) {
                setFilesystemFlushForTests([&](const std::string &, std::error_code &error) {
                    foldersWereMade = fs::is_directory(target / "Database2");
                    error = std::make_error_code(std::errc::io_error);
                    return FilesystemFlush::Failed;
                });
            });
        setFilesystemFlushForTests({});
        assert(!result.errorMessage.empty());
        assert(foldersWereMade && "the copy had made folders in it");
        assert(fs::is_directory(target) && "the folder that was there before stays");
        assert(fs::is_empty(target) && "with nothing of the copy left in it");
        std::cout << "case (a failed copy leaves a folder that was there before, empty as it was) OK\n";
    }

    // Two files in the way, both late in the order of the copy: both are
    // named in one refusal, and nothing was written or made before it,
    // not the file that sorts first and not a folder.
    {
        const fs::path target = root / "two in the way" / "Engine Library";
        fs::create_directories(target);
        std::ofstream(target / "yy-also.bin", std::ios::binary) << "mine";
        std::ofstream(target / "zz-last.bin", std::ios::binary) << "mine too";
        const std::vector<Track> tracks = {makeTrack("t1", "Two", "Artist", pathToUtf8(root / "song1.mp3"))};
        const auto result = EngineLibraryCreator::create(
            pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {}, seabass::application::NullProgressReporter::instance(),
            seabass::application::CancellationToken::none(), std::nullopt, {},
            [](const std::string &scratch, const auto &) {
                for (const char *name : {"aa-first.bin", "yy-also.bin", "zz-last.bin"}) {
                    std::ofstream(seabass::pathFromUtf8(scratch) / name, std::ios::binary) << "new";
                }
            });
        const std::string &said = result.errorMessage;
        assert(said.find("yy-also.bin") != std::string::npos && said.find("zz-last.bin") != std::string::npos
               && said.c_str());
        assert(said.find("remove them") != std::string::npos && said.find("try again") != std::string::npos
               && "the refusal says what to do next");
        std::set<std::string> there;
        for (const auto &entry : fs::directory_iterator(target)) {
            there.insert(pathToUtf8(entry.path().filename()));
        }
        assert((there == std::set<std::string>{"yy-also.bin", "zz-last.bin"})
               && "nothing was written or made before the refusal");
        std::string kept;
        std::getline(std::ifstream(target / "yy-also.bin", std::ios::binary) >> std::ws, kept);
        assert(kept == "mine" && "and what was there is as it was");
        std::cout << "case (every file in the way is named at once, before anything is written) OK\n";
    }

    // Cancel while the copy is under way stops it, and the copy takes
    // back what it had put on the target.
    {
        const fs::path target = root / "cancelled in the copy" / "Engine Library";
        const std::vector<Track> tracks = {makeTrack("c1", "Stopped", "Artist", pathToUtf8(root / "song1.mp3"))};
        seabass::application::CancellationToken token;
        CancelInTheCopy reporter(token);
        const auto result = EngineLibraryCreator::create(pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {},
                                                         reporter, token);
        assert(reporter.pressed && "the copy was under way");
        assert(result.cancelled && result.errorMessage.c_str());
        assert(nothingLeft(target) && "a cancelled copy leaves nothing on the target");
        std::cout << "case (cancel during the copy: taken back, nothing on the target) OK\n";
    }

    // #296: the copy of the new library onto the stick counts what it
    // read against the size of its copy in scratch. A read that stopped
    // early looked like the end of the file, and part of m.db went onto
    // the stick as the whole database.
    {
        const fs::path target = root / "read stops in the copy" / "Engine Library";
        const std::vector<Track> tracks = {makeTrack("s1", "Short", "Artist", pathToUtf8(root / "song1.mp3"))};
        const ReadStops stops([&](const fs::path &read) -> std::optional<std::size_t> {
            if (read.filename() == "m.db" && pathToUtf8(read).find(pathToUtf8(target)) == std::string::npos) {
                return 4096;
            }
            return std::nullopt;
        });
        const auto result = EngineLibraryCreator::create(pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {});
        assert(!result.errorMessage.empty() && "part of the database is not copied as the whole");
        assert(result.errorMessage.find("could be read") != std::string::npos);
        assert(result.copyBegan && "a failure in the copy counts as written (#232)");
        assert(nothingLeft(target) && "a copy that stopped takes back what it had put on the target");
        std::cout << "case (#296: a read that stops in the copy fails it, nothing on the target) OK\n";

        // #232 S4b: what the copy made is recorded, taken back or not.
        using seabass::infrastructure::engine::findMadeOnTarget;
        const auto &made = result.madeOnTarget;
        const auto at = [&](const fs::path &place) {
            return std::find_if(made.begin(), made.end(),
                                [&](const auto &m) { return m.path == pathToUtf8(place); });
        };
        assert(at(target) != made.end() && at(target)->folder && "the Engine Library folder is recorded");
        assert(at(target.parent_path()) != made.end() && at(target.parent_path())->folder
               && "a missing parent the copy made is recorded");
        assert(at(target.parent_path().parent_path()) == made.end() && "a folder that was there is not");
        const auto database = at(target / "Database2" / "m.db");
        assert(database != made.end() && !database->folder && database->bytesSent == 4096
               && "the cut database is recorded with the bytes sent into it");
        assert(database->openedAt <= database->doneAt);
        for (const auto &m : made) {
            assert(pathToUtf8(fs::path(m.path)).find(pathToUtf8(target.parent_path())) == 0);
        }
        const auto found = findMadeOnTarget(made);
        assert(found.present.empty() && found.refusal.empty() && "all taken back: nothing left, nothing refused");
        std::cout << "case (#232 S4b: the copy records what it made) OK\n";
    }

    // #232 S4b: a Carry On after a pull removes only what that copy made,
    // and only while it is as the copy left it.
    {
        using seabass::infrastructure::engine::findMadeOnTarget;
        using seabass::infrastructure::engine::MadeOnTarget;
        using seabass::infrastructure::engine::removeMadeOnTarget;
        const fs::path stick = root / "left on the stick";
        const fs::path library = stick / "Engine Library";
        const fs::path database = library / "Database2" / "m.db";
        const auto leave = [&](std::size_t onStick) {
            fs::remove_all(stick);
            fs::create_directories(library / "Database2");
            fs::create_directories(stick / "PIONEER");
            std::vector<MadeOnTarget> made;
            made.push_back({pathToUtf8(library), true, 0, {}, {}});
            made.push_back({pathToUtf8(library / "Database2"), true, 0, {}, {}});
            MadeOnTarget file{pathToUtf8(database), false, 100, fs::file_time_type::clock::now(), {}};
            {
                std::ofstream out(database, std::ios::binary);
                const std::string bytes(onStick, 'd');
                out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            }
            file.doneAt = fs::file_time_type::clock::now();
            made.push_back(file);
            // Sent, but it never reached the stick.
            const auto now = fs::file_time_type::clock::now();
            made.push_back({pathToUtf8(library / "Database2" / "m.db-journal"), false, 10, now, now});
            return made;
        };
        const auto untouched = [&] { return fs::exists(database) && fs::exists(stick / "PIONEER"); };

        {
            const auto made = leave(100);
            const auto found = findMadeOnTarget(made);
            assert(found.refusal.empty());
            assert((found.present == std::vector<std::string>{pathToUtf8(database), pathToUtf8(library / "Database2"),
                                                               pathToUtf8(library)})
                   && "files first, then folders deepest first; a file that never arrived is not there");
            assert(removeMadeOnTarget(made, findMadeOnTarget(made).present).empty());
            assert(!fs::exists(library) && fs::exists(stick / "PIONEER") && "only what the copy made is gone");
        }
        {
            const auto made = leave(40);
            assert(findMadeOnTarget(made).refusal.empty() && "a file cut short by the pull is as the copy left it");
            assert(removeMadeOnTarget(made, findMadeOnTarget(made).present).empty() && !fs::exists(library));
        }
        {
            const auto made = leave(100);
            { std::ofstream(library / "notes.txt") << "mine"; }
            const auto found = findMadeOnTarget(made);
            assert(found.refusal.find("notes.txt") != std::string::npos
                   && "a file appeared in the Engine folder in between: named");
            const std::string said = removeMadeOnTarget(made, findMadeOnTarget(made).present);
            assert(said.find("notes.txt") != std::string::npos && untouched() && fs::exists(library / "notes.txt")
                   && "a file appeared in the Engine folder in between: nothing is removed");
        }
        {
            const auto made = leave(100);
            { std::ofstream(library / "Database2" / "stray.db") << "x"; }
            assert(findMadeOnTarget(made).refusal.find("stray.db") != std::string::npos);
            assert(!removeMadeOnTarget(made, findMadeOnTarget(made).present).empty() && untouched() && "a new file deeper down: nothing removed");
        }
        {
            const auto made = leave(100);
            { std::ofstream(database, std::ios::binary | std::ios::app) << "more"; }
            assert(findMadeOnTarget(made).refusal.find("m.db") != std::string::npos);
            assert(!removeMadeOnTarget(made, findMadeOnTarget(made).present).empty() && untouched() && "bigger than sent: nothing removed");
        }
        for (const auto shift : {-std::chrono::hours(1), std::chrono::hours(1)}) {
            const auto made = leave(100);
            fs::last_write_time(database, made[2].openedAt + shift);
            assert(findMadeOnTarget(made).refusal.find("m.db") != std::string::npos);
            assert(!removeMadeOnTarget(made, findMadeOnTarget(made).present).empty() && untouched() && "a time outside the copy: nothing removed");
        }
        {
            const auto made = leave(100);
            fs::remove(database);
            fs::create_directory(database);
            assert(findMadeOnTarget(made).refusal.find("m.db") != std::string::npos);
            assert(!removeMadeOnTarget(made, findMadeOnTarget(made).present).empty() && fs::is_directory(database) && "a folder for a file: refused");
        }
        // Both as a whole, so that nothing is left half done: the block
        // after them builds the stick anew, as each of these does.
        if (seabass::testing::diskHoldsNoLinks(root)) {
            std::cout << "case (#232 S4b: a Carry On): a link in place of a file and one inside a made folder "
                         "NOT CHECKED here: this disk holds no links\n";
        } else {
            {
                const auto made = leave(100);
                fs::remove(database);
                fs::create_symlink(stick / "PIONEER", database);
                assert(findMadeOnTarget(made).refusal.find("m.db") != std::string::npos);
                assert(!removeMadeOnTarget(made, findMadeOnTarget(made).present).empty() && fs::is_symlink(database) && fs::exists(stick / "PIONEER")
                       && "a link in place of a file: refused, nothing followed");
            }
            {
                const auto made = leave(100);
                fs::create_directory_symlink(stick / "PIONEER", library / "link");
                assert(findMadeOnTarget(made).refusal.find("link") != std::string::npos);
                assert(!removeMadeOnTarget(made, findMadeOnTarget(made).present).empty() && untouched() && "a link inside a made folder: refused");
            }
        }
        {
            // Only what the user was shown may go: a folder of the copy's
            // that is there again, but was not in the list, refuses it all.
            auto made = leave(100);
            const fs::path extra = library / "Extra";
            made.push_back({pathToUtf8(extra), true, 0, {}, {}});
            const auto shown = findMadeOnTarget(made).present;
            fs::create_directory(extra);
            const std::string said = removeMadeOnTarget(made, shown);
            assert(said.find("Extra") != std::string::npos && untouched() && fs::exists(extra)
                   && "a path not shown: nothing is removed");
            fs::remove(extra);
            assert(removeMadeOnTarget(made, shown).empty() && !fs::exists(library) && "as shown: removed");
        }
        fs::remove_all(stick);
        std::cout << "case (#232 S4b: a Carry On removes only what the copy left, as it left it) OK\n";
    }

    // #296: a cover that does not read whole is left out, as one that
    // does not open is; part of it went onto the stick under the hash of
    // that part.
    {
        const fs::path cover = root / "short-cover.jpg";
        {
            std::ofstream out(cover, std::ios::binary);
            const std::string jpeg = std::string("\xFF\xD8\xFF", 3) + std::string(4000, 'j');
            out.write(jpeg.data(), static_cast<std::streamsize>(jpeg.size()));
        }
        const fs::path target = root / "short cover" / "Engine Library";
        std::vector<Track> tracks = {makeTrack("a1", "Cover", "Artist", pathToUtf8(root / "song1.mp3"))};
        tracks[0].artworkPath = pathToUtf8(cover);
        // One that is not there at all is not said to be cut short.
        tracks.push_back(makeTrack("a2", "Gone", "Artist", pathToUtf8(root / "song2.mp3")));
        tracks[1].artworkPath = pathToUtf8(root / "no-such-cover.jpg");
        const ReadStops stops(cover, 100);
        const auto result = EngineLibraryCreator::create(pathToUtf8(target), tracks, EngineSchemaGeneration::V2, {});
        assert(result.errorMessage.empty());
        assert(result.artworkCopied == 0 && "part of a cover is not stored as the cover");
        assert(result.coversNotReadWhole == std::vector<std::string>{pathToUtf8(cover)}
               && "and it is named, once, by its path");
        std::cout << "case (#296: a cover that does not read whole is left out) OK\n";
    }

    // The sentence for those covers names five, then counts the rest, and
    // says what to do; the log keeps every path (#296).
    {
        using seabass::infrastructure::engine::describeCoversNotReadWhole;
        assert(describeCoversNotReadWhole({}).empty());
        const std::string one = describeCoversNotReadWhole({"/m/a.jpg"});
        assert(one.find("One cover image could not be read whole and was left out: /m/a.jpg.") == 0);
        assert(one.find("check that disk, then create the library again to include it.") != std::string::npos);
        std::vector<std::string> seven;
        for (int i = 1; i <= 7; ++i) {
            seven.push_back("/m/c" + std::to_string(i) + ".jpg");
        }
        const std::string many = describeCoversNotReadWhole(seven);
        assert(many.find("7 cover images could not be read whole and were left out: "
                         "/m/c1.jpg, /m/c2.jpg, /m/c3.jpg, /m/c4.jpg, /m/c5.jpg and 2 more.")
                   == 0
               && "five named, the rest counted");
        assert(many.find("/m/c6.jpg") == std::string::npos && many.find("/m/c7.jpg") == std::string::npos);
        assert(many.find("create the library again to include them.") != std::string::npos);
        assert(many.find("--") == std::string::npos && many.find("\u2014") == std::string::npos);
        std::cout << "case (#296: covers not read whole, five named, then a count) OK\n";
    }

    fs::remove_all(root);
    std::cout << "All libdjinterop_engine_library_creator tests passed.\n";

    return 0;
}
