// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <sqlite3.h>

#include <djinterop/djinterop.hpp>

#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/libdjinterop_engine_anonymizer.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::infrastructure::engine;
namespace fs = std::filesystem;

namespace
{

std::vector<std::string> rowsOf(const fs::path &database, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    assert(sqlite3_open(seabass::pathToUtf8(database).c_str(), &handle) == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    const int prepared = sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr);
    if (prepared != SQLITE_OK) {
        std::cerr << sqlite3_errmsg(handle) << ": " << sql << "\n";
    }
    assert(prepared == SQLITE_OK);
    std::vector<std::string> rows;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
        rows.emplace_back(text != nullptr ? text : "");
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return rows;
}

// "table.column" to how many rows hold a text or a blob there.
std::map<std::string, long long> filledColumns(const fs::path &database)
{
    std::map<std::string, long long> filled;
    for (const std::string &table : rowsOf(database, "SELECT name FROM sqlite_master WHERE type = 'table'")) {
        for (const std::string &column : rowsOf(database, "SELECT name FROM pragma_table_xinfo('" + table + "')")) {
            const std::string name = "\"" + column + "\"";
            const long long rows = std::stoll(rowsOf(database, "SELECT count(*) FROM \"" + table + "\" WHERE typeof(" + name
                                                                   + ") IN ('text', 'blob') AND length(CAST(" + name
                                                                   + " AS BLOB)) > 0")[0]);
            if (rows > 0) {
                filled[table + "." + column] = rows;
            }
        }
    }
    return filled;
}

// The columns an export is meant to come without. One that is emptied and
// not here is one somebody has to look at: is it a text a person typed, or
// something the export needs, like the cues?
const std::set<std::string> meantToBeEmptied = {
    "AlbumArt.albumArt", "OfflineStreamingMetadata.licenseSecurityToken", "OfflineStreamingMetadata.productId",
    "Pack.changeLogDatabaseUuid", "Pack.packId", "Smartlist.lastEditTime", "Smartlist.listUuid",
    "Smartlist.nextListUuid", "Smartlist.nextPlaylistPath", "Smartlist.parentPlaylistPath", "Smartlist.rules",
    "Smartlist.title", "Track.albumArt",
    // A digest of the picture in the song's file. Seabass reads it nowhere.
    "Track.albumArtSourceHash", "Track.composer", "Track.remixer",
};

// Whether every column that lost a text or a blob between the two is one of
// those; says which is not.
bool onlyMeantColumnsEmptied(const std::map<std::string, long long> &before, const fs::path &exported)
{
    const auto after = filledColumns(exported);
    bool all = true;
    for (const auto &[column, rows] : before) {
        const auto left = after.find(column);
        if ((left == after.end() || left->second < rows) && meantToBeEmptied.count(column) == 0) {
            std::cerr << "the export lost what was in " << column << "\n";
            all = false;
        }
    }
    return all;
}

}  // namespace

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

    // A cover linked by path rather than kept: Engine's rekordbox import
    // writes "image://fileart//<path>" into AlbumArt.hash, a player as
    // /media/<stick label>/PIONEER/Artwork/..., a computer as wherever it
    // had the stick or the music. The label names the stick and a
    // computer's path names its user and folders, so neither may leave in
    // an export; the part under PIONEER/ is rekordbox's own numbering and
    // stays, so a link still reads as a link to an artwork file.
    {
        const fs::path linkSource = root / "link-source" / "Engine Library";
        const fs::path linkDest = root / "link-dest" / "Engine Library";
        fs::create_directories(linkSource.parent_path());
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(linkSource));
            djinterop::track_snapshot snapshot;
            snapshot.title = "Linked";
            snapshot.relative_path = "../Contents/linked.mp3";
            db.create_track(snapshot);
        }
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(linkSource / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
        const std::string onPlayer = "image://fileart//media/REALSTICKLABEL/PIONEER/Artwork/00002/a27_m.jpg";
        const std::string onComputer = "image://fileart//home/realusername/Music/Real Artist Folder/cover.jpg";
        sqlite3_stmt *insert = nullptr;
        assert(sqlite3_prepare_v2(handle, "INSERT INTO AlbumArt (id, hash, albumArt) VALUES (?, ?, NULL);", -1, &insert,
                                  nullptr)
               == SQLITE_OK);
        int id = 20;
        for (const std::string *link : {&onPlayer, &onComputer}) {
            sqlite3_bind_int(insert, 1, id++);
            sqlite3_bind_blob(insert, 2, link->data(), static_cast<int>(link->size()), SQLITE_TRANSIENT);
            assert(sqlite3_step(insert) == SQLITE_DONE);
            sqlite3_reset(insert);
        }
        sqlite3_finalize(insert);
        sqlite3_close(handle);

        const auto linked = anonymizeEngineLibrary(seabass::pathToUtf8(linkSource), seabass::pathToUtf8(linkDest));
        assert(linked.errorMessage.empty());
        assert(linked.artworkLinksScrubbed == 2);

        const fs::path exported = linkDest / "Database2" / "m.db";
        assert(sqlite3_open(seabass::pathToUtf8(exported).c_str(), &handle) == SQLITE_OK);
        sqlite3_stmt *stmt = nullptr;
        assert(sqlite3_prepare_v2(handle, "SELECT typeof(hash), CAST(hash AS TEXT) FROM AlbumArt WHERE id = ?;", -1,
                                  &stmt, nullptr)
               == SQLITE_OK);
        const auto hashOf = [&](int rowId) {
            sqlite3_bind_int(stmt, 1, rowId);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            assert(std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))) == "blob");
            const std::string hash(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1)));
            sqlite3_reset(stmt);
            return hash;
        };
        assert(hashOf(20) == "image://fileart//media/STICK/PIONEER/Artwork/00002/a27_m.jpg");
        const std::string computer = hashOf(21);
        assert(computer.rfind("image://fileart//Contents/", 0) == 0);
        assert(computer.size() > std::string("image://fileart//Contents/").size());
        sqlite3_finalize(stmt);
        sqlite3_close(handle);

        std::ifstream in(exported, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        for (const char *gone : {"REALSTICKLABEL", "realusername", "Real Artist Folder"}) {
            assert(bytes.find(gone) == std::string::npos);
        }
    }
    std::cout << "case 13 (artwork links lose the stick label and the computer's path) OK\n";

    // A streaming track's link names the recording on the service as
    // surely as its title does: "streaming://TIDAL/Track/<the service's
    // id>". The service and the shape stay, so it still reads as a
    // streaming track; the id does not. Its OfflineStreamingMetadata row
    // (schema 3.0.3), with the service's product id and a licence token,
    // goes whole.
    {
        const fs::path streamSource = root / "stream-source" / "Engine Library";
        const fs::path streamDest = root / "stream-dest" / "Engine Library";
        fs::create_directories(streamSource.parent_path());
        int64_t streamId = 0;
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(streamSource),
                                                         djinterop::engine::engine_schema::schema_3_0_3);
            djinterop::track_snapshot snapshot;
            snapshot.title = "Streamed";
            snapshot.relative_path = "../Contents/streamed.mp4";
            streamId = db.create_track(snapshot).id();
        }
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(streamSource / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
        assert(sqlite3_exec(handle,
                            ("UPDATE Track SET streamingSource = 'TIDAL', uri = 'streaming://TIDAL/Track/918273645' "
                             "WHERE id = " + std::to_string(streamId) + ";").c_str(),
                            nullptr, nullptr, nullptr)
               == SQLITE_OK);
        assert(sqlite3_exec(handle,
                            ("INSERT INTO OfflineStreamingMetadata (trackId, productId, licenseSecurityToken) "
                             "VALUES (" + std::to_string(streamId) + ", '918273645', 'REALLICENCETOKEN');").c_str(),
                            nullptr, nullptr, nullptr)
               == SQLITE_OK);
        sqlite3_close(handle);

        const auto streamed = anonymizeEngineLibrary(seabass::pathToUtf8(streamSource), seabass::pathToUtf8(streamDest));
        assert(streamed.errorMessage.empty());
        assert(streamed.streamingLinksScrubbed == 2);  // the link and the offline row

        const fs::path exported = streamDest / "Database2" / "m.db";
        assert(sqlite3_open(seabass::pathToUtf8(exported).c_str(), &handle) == SQLITE_OK);
        sqlite3_stmt *stmt = nullptr;
        assert(sqlite3_prepare_v2(handle, "SELECT uri, streamingSource FROM Track WHERE id = ?;", -1, &stmt, nullptr)
               == SQLITE_OK);
        sqlite3_bind_int64(stmt, 1, streamId);
        assert(sqlite3_step(stmt) == SQLITE_ROW);
        assert(std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)))
               == "streaming://TIDAL/Track/" + std::to_string(streamId));
        assert(std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1))) == "TIDAL");
        sqlite3_finalize(stmt);
        stmt = nullptr;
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
    std::cout << "case 14 (a streaming link loses the service's id for the recording) OK\n";

    // keepWaveforms wins over slimForTesting for the waveforms: the
    // overview blob and the .rgb previews stay, where slim alone drops
    // both. The titles go either way.
    {
        const fs::path waveSource = root / "wave-source" / "Engine Library";
        fs::create_directories(waveSource.parent_path());
        int64_t waveId = 0;
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(waveSource));
            djinterop::track_snapshot snapshot;
            snapshot.title = "Real Waveform Title";
            snapshot.relative_path = "../Contents/wave.mp3";
            snapshot.sample_count = 44100 * 10;
            snapshot.sample_rate = 44100;
            snapshot.waveform = std::vector<djinterop::waveform_entry>(
                1024, djinterop::waveform_entry{{10, 255}, {20, 255}, {30, 255}});
            waveId = db.create_track(snapshot).id();
        }
        const fs::path rgb = waveSource / "Database2" / "OverviewData" / "some-uuid" / (std::to_string(waveId) + ".rgb");
        fs::create_directories(rgb.parent_path());
        std::ofstream(rgb, std::ios::binary) << std::string(64, '\x7f');

        const auto overviewOf = [](const fs::path &engineLibrary) {
            sqlite3 *handle = nullptr;
            assert(sqlite3_open(seabass::pathToUtf8(engineLibrary / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(handle, "SELECT overviewWaveFormData FROM PerformanceData;", -1, &stmt, nullptr)
                   == SQLITE_OK);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            const auto *bytes = static_cast<const char *>(sqlite3_column_blob(stmt, 0));
            std::string blob(bytes ? bytes : "", static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)));
            sqlite3_finalize(stmt);
            sqlite3_close(handle);
            return blob;
        };
        const std::string sourceOverview = overviewOf(waveSource);
        assert(!sourceOverview.empty());  // fixture self-check

        const fs::path slimDest = root / "wave-slim" / "Engine Library";
        const auto slim = anonymizeEngineLibrary(seabass::pathToUtf8(waveSource), seabass::pathToUtf8(slimDest),
                                                 /*slimForTesting=*/true, /*keepWaveforms=*/false);
        assert(slim.errorMessage.empty());
        assert(slim.waveformRowsEmptied == 1);
        assert(overviewOf(slimDest).empty());
        assert(!fs::exists(slimDest / "Database2" / "OverviewData"));

        const fs::path keptDest = root / "wave-kept" / "Engine Library";
        const auto kept = anonymizeEngineLibrary(seabass::pathToUtf8(waveSource), seabass::pathToUtf8(keptDest),
                                                 /*slimForTesting=*/true, /*keepWaveforms=*/true);
        assert(kept.errorMessage.empty());
        assert(kept.waveformRowsEmptied == 0);
        assert(overviewOf(keptDest) == sourceOverview);
        const fs::path keptRgb = keptDest / "Database2" / "OverviewData" / "some-uuid" / (std::to_string(waveId) + ".rgb");
        assert(fs::exists(keptRgb) && fs::file_size(keptRgb) == 64);
        auto keptDb = djinterop::engine::load_database(seabass::pathToUtf8(keptDest));
        assert(keptDb.track_by_id(waveId)->title() != std::optional<std::string>("Real Waveform Title"));
    }
    std::cout << "case 15 (keepWaveforms keeps the overview and the .rgb previews that slim drops) OK\n";

    // Every text nobody said may stay (#598): composer and remixer,
    // Smartlists with their rules, and a column and a table no Engine has
    // yet. One word each, which the byte sweep never takes for prose. And
    // the id of the library, alike in every export of it, wherever it
    // stands.
    {
        const fs::path textSource = root / "text-source" / "Engine Library";
        const fs::path textDest = root / "text-dest" / "Engine Library";
        fs::create_directories(textSource.parent_path());
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(textSource));
            djinterop::track_snapshot snapshot;
            snapshot.title = "Own";
            snapshot.relative_path = "../Contents/Mr.Ownword";  // no ending of an audio file (#613)
            auto own = db.create_track(snapshot);
            snapshot.title = "Other";
            snapshot.relative_path = "../Contents/other.mp3";
            auto other = db.create_track(snapshot);
            auto list = db.create_root_playlist("Both");
            list.add_track_back(own);
            list.add_track_back(other);
        }
        const auto run = [](sqlite3 *handle, const std::string &sql) {
            char *error = nullptr;
            const bool ok = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &error) == SQLITE_OK;
            if (!ok) {
                std::cerr << sql << ": " << (error != nullptr ? error : "") << "\n";
            }
            sqlite3_free(error);
            assert(ok);
        };
        const auto textOf = [](sqlite3 *handle, const std::string &sql) {
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            const std::string value(text != nullptr ? text : "(null)");
            sqlite3_finalize(stmt);
            return value;
        };
        const std::string otherLibrary = "3f2b8a11-90aa-4c1e-8d5f-0c55aa7e1234";
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(textSource / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
        const std::string library = textOf(handle, "SELECT uuid FROM Information;");
        assert(library.size() == 36);
        run(handle, "UPDATE Track SET composer = 'Composerword', remixer = 'Remixerword', year = 1999;");
        run(handle, "UPDATE Track SET originDatabaseUuid = '" + otherLibrary + "' WHERE path LIKE '%other%';");
        run(handle, "UPDATE PlaylistEntity SET databaseUuid = '" + otherLibrary
                        + "' WHERE trackId = (SELECT id FROM Track WHERE path LIKE '%other%');");
        run(handle, "CREATE TABLE IF NOT EXISTS Smartlist (listUuid TEXT NOT NULL PRIMARY KEY, title TEXT, "
                    "parentPlaylistPath TEXT, nextPlaylistPath TEXT, nextListUuid TEXT, rules TEXT, lastEditTime DATETIME);");
        run(handle, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) VALUES "
                    "('one', 'Smarttitleword', 'Parentword;', 'Nextword;', '', '{\"r\":\"Ruleword\"}'), "
                    "('two', 'Smartsecondword', '', '', '', '');");
        run(handle, "ALTER TABLE Track ADD COLUMN mood TEXT;");
        run(handle, "UPDATE Track SET mood = 'Moodword';");
        run(handle, "ALTER TABLE Track ADD COLUMN moodBytes INTEGER;");
        run(handle, "UPDATE Track SET moodBytes = CAST('Bytesword' AS BLOB);");
        run(handle, "CREATE TABLE TrackNote (id INTEGER PRIMARY KEY, note TEXT NOT NULL);");
        run(handle, "INSERT INTO TrackNote (note) VALUES ('Noteword'), ('Notesecondword');");
        sqlite3_close(handle);
        for (const std::string &id : {library, otherLibrary}) {
            const fs::path rgb = textSource / "Database2" / "OverviewData" / id / "1.rgb";
            fs::create_directories(rgb.parent_path());
            std::ofstream(rgb, std::ios::binary) << std::string(64, '\x7f');
        }

        const auto texts = anonymizeEngineLibrary(seabass::pathToUtf8(textSource), seabass::pathToUtf8(textDest));
        if (!texts.errorMessage.empty()) {
            std::cerr << texts.errorMessage << "\n";
        }
        assert(texts.errorMessage.empty());

        const fs::path exported = textDest / "Database2" / "m.db";
        {
            std::ifstream in(exported, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            bool clean = true;
            for (const std::string &word :
                 {std::string("Composerword"), std::string("Remixerword"), std::string("Smarttitleword"),
                  std::string("Smartsecondword"), std::string("Parentword"), std::string("Nextword"),
                  std::string("Ownword"), std::string("Ruleword"), std::string("Moodword"), std::string("Bytesword"), std::string("Noteword"),
                  std::string("Notesecondword"), library, otherLibrary}) {
                if (bytes.find(word) != std::string::npos) {
                    std::cerr << "LEAK: " << word << " is still in the exported m.db\n";
                    clean = false;
                }
            }
            assert(clean);
        }
        assert(sqlite3_open(seabass::pathToUtf8(exported).c_str(), &handle) == SQLITE_OK);
        assert(textOf(handle, "SELECT count(*) FROM Track WHERE year = 1999;") == "2" && "a number stays");
        // Two libraries stay two, and every entry finds its track.
        assert(textOf(handle, "SELECT count(DISTINCT originDatabaseUuid) FROM Track;") == "2");
        assert(textOf(handle, "SELECT count(*) FROM Track t JOIN Information i ON i.uuid = t.originDatabaseUuid;") == "1");
        assert(textOf(handle, "SELECT count(*) FROM PlaylistEntity e JOIN Track t ON t.originDatabaseUuid = e.databaseUuid "
                              "AND t.id = e.trackId;")
               == "2");
        const std::string renamed = textOf(handle, "SELECT uuid FROM Information;");
        const std::string renamedOther = textOf(handle, "SELECT originDatabaseUuid FROM Track WHERE originDatabaseUuid NOT IN "
                                                        "(SELECT uuid FROM Information);");
        sqlite3_close(handle);
        // The overview files are found by that id.
        const fs::path overviews = textDest / "Database2" / "OverviewData";
        assert(fs::exists(overviews / renamed / "1.rgb"));
        assert(fs::exists(overviews / renamedOther / "1.rgb"));
        assert(!fs::exists(overviews / library) && !fs::exists(overviews / otherLibrary));

        // An export of the export says the same.
        const fs::path againDest = root / "text-again" / "Engine Library";
        const auto again = anonymizeEngineLibrary(seabass::pathToUtf8(textDest), seabass::pathToUtf8(againDest));
        assert(again.errorMessage.empty());
        assert(sqlite3_open(seabass::pathToUtf8(againDest / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK);
        assert(textOf(handle, "SELECT uuid FROM Information;") == renamed);
        sqlite3_close(handle);
    }
    std::cout << "case 16 (a text nobody said may stay is taken out, and the library's id with it) OK\n";

    // What a track is worth having for: its cues, loops, beat grid and
    // waveform. Engine 2.x keeps all of it in Track, 3.x in a table of its
    // own. And a streaming link of a service with a blank in its name.
    for (const auto schema : {djinterop::engine::engine_schema::schema_2_18_0, djinterop::engine::engine_schema::schema_2_21_2,
                              djinterop::engine::engine_schema::schema_3_0_2}) {
        const std::string version = djinterop::engine::to_string(schema);
        const fs::path source = root / ("analysed-source-" + version) / "Engine Library";
        const fs::path dest = root / ("analysed-dest-" + version) / "Engine Library";
        fs::create_directories(source.parent_path());
        std::int64_t id = 0;
        std::vector<std::optional<djinterop::hot_cue>> cuesBefore;
        std::vector<std::optional<djinterop::loop>> loopsBefore;
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(source), schema);
            djinterop::track_snapshot snapshot;
            snapshot.title = "Analysed";
            snapshot.relative_path = "../Contents/analysed.wav";
            snapshot.sample_rate = 44100.0;
            snapshot.sample_count = 44100ull * 120;
            snapshot.duration = std::chrono::milliseconds(120000);
            snapshot.bpm = 120.0;
            snapshot.beatgrid = {{-4, -2.0 * 22050}, {236, 238.0 * 22050}};
            // No two parts alike, so a wrong or a cut one is seen.
            for (unsigned i = 0; i < 1024; ++i) {
                const unsigned mixed = (i * 2654435761u) >> 8;
                snapshot.waveform.push_back(djinterop::waveform_entry{{static_cast<std::uint8_t>(mixed), 255},
                                                                      {static_cast<std::uint8_t>(mixed >> 8), 255},
                                                                      {static_cast<std::uint8_t>(mixed >> 16), 255}});
            }
            auto track = db.create_track(snapshot);
            id = track.id();
            djinterop::hot_cue cue;
            cue.label = "Wintercue";
            cue.sample_offset = 44100.0;
            cue.color = djinterop::pad_color{0x12, 0x34, 0x56, 0xFF};
            track.set_hot_cue_at(2, cue);
            djinterop::loop loop;
            loop.label = "Winterloop";
            loop.start_sample_offset = 88200.0;
            loop.end_sample_offset = 176400.0;
            loop.color = djinterop::pad_color{0x65, 0x43, 0x21, 0xFF};
            track.set_loop_at(1, loop);
            cuesBefore = track.hot_cues();
            loopsBefore = track.loops();
        }
        const fs::path sourceDb = source / "Database2" / "m.db";
        rowsOf(sourceDb, "UPDATE Track SET streamingSource = 'Beatport LINK', "
                         "uri = 'streaming://Beatport%20LINK/Track/918273645'");
        const bool inTrack = !rowsOf(sourceDb, "SELECT 1 FROM pragma_table_xinfo('Track') WHERE name = 'quickCues'").empty();
        assert(inTrack == (version[0] == '2'));
        const std::string table = inTrack ? "Track" : "PerformanceData";
        // All five are there to be lost, in every one of these schemas.
        for (const char *column : {"trackData", "overviewWaveFormData", "beatData", "quickCues", "loops"}) {
            const auto bytes = rowsOf(sourceDb, std::string("SELECT coalesce(length(") + column + "), 0) FROM " + table);
            if (bytes.size() != 1 || bytes[0] == "0") {
                std::cerr << version << ": " << table << "." << column << " is empty before the export\n";
            }
            assert(bytes.size() == 1 && bytes[0] != "0");
        }
        const std::string packed =
            "SELECT hex(trackData) || ' ' || hex(overviewWaveFormData) || ' ' || hex(beatData) FROM " + table;
        const auto packedBefore = rowsOf(sourceDb, packed);
        const auto before = filledColumns(sourceDb);

        const auto result = anonymizeEngineLibrary(seabass::pathToUtf8(source), seabass::pathToUtf8(dest));
        assert(result.errorMessage.empty() && result.tracksRefused == 0);

        const fs::path exported = dest / "Database2" / "m.db";
        assert(rowsOf(exported, packed) == packedBefore && "the waveform and the beat grid stay as they are");
        assert(onlyMeantColumnsEmptied(before, exported));
        assert(engineColumnsWithOtherTexts(seabass::pathToUtf8(dest)).empty());
        auto db = djinterop::engine::load_database(seabass::pathToUtf8(dest));
        const auto track = db.track_by_id(id);
        assert(track.has_value());
        // Of the cues and the loops the names change, and nothing else.
        auto cues = track->hot_cues();
        assert(cues.size() > 2 && cues[2] && cues[2]->sample_offset == 44100.0 && cues[2]->label.rfind("Cue ", 0) == 0);
        cues[2]->label = "Wintercue";
        assert(cues == cuesBefore);
        auto loops = track->loops();
        assert(loops.size() > 1 && loops[1] && loops[1]->start_sample_offset == 88200.0
               && loops[1]->end_sample_offset == 176400.0 && loops[1]->label.rfind("Cue ", 0) == 0);
        loops[1]->label = "Winterloop";
        assert(loops == loopsBefore);
        assert(track->beatgrid().size() == 2 && track->waveform().size() == 1024);
        assert(rowsOf(exported, "SELECT uri FROM Track")[0] == "streaming://Beatport%20LINK/Track/" + std::to_string(id));
        std::cout << "case 17 (" << version << ": cues, loops, beat grid, waveform and the service's name stay) OK\n";
    }

    // The libraries of the tests, which hold what real ones do: no column is
    // emptied that nobody meant to be.
    for (const std::string &name : {std::string("anonymized_library/engine"), std::string("one_stick_two_catalogs/engine"),
                                    std::string("duplicate_engine_library"), std::string("cue-offsets/stick/Engine Library")}) {
        const fs::path library = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / seabass::pathFromUtf8(name);
        assert(fs::is_regular_file(library / "Database2" / "m.db") && "the fixture is there");
        const fs::path source = root / "fixture-source";
        const fs::path dest = root / "fixture-dest";
        fs::remove_all(source);
        fs::remove_all(dest);
        fs::create_directories(source / "Database2");
        const fs::path sourceDb = source / "Database2" / "m.db";
        fs::copy_file(library / "Database2" / "m.db", sourceDb);
        // Rows of tracks that are gone may go too.
        rowsOf(sourceDb, "DELETE FROM PerformanceData WHERE trackId NOT IN (SELECT id FROM Track)");
        const auto before = filledColumns(sourceDb);
        assert(before.count("Track.path") == 1);
        const auto result = anonymizeEngineLibrary(seabass::pathToUtf8(source), seabass::pathToUtf8(dest));
        assert(result.errorMessage.empty());
        assert(onlyMeantColumnsEmptied(before, dest / "Database2" / "m.db"));
        std::cout << "case 18 (" << name << ": only what is meant to be is emptied) OK\n";
    }

    // What nothing cleans stays out: the cues of a track that is gone, and a
    // folder somebody made beside the database.
    {
        const fs::path source = root / "left-source" / "Engine Library";
        const fs::path dest = root / "left-dest" / "Engine Library";
        fs::create_directories(source.parent_path());
        {
            auto db = djinterop::engine::create_database(seabass::pathToUtf8(source));
            djinterop::track_snapshot snapshot;
            snapshot.title = "Kept";
            snapshot.relative_path = "../Contents/kept.mp3";
            db.create_track(snapshot);
        }
        const fs::path sourceDb = source / "Database2" / "m.db";
        rowsOf(sourceDb, "INSERT INTO PerformanceData (trackId, quickCues) VALUES (9001, CAST('Leftovercue' AS BLOB))");
        assert(rowsOf(sourceDb, "SELECT count(*) FROM PerformanceData")[0] == "2");
        fs::create_directories(source / "Database2" / "Wintertour" / "deep");
        std::ofstream(source / "Database2" / "Wintertour" / "deep" / "list.txt") << "Wintertour";
        fs::create_directories(source / "Database2" / "OverviewData");
        const auto result = anonymizeEngineLibrary(seabass::pathToUtf8(source), seabass::pathToUtf8(dest));
        assert(result.errorMessage.empty());
        assert(rowsOf(dest / "Database2" / "m.db", "SELECT count(*) FROM PerformanceData")[0] == "1");
        assert(!fs::exists(dest / "Database2" / "Wintertour") && fs::is_directory(dest / "Database2" / "OverviewData"));
        assert(result.removedUnanonymizableFiles == std::vector<std::string>{"Wintertour"});
        assert(fs::exists(source / "Database2" / "Wintertour" / "deep" / "list.txt") && "the library keeps its own");
        std::cout << "case 19 (cues of a track that is gone and an unknown folder stay out) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
