// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

#include <sqlite3.h>

#include <djinterop/djinterop.hpp>

#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/libdjinterop_engine_anonymizer.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::engine;
namespace fs = std::filesystem;

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_engine_anonymizer_test";
    fs::remove_all(root);
    fs::create_directories(root);

    fs::path sourceRoot = root / "source" / "Engine Library";
    fs::path destRoot = root / "dest" / "Engine Library";
    fs::create_directories(sourceRoot.parent_path());

    int64_t track1Id, track2Id, track3Id;
    {
        // A real, fresh Engine database -- same trust level as the
        // rest of this codebase's Engine-side tests. Tracks 1 and 2
        // share a real artist; track 3 has a different one.
        auto db = djinterop::engine::create_database(seabass::pathToUtf8(sourceRoot));

        djinterop::track_snapshot snapshot;
        snapshot.title = "Real Title 1";
        snapshot.artist = "Real Artist A";
        snapshot.comment = "Real Comment 1";
        // What a real stick holds: out of Engine Library, then down
        // into the stick's own Contents, beside real artist and album
        // folders. The test used to spell every path the way only an
        // export does, which is why nothing here noticed that the
        // hops were being dropped (seabass#13).
        snapshot.relative_path = "../Contents/Real Artist A/Real Album/real1.mp3";
        auto track1 = db.create_track(snapshot);
        track1Id = track1.id();

        // A real hot cue label -- free text a DJ typed per cue point,
        // the Engine-side equivalent of a rekordbox cue comment.
        djinterop::hot_cue cue;
        cue.label = "Real Drop Cue";
        cue.sample_offset = 44100.0;
        track1.set_hot_cue_at(0, cue);

        snapshot.title = "Real Title 2";
        snapshot.artist = "Real Artist A";
        snapshot.comment = "Real Comment 2";
        snapshot.relative_path = "../Contents/Real Artist A/Real Album/real2.mp3";
        auto track2 = db.create_track(snapshot);
        track2Id = track2.id();

        snapshot.title = "Real Title 3";
        snapshot.artist = "Real Artist B";
        snapshot.comment = "Real Comment 3";
        // Deliberately hopless: a library whose paths are already
        // relative to the same directory must not gain hops it never
        // had.
        snapshot.relative_path = "Contents/real3.mp3";
        auto track3 = db.create_track(snapshot);
        track3Id = track3.id();

        auto root_pl = db.create_root_playlist("Real Playlist");
        root_pl.add_track_back(track1);
        root_pl.add_track_back(track2);
        root_pl.add_track_back(track3);
        auto nested = root_pl.create_sub_playlist("Real Nested Playlist");
        nested.add_track_back(track3);
    }

    // A cover kept inside the database, the way older libraries store
    // them: an image is as identifying as a title.
    const std::string coverMarker = "A-REAL-COVER-KEPT-IN-THE-ROW";
    {
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(sourceRoot / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
        const std::string image = std::string("\xFF\xD8\xFF", 3) + coverMarker;
        sqlite3_stmt *insert = nullptr;
        assert(sqlite3_prepare_v2(handle,
                                  "INSERT INTO AlbumArt (id, hash, albumArt) VALUES "
                                  "(7, '551c96558e2eb05ea31f3735b129f242b720c15', ?);",
                                  -1, &insert, nullptr)
               == SQLITE_OK);
        sqlite3_bind_blob(insert, 1, image.data(), static_cast<int>(image.size()), SQLITE_TRANSIENT);
        assert(sqlite3_step(insert) == SQLITE_DONE);
        sqlite3_finalize(insert);
        assert(sqlite3_exec(handle, ("UPDATE Track SET albumArtId = 7 WHERE id = " + std::to_string(track1Id)).c_str(),
                            nullptr, nullptr, nullptr)
               == SQLITE_OK);
        // A file-kind row with an empty value in albumArt: nothing to take
        // out, and its hash names a file, so it stays.
        assert(sqlite3_exec(handle,
                            "INSERT INTO AlbumArt (id, hash, albumArt) VALUES "
                            "(8, x'1111111111111111111111111111111111111111', x'');",
                            nullptr, nullptr, nullptr)
               == SQLITE_OK);
        sqlite3_close(handle);
    }

    auto result = anonymizeEngineLibrary(seabass::pathToUtf8(sourceRoot), seabass::pathToUtf8(destRoot));

    assert(result.errorMessage.empty());
    assert(result.tracksAnonymized == 3);
    assert(result.playlistsRenamed == 2);  // root + nested
    std::cout << "case 1 (anonymizeEngineLibrary: rename counts correct) OK\n";

    auto dbAfter = djinterop::engine::load_database(seabass::pathToUtf8(destRoot));
    assert(dbAfter.track_by_id(track1Id).has_value());
    assert(dbAfter.track_by_id(track2Id).has_value());
    assert(dbAfter.track_by_id(track3Id).has_value());
    std::cout << "case 2 (every track is kept) OK\n";

    auto t1 = *dbAfter.track_by_id(track1Id);
    auto t2 = *dbAfter.track_by_id(track2Id);
    assert(t1.title() != std::optional<std::string>("Real Title 1"));
    assert(t2.title() != std::optional<std::string>("Real Title 2"));
    assert(t1.title() != t2.title());  // distinct per-track placeholders
    assert(t1.comment() != std::optional<std::string>("Real Comment 1"));
    // The last track too, so a pass that stopped short of the end could
    // not pass this.
    auto t3 = *dbAfter.track_by_id(track3Id);
    assert(t3.title() != std::optional<std::string>("Real Title 3"));
    assert(t3.comment() != std::optional<std::string>("Real Comment 3"));
    assert(t3.artist() != std::optional<std::string>("Real Artist B"));
    assert(t3.title() != t2.title());
    std::cout << "case 3 (title/comment obfuscated and distinct per track) OK\n";

    assert(t1.artist() == t2.artist());  // shared real artist -> same placeholder
    assert(t1.artist() != std::optional<std::string>("Real Artist A"));
    std::cout << "case 4 (tracks sharing a real artist still share their placeholder artist) OK\n";

    for (const auto &pl : dbAfter.root_playlists()) {
        assert(pl.name() != "Real Playlist");  // renamed
        auto tracks = pl.tracks();
        bool has1 = false, has2 = false, has3 = false;
        for (const auto &t : tracks) {
            if (t.id() == track1Id) has1 = true;
            if (t.id() == track2Id) has2 = true;
            if (t.id() == track3Id) has3 = true;
        }
        assert(has1 && has2 && has3);
        for (const auto &child : pl.children()) {
            assert(child.name() != "Real Nested Playlist");  // nested playlist renamed too
        }
    }
    std::cout << "case 5 (playlist membership kept; names renamed, incl. nested) OK\n";

    auto keptCue = t1.hot_cue_at(0);
    assert(keptCue.has_value());
    assert(keptCue->label != "Real Drop Cue");
    assert(!keptCue->label.empty());
    assert(keptCue->sample_offset == 44100.0);  // position untouched, only the label changed
    std::cout << "case 6 (real hot cue label is obfuscated, not left verbatim; position untouched) OK\n";

    // Where the audio is, relative to the catalog, has to survive: the
    // two catalogs of one stick describe ONE set of files, and the path
    // is the matcher's most reliable signal for saying so. The real
    // artist and album folders are gone; the hops out of Engine Library
    // are not.
    assert(t1.relative_path().rfind("../Contents/", 0) == 0);
    assert(t2.relative_path().rfind("../Contents/", 0) == 0);
    assert(t1.relative_path().find("Real Artist A") == std::string::npos);
    assert(t1.relative_path().find("Real Album") == std::string::npos);
    assert(t1.relative_path().find("real1.mp3") == std::string::npos);
    // And a path that never had hops does not acquire any.
    assert(t3.relative_path().rfind("Contents/", 0) == 0);
    assert(t3.relative_path().find("..") == std::string::npos);
    std::cout << "case 7 (the path keeps its hops out of Engine Library, loses the real folders) OK\n";

    // Source untouched -- every edit happens on the destination copy.
    auto dbSource = djinterop::engine::load_database(seabass::pathToUtf8(sourceRoot));
    auto sourceTrack1 = *dbSource.track_by_id(track1Id);
    assert(sourceTrack1.title() == std::optional<std::string>("Real Title 1"));
    assert(sourceTrack1.hot_cue_at(0)->label == "Real Drop Cue");
    std::cout << "case 8 (source library untouched) OK\n";

    // The cover is gone from the export, and not merely from the live row:
    // the file itself no longer holds its bytes. The row stays, so the
    // track still points where it did.
    {
        assert(result.albumArtImagesRemoved == 1);  // not the empty value beside a file hash
        const fs::path exported = destRoot / "Database2" / "m.db";
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(exported).c_str(), &handle) == SQLITE_OK);
        sqlite3_stmt *stmt = nullptr;
        assert(sqlite3_prepare_v2(handle, "SELECT a.id, a.albumArt IS NULL FROM Track t JOIN AlbumArt a "
                                          "ON a.id = t.albumArtId WHERE t.id = ?;",
                                  -1, &stmt, nullptr)
               == SQLITE_OK);
        sqlite3_bind_int64(stmt, 1, track1Id);
        assert(sqlite3_step(stmt) == SQLITE_ROW);
        assert(sqlite3_column_int(stmt, 0) == 7);
        assert(sqlite3_column_int(stmt, 1) == 1);
        sqlite3_finalize(stmt);
        sqlite3_close(handle);
        std::ifstream in(exported, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        assert(bytes.find(coverMarker) == std::string::npos);
    }
    std::cout << "case 9 (a cover kept in the database is not exported) OK\n";

    // The export audits clean: a row whose image was taken out keeps no
    // hash that names one, so it reads as Engine's empty "no cover" row
    // rather than a cover the export lost.
    {
        const ArtworkAudit audit = auditArtwork(seabass::pathToUtf8(destRoot));
        assert(audit.error.empty());
        assert(audit.unreadable.empty());
    }
    {
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(destRoot / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
        sqlite3_stmt *stmt = nullptr;
        assert(sqlite3_prepare_v2(handle, "SELECT typeof(hash), length(hash) FROM AlbumArt WHERE id = 8;", -1, &stmt,
                                  nullptr)
               == SQLITE_OK);
        assert(sqlite3_step(stmt) == SQLITE_ROW);
        assert(std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))) == "blob");
        assert(sqlite3_column_int(stmt, 1) == 20);
        sqlite3_finalize(stmt);
        sqlite3_close(handle);
    }
    std::cout << "case 10 (an export with its covers taken out audits clean) OK\n";

    // A schema whose AlbumArt has no albumArt column keeps no covers in the
    // database, and exports as any other.
    {
        const fs::path plainSource = root / "plain-source" / "Engine Library";
        const fs::path plainDest = root / "plain-dest" / "Engine Library";
        fs::create_directories(plainSource.parent_path());
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(plainSource));
            djinterop::track_snapshot snapshot;
            snapshot.title = "Plain";
            snapshot.relative_path = "../Contents/plain.mp3";
            db.create_track(snapshot);
        }
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(plainSource / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
        assert(sqlite3_exec(handle,
                            "PRAGMA foreign_keys = OFF; DROP INDEX IF EXISTS index_AlbumArt_hash; DROP TABLE AlbumArt; "
                            "CREATE TABLE AlbumArt (id INTEGER PRIMARY KEY AUTOINCREMENT, hash TEXT); "
                            "INSERT INTO AlbumArt (id, hash) VALUES (1, '');",
                            nullptr, nullptr, nullptr)
               == SQLITE_OK);
        sqlite3_close(handle);
        const auto plain = anonymizeEngineLibrary(seabass::pathToUtf8(plainSource), seabass::pathToUtf8(plainDest));
        if (!plain.errorMessage.empty()) {
            std::cerr << plain.errorMessage << "\n";
        }
        assert(plain.errorMessage.empty());
        assert(plain.albumArtImagesRemoved == 0);
    }
    std::cout << "case 11 (a schema without an image column exports) OK\n";

    // The covers leave the file even before it is compacted: the pages they
    // sat on are overwritten as they are cleared. And a compaction that
    // cannot run (another connection reading) says so.
    {
        const fs::path strip = root / "strip-only" / "Engine Library";
        fs::create_directories(strip / "Database2");
        const fs::path db = strip / "Database2" / "m.db";
        const std::string marker = "A-COVER-THAT-MUST-NOT-STAY-IN-THE-FILE";
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
        assert(sqlite3_exec(handle, "CREATE TABLE AlbumArt (id INTEGER PRIMARY KEY, hash TEXT, albumArt BLOB);", nullptr,
                            nullptr, nullptr)
               == SQLITE_OK);
        sqlite3_stmt *insert = nullptr;
        assert(sqlite3_prepare_v2(handle, "INSERT INTO AlbumArt (id, hash, albumArt) VALUES (1, 'abc', ?);", -1, &insert,
                                  nullptr)
               == SQLITE_OK);
        const std::string image = std::string("\xFF\xD8\xFF", 3) + marker + std::string(3000, 'z');
        sqlite3_bind_blob(insert, 1, image.data(), static_cast<int>(image.size()), SQLITE_TRANSIENT);
        assert(sqlite3_step(insert) == SQLITE_DONE);
        sqlite3_finalize(insert);
        sqlite3_close(handle);
        assert(stripAlbumArtImages(seabass::pathToUtf8(strip)) == 1);
        std::ifstream in(db, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        assert(bytes.find(marker) == std::string::npos);

        sqlite3 *reader = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(db).c_str(), &reader) == SQLITE_OK);
        assert(sqlite3_exec(reader, "BEGIN; SELECT count(*) FROM AlbumArt;", nullptr, nullptr, nullptr) == SQLITE_OK);
        assert(!compactDatabase(seabass::pathToUtf8(db)));
        sqlite3_exec(reader, "COMMIT;", nullptr, nullptr, nullptr);
        sqlite3_close(reader);
        assert(compactDatabase(seabass::pathToUtf8(db)));
    }
    std::cout << "case 12 (covers leave the file as they are cleared, and a failed compaction is said) OK\n";

    // A schema 3.0.3 library keeps a row per track saved for offline
    // streaming, with the service's product id and a licence token. Those
    // rows go whole.
    {
        const fs::path offSource = root / "off-source" / "Engine Library";
        const fs::path offDest = root / "off-dest" / "Engine Library";
        fs::create_directories(offSource.parent_path());
        int64_t offId = 0;
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(offSource),
                                                         djinterop::engine::engine_schema::schema_3_0_3);
            djinterop::track_snapshot snapshot;
            snapshot.title = "Offline";
            snapshot.relative_path = "../Contents/offline.mp4";
            offId = db.create_track(snapshot).id();
        }
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(offSource / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
        assert(sqlite3_exec(handle,
                            ("INSERT INTO OfflineStreamingMetadata (trackId, productId, licenseSecurityToken) "
                             "VALUES (" + std::to_string(offId) + ", '918273645', 'REALLICENCETOKEN');").c_str(),
                            nullptr, nullptr, nullptr)
               == SQLITE_OK);
        sqlite3_close(handle);

        const auto offline = anonymizeEngineLibrary(seabass::pathToUtf8(offSource), seabass::pathToUtf8(offDest));
        assert(offline.errorMessage.empty());
        assert(offline.offlineStreamingRowsRemoved == 1);

        const fs::path exported = offDest / "Database2" / "m.db";
        assert(sqlite3_open(seabass::pathToUtf8(exported).c_str(), &handle) == SQLITE_OK);
        sqlite3_stmt *stmt = nullptr;
        assert(sqlite3_prepare_v2(handle, "SELECT count(*) FROM OfflineStreamingMetadata;", -1, &stmt, nullptr)
               == SQLITE_OK);
        assert(sqlite3_step(stmt) == SQLITE_ROW);
        assert(sqlite3_column_int(stmt, 0) == 0);
        sqlite3_finalize(stmt);
        sqlite3_close(handle);
        std::ifstream in(exported, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        assert(bytes.find("918273645") == std::string::npos);
        assert(bytes.find("REALLICENCETOKEN") == std::string::npos);
    }
    std::cout << "case 13 (offline streaming rows leave an export) OK\n";

    std::cout << "all cases passed\n";
    return 0;
}
