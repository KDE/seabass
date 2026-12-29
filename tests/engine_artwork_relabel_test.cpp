// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A Denon player's rekordbox import writes each cover as a link to the
// stick as the player mounts it, "image://fileart//media/<label>/...".
// Copied onto a stick with another label, those links name a mount that
// stick never gets: WS_NEW, made from WHALESHARK's backup, kept 1361 rows
// saying /media/WHALESHARK/ and a player showed 186 of its covers.
// relabelImportedArtworkLinks() renames exactly those links and nothing
// else, byte for byte.

#include <cassert>
#include <filesystem>
#include <fstream>
#include <span>
#include <iostream>
#include <map>
#include <string>
#include <tuple>

#include <sqlite3.h>

#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure::engine;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;

namespace
{

void exec(sqlite3 *db, const std::string &sql)
{
    char *error = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        std::cerr << "sql failed: " << (error ? error : "?") << " for " << sql << "\n";
        assert(false);
    }
}

// One AlbumArt row as stored: the hash's storage class and bytes, and the
// image's.
struct Row
{
    int hashType = SQLITE_NULL;
    std::string hash;
    int imageType = SQLITE_NULL;
    std::string image;
    bool operator==(const Row &other) const
    {
        return std::tie(hashType, hash, imageType, image)
               == std::tie(other.hashType, other.hash, other.imageType, other.image);
    }
};

std::string bytesOf(sqlite3_stmt *stmt, int column)
{
    const void *data = sqlite3_column_blob(stmt, column);
    const int size = sqlite3_column_bytes(stmt, column);
    return data == nullptr ? std::string() : std::string(static_cast<const char *>(data), static_cast<size_t>(size));
}

std::map<std::int64_t, Row> albumArt(const fs::path &file)
{
    sqlite3 *db = nullptr;
    assert(sqlite3_open_v2(pathToUtf8(file).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    assert(sqlite3_prepare_v2(db, "SELECT id, hash, albumArt FROM AlbumArt;", -1, &stmt, nullptr) == SQLITE_OK);
    std::map<std::int64_t, Row> rows;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Row row;
        row.hashType = sqlite3_column_type(stmt, 1);
        row.hash = bytesOf(stmt, 1);
        row.imageType = sqlite3_column_type(stmt, 2);
        row.image = bytesOf(stmt, 2);
        rows[sqlite3_column_int64(stmt, 0)] = row;
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return rows;
}

// Every Track row, as text, to show the relabel touched no other table.
std::string tracks(const fs::path &file)
{
    sqlite3 *db = nullptr;
    assert(sqlite3_open_v2(pathToUtf8(file).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    assert(sqlite3_prepare_v2(db, "SELECT * FROM Track ORDER BY id;", -1, &stmt, nullptr) == SQLITE_OK);
    std::string out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        for (int c = 0; c < sqlite3_column_count(stmt); ++c) {
            out += std::to_string(sqlite3_column_type(stmt, c)) + ":" + bytesOf(stmt, c) + "|";
        }
        out += "\n";
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return out;
}

// Inserts one row with the hash bound as a blob (how Engine's import
// stores its links) or as text, and returns its id.
std::int64_t plant(sqlite3 *db, const std::string &hash, bool hashAsBlob, const std::string &image = {})
{
    sqlite3_stmt *stmt = nullptr;
    assert(sqlite3_prepare_v2(db, "INSERT INTO AlbumArt (hash, albumArt) VALUES (?, ?);", -1, &stmt, nullptr)
           == SQLITE_OK);
    if (hashAsBlob) {
        sqlite3_bind_blob(stmt, 1, hash.data(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_text(stmt, 1, hash.data(), static_cast<int>(hash.size()), SQLITE_TRANSIENT);
    }
    if (image.empty()) {
        sqlite3_bind_null(stmt, 2);
    } else {
        sqlite3_bind_blob(stmt, 2, image.data(), static_cast<int>(image.size()), SQLITE_TRANSIENT);
    }
    assert(sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return sqlite3_last_insert_rowid(db);
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_engine_artwork_relabel_test";
    fs::remove_all(root);
    const fs::path library = root / "STICKA" / "Engine Library";
    fs::create_directories(library);
    // The committed real-scale library, whose own 1469 links all name
    // STICK, as the anonymizer has it: a third label, there in bulk, that no relabel of
    // STICKA may touch.
    fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine", library,
             fs::copy_options::recursive);
    const fs::path db = library / "Database2" / "m.db";

    const std::string tail = "/PIONEER/Artwork/00001/a5_m.jpg";
    std::int64_t linkA1 = 0, linkA2 = 0, linkA3 = 0, linkB = 0, linkPrefix = 0, inDatabase = 0, fileBacked = 0;
    {
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
        // Three links under A, in the spellings a player and a FAT label
        // can give it: the label compares without case.
        linkA1 = plant(handle, "image://fileart//media/STICKA" + tail, true);
        linkA2 = plant(handle, "image://fileart//media/sticka/PIONEER/Artwork/00002/b7_m.jpg", true);
        linkA3 = plant(handle, "image://fileart//media/StickA/PIONEER/Artwork/00003/\xC3\xA9t\xC3\xA9.jpg", false);
        // One under another label, and one whose label only starts with A.
        linkB = plant(handle, "image://fileart//media/OTHERB" + tail, true);
        linkPrefix = plant(handle, "image://fileart//media/STICKAB" + tail, true);
        // An image kept in the row, under a hex text hash, and a row
        // naming a file by its 20-byte hash.
        inDatabase = plant(handle, "af2f6f87c56583adb67003735089017e2eb03572", false,
                           std::string("\xFF\xD8\xFF", 3) + "image://fileart//media/STICKA" + tail);
        fileBacked = plant(handle, std::string("image://fileart//media/STICKA/\x01\x02\x03\x04\x05", 34), true);
        exec(handle, "UPDATE AlbumArt SET hash = randomblob(20) WHERE id = " + std::to_string(fileBacked) + ";");
        sqlite3_close(handle);
    }
    const std::map<std::int64_t, Row> before = albumArt(db);
    const std::string tracksBefore = tracks(db);
    assert(before.size() > 1500 && "the fixture's own rows are there too");

    // 1. The count the page would show, read-only.
    {
        std::string error;
        assert(countImportedArtworkLinks(pathToUtf8(db), "STICKA", &error) == 3);
        assert(error.empty());
        assert(countImportedArtworkLinks(pathToUtf8(db), "sticka", &error) == 3 && "the label compares without case");
        assert(countImportedArtworkLinks(pathToUtf8(db), "OTHERB", &error) == 1);
        assert(countImportedArtworkLinks(pathToUtf8(db), "STICK", &error) == 1469);
        assert(countImportedArtworkLinks(pathToUtf8(db), "NOBODY", &error) == 0);
        assert(albumArt(db) == before && "counting writes nothing");
        std::cout << "case 1 (count finds the links to one label, without case) OK\n";
    }

    // 2. A to C rewrites exactly the three, byte for byte, each in the
    //    storage class it had.
    {
        std::string error;
        const int renamed = relabelImportedArtworkLinks(pathToUtf8(db), "StickA", "C", &error);
        if (renamed != 3) {
            std::cerr << "renamed " << renamed << " rows: " << error << "\n";
        }
        assert(renamed == 3);
        assert(error.empty());
        const std::map<std::int64_t, Row> after = albumArt(db);
        assert(after.size() == before.size());
        Row expected1 = before.at(linkA1);
        expected1.hash = "image://fileart//media/C" + tail;
        Row expected2 = before.at(linkA2);
        expected2.hash = "image://fileart//media/C/PIONEER/Artwork/00002/b7_m.jpg";
        Row expected3 = before.at(linkA3);
        expected3.hash = "image://fileart//media/C/PIONEER/Artwork/00003/\xC3\xA9t\xC3\xA9.jpg";
        assert(after.at(linkA1) == expected1);
        assert(after.at(linkA2) == expected2);
        assert(after.at(linkA3) == expected3);
        assert(after.at(linkA1).hashType == SQLITE_BLOB && "a blob link stays a blob");
        assert(after.at(linkA3).hashType == SQLITE_TEXT && "a text link stays text");
        for (const auto &[id, row] : before) {
            if (id == linkA1 || id == linkA2 || id == linkA3) {
                continue;
            }
            assert(after.at(id) == row && "every other row is byte-identical");
        }
        assert(after.at(linkB) == before.at(linkB));
        assert(after.at(linkPrefix) == before.at(linkPrefix));
        assert(after.at(inDatabase) == before.at(inDatabase));
        assert(after.at(fileBacked) == before.at(fileBacked));
        assert(tracks(db) == tracksBefore && "no track is touched");
        assert(countImportedArtworkLinks(pathToUtf8(db), "STICKA", &error) == 0);
        assert(countImportedArtworkLinks(pathToUtf8(db), "C", &error) == 3);
        std::cout << "case 2 (A to C renames exactly the three links, byte-exact elsewhere) OK\n";
    }

    // 3. Run again, nothing is left to do; a relabel to the same name
    //    leaves the rows alone.
    {
        std::string error;
        const std::map<std::int64_t, Row> settled = albumArt(db);
        assert(relabelImportedArtworkLinks(pathToUtf8(db), "STICKA", "C", &error) == 0);
        assert(relabelImportedArtworkLinks(pathToUtf8(db), "C", "C", &error) == 0);
        assert(albumArt(db) == settled);
        std::cout << "case 3 (a second run and a same-name run change nothing) OK\n";
    }

    // 4. Errors: a database that is not there is reported and never
    //    created, and labels that cannot be a mount name are refused.
    {
        std::string error;
        const fs::path missing = root / "nowhere" / "m.db";
        assert(relabelImportedArtworkLinks(pathToUtf8(missing), "STICKA", "C", &error) == -1);
        assert(!error.empty());
        assert(!fs::exists(missing));
        error.clear();
        assert(countImportedArtworkLinks(pathToUtf8(missing), "STICKA", &error) == -1);
        assert(!error.empty());
        assert(!fs::exists(missing));
        const std::map<std::int64_t, Row> settled = albumArt(db);
        for (const auto &[from, to] : {std::pair<std::string, std::string>{"", "C"}, {"OTHERB", ""}, {"OTHERB", "A/B"}}) {
            error.clear();
            assert(relabelImportedArtworkLinks(pathToUtf8(db), from, to, &error) == -1);
            assert(!error.empty());
        }
        assert(albumArt(db) == settled && "a refused relabel writes nothing");
        std::cout << "case 4 (missing database and impossible labels are errors) OK\n";
    }

    // 5. Label-proof: on a stick called C, the links to A, the stick the
    //    library was backed up from, whose image is here become stored
    //    covers; the ones whose image is gone are renamed to C; nothing
    //    else moves. Without room, nothing is copied and every link to A is
    //    renamed. The fixture's own library carries links to STICK, a third
    //    name that is neither: nothing says which picture they mean here
    //    (#641), so they stay, also the one whose number has a picture. A
    //    link to A whose number has a picture that is not A's stays too. On a stick with no name ("" for the label) the copy is made
    //    all the same and nothing is renamed: what could not be copied is
    //    left as it was and counted.
    struct ProofCase
    {
        const char *name;
        const char *label;
        bool room;
    };
    for (const ProofCase &c : {ProofCase{"proof", "C", true}, ProofCase{"noroom", "C", false},
                               ProofCase{"unnamed", "", true}, ProofCase{"unnamed-noroom", "", false}}) {
        const bool room = c.room;
        const bool named = c.label[0] != '\0';
        const fs::path stick = root / c.name / "C";
        fs::create_directories(stick);
        fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine",
                 stick / "Engine Library", fs::copy_options::recursive);
        const fs::path proofDb = stick / "Engine Library" / "Database2" / "m.db";
        std::int64_t withImage1 = 0, withImage2 = 0, without = 0, third = 0, notOurs = 0;
        int allLinks = 0;
        {
            sqlite3 *handle = nullptr;
            assert(sqlite3_open(pathToUtf8(proofDb).c_str(), &handle) == SQLITE_OK);
            withImage1 = plant(handle, "image://fileart//media/A/PIONEER/Artwork/00001/one.jpg", true);
            withImage2 = plant(handle, "image://fileart//media/a/PIONEER/Artwork/00001/two.jpg", true);
            // A third name: neither the stick the library was on last nor this one.
            third = plant(handle, "image://fileart//media/elsewhere/PIONEER/Artwork/00001/two.jpg", true);
            notOurs = plant(handle, "image://fileart//media/A/PIONEER/Artwork/00001/theirs.jpg", true);
            without = plant(handle, "image://fileart//media/A/PIONEER/Artwork/00001/gone.jpg", true);
            exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(withImage1) + " WHERE id = 1;");
            exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(withImage2) + " WHERE id = 2;");
            exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(without) + " WHERE id = 3;");
            exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(third) + " WHERE id = 4;");
            exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(notOurs) + " WHERE id = 5;");
            // Every track on a player's link, counted by SQL rather than
            // by the code under test: the five planted and the fixture's.
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(handle,
                                      "SELECT count(*) FROM Track t JOIN AlbumArt a ON a.id = t.albumArtId "
                                      "WHERE CAST(a.hash AS TEXT) LIKE 'image://fileart//media/%/%';",
                                      -1, &stmt, nullptr)
                   == SQLITE_OK);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            allLinks = sqlite3_column_int(stmt, 0);
            sqlite3_finalize(stmt);
            sqlite3_close(handle);
        }
        assert(allLinks > 5 && "the fixture's own links to STICK are among them");
        for (const char *name : {"one.jpg", "two.jpg", "theirs.jpg"}) {
            const fs::path image = stick / "PIONEER" / "Artwork" / "00001" / name;
            fs::create_directories(image.parent_path());
            std::ofstream(image, std::ios::binary) << "\xFF\xD8\xFF" << name;
        }
        const std::map<std::int64_t, Row> rowsBefore = albumArt(proofDb);
        const LinksSource source{"A", [](const std::string &picture, std::uint64_t size) {
                                     return size == 3 + 7
                                         && (picture == "PIONEER/Artwork/00001/one.jpg" || picture == "PIONEER/Artwork/00001/two.jpg");
                                 }};
        const LabelProofArtwork proof =
            makeArtworkLinksLabelProof(pathToUtf8(stick / "Engine Library"), source, c.label, room ? 0 : 80, room ? 0 : 64);
        if (!proof.error.empty()) {
            std::cerr << proof.error << "\n";
        }
        assert(proof.error.empty());
        assert(proof.linkedTracks == 4);
        assert(proof.otherSticks == allLinks - 4);
        assert(proof.otherPicture == 1);
        assert(proof.bytesNeeded == 2 * (3 + 7));
        assert(proof.noRoom == !room);
        assert(proof.copied == (room ? 2 : 0));
        assert(proof.renamed == (named ? 3 - proof.copied : 0));
        assert(proof.left == (named ? 0 : 3 - proof.copied));
        sqlite3 *handle = nullptr;
        assert(sqlite3_open_v2(pathToUtf8(proofDb).c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        const auto artOf = [&](int track) {
            sqlite3_stmt *stmt = nullptr;
            sqlite3_prepare_v2(handle, "SELECT albumArtId FROM Track WHERE id = ?;", -1, &stmt, nullptr);
            sqlite3_bind_int(stmt, 1, track);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            const std::int64_t id = sqlite3_column_int64(stmt, 0);
            sqlite3_finalize(stmt);
            return id;
        };
        const std::map<std::int64_t, Row> rowsAfter = albumArt(proofDb);
        std::string error;
        if (room) {
            for (const int track : {1, 2}) {
                const Row &row = rowsAfter.at(artOf(track));
                assert(row.hashType == SQLITE_BLOB && row.hash.size() == 20 && "a hash naming a file");
                bool fileThere = false;
                for (const auto &entry : fs::directory_iterator(stick / "Engine Library" / "Artwork")) {
                    fileThere = fileThere || entry.path().stem() == pathFromUtf8(artworkFileName(
                        std::span(reinterpret_cast<const std::uint8_t *>(row.hash.data()), row.hash.size())));
                }
                assert(fileThere && "the image is in Engine Library/Artwork");
            }
        } else {
            assert(artOf(1) == withImage1 && artOf(2) == withImage2);
            assert(!fs::exists(stick / "Engine Library" / "Artwork") || fs::is_empty(stick / "Engine Library" / "Artwork"));
        }
        assert(artOf(3) == without && artOf(4) == third && artOf(5) == notOurs);
        if (named) {
            assert(rowsAfter.at(without).hash == "image://fileart//media/C/PIONEER/Artwork/00001/gone.jpg");
            assert(countImportedArtworkLinks(pathToUtf8(proofDb), "A", &error) == 1 && "only the one with another picture here");
            if (!room) {
                assert(rowsAfter.at(withImage2).hash == "image://fileart//media/C/PIONEER/Artwork/00001/two.jpg");
            }
        } else {
            assert(rowsAfter.at(without) == rowsBefore.at(without) && "no name to rename it to: left as it was");
        }
        for (const auto &[id, row] : rowsBefore) {
            if (id == withImage1 || id == withImage2 || id == without) {
                continue;
            }
            assert(rowsAfter.at(id) == row && "every other row, the links to other sticks among them, is untouched");
        }
        sqlite3_close(handle);
    }
    std::cout << "case 5 (label-proof copies what it can, renames the rest of the source's links, leaves those of "
                 "other sticks, refuses to fill a full stick, and renames nothing on a stick without a name) OK\n";

    // 6. rekordbox's list has a picture for the first song and that does not
    //    read (#641): its link stays one. The second is not in the list at
    //    all, so nothing could prove its picture wrong: copied.
    {
        const fs::path stick = root / "unread-in-the-list" / "C";
        fs::create_directories(stick);
        fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine",
                 stick / "Engine Library", fs::copy_options::recursive);
        const fs::path db = stick / "Engine Library" / "Database2" / "m.db";
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
        for (const auto &[track, name] : {std::pair<std::string, std::string>{"1", "one"}, {"2", "two"}}) {
            const std::int64_t art = plant(handle, "image://fileart//media/A/PIONEER/Artwork/00001/" + name + ".jpg", true);
            exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(art) + ", path = '../Contents/" + name
                             + ".mp3' WHERE id = " + track + ";");
            const fs::path image = stick / "PIONEER" / "Artwork" / "00001" / (name + ".jpg");
            fs::create_directories(image.parent_path());
            std::ofstream(image, std::ios::binary) << "\xFF\xD8\xFF" << name;
        }
        sqlite3_close(handle);
        LinksSource source{"A", [](const std::string &, std::uint64_t) { return true; }};
        source.rekordboxPictures = [&] {
            RekordboxCovers covers;
            covers.unread.insert(artworkSourceKey(pathToUtf8(stick / "Contents" / "one.mp3")));
            return covers;
        };
        const LabelProofArtwork proof = makeArtworkLinksLabelProof(pathToUtf8(stick / "Engine Library"), source, "C", 0, 0);
        assert(proof.error.empty());
        assert(proof.linkedTracks == 2 && proof.copied == 1 && proof.renamed == 1 && proof.couldNotCompare == 1);
        std::string error;
        // The first song's link, and the row the second song left, which
        // the step keeps and renames with the rest. No link to A is left.
        assert(countImportedArtworkLinks(pathToUtf8(db), "C", &error) == 2);
        assert(countImportedArtworkLinks(pathToUtf8(db), "A", &error) == 0);
        const auto hashOf = [&](int track) {
            sqlite3 *read = nullptr;
            assert(sqlite3_open_v2(pathToUtf8(db).c_str(), &read, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(read, "SELECT albumArtId FROM Track WHERE id = ?;", -1, &stmt, nullptr) == SQLITE_OK);
            sqlite3_bind_int(stmt, 1, track);
            assert(sqlite3_step(stmt) == SQLITE_ROW);
            const std::int64_t art = sqlite3_column_int64(stmt, 0);
            sqlite3_finalize(stmt);
            sqlite3_close(read);
            return albumArt(db).at(art).hash;
        };
        assert(hashOf(1) == "image://fileart//media/C/PIONEER/Artwork/00001/one.jpg" && "a link still, by the new name");
        assert(hashOf(2).size() == 20 && "a copy of its own, named by its hash");
        std::cout << "case 6 (a picture that does not read in rekordbox's list: the link stays one) OK\n";
    }

    // 7. A backup made on Linux before #660 recorded "MY_STICK" for a stick
    //    whose links say "MY STICK": they are its own. Onto a stick of
    //    another name they are copied or renamed; back onto "MY STICK" they
    //    are right, and nothing is written. A third stick's link stays.
    for (const std::string label : {"NEW ONE", "MY STICK"}) {
        const bool own = label == "MY STICK";
        const fs::path stick = root / "space-in-the-name" / label;
        fs::create_directories(stick);
        fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine",
                 stick / "Engine Library", fs::copy_options::recursive);
        const fs::path db = stick / "Engine Library" / "Database2" / "m.db";
        const fs::path image = stick / "PIONEER" / "Artwork" / "00001" / "one.jpg";
        fs::create_directories(image.parent_path());
        std::ofstream(image, std::ios::binary) << "\xFF\xD8\xFFone";
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
        const std::int64_t here = plant(handle, "image://fileart//media/MY STICK/PIONEER/Artwork/00001/one.jpg", true);
        const std::int64_t gone = plant(handle, "image://fileart//media/MY STICK/PIONEER/Artwork/00001/gone.jpg", true);
        const std::int64_t third = plant(handle, "image://fileart//media/MYXSTICK/PIONEER/Artwork/00001/one.jpg", true);
        exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(here) + " WHERE id = 1;");
        exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(gone) + " WHERE id = 2;");
        exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(third) + " WHERE id = 3;");
        sqlite3_close(handle);
        const std::map<std::int64_t, Row> before = albumArt(db);
        const LinksSource source{"MY_STICK", [](const std::string &, std::uint64_t) { return true; }};
        const LabelProofArtwork proof = makeArtworkLinksLabelProof(pathToUtf8(stick / "Engine Library"), source, label, 0, 0);
        assert(proof.error.empty() && proof.namesThisStick == 0);
        const std::map<std::int64_t, Row> after = albumArt(db);
        if (own) {
            assert(proof.linkedTracks == 0 && proof.copied == 0 && proof.renamed == 0);
            assert(after == before);
        } else {
            assert(proof.linkedTracks == 2 && proof.copied == 1 && proof.renamed == 1);
            assert(after.at(gone).hash == "image://fileart//media/NEW ONE/PIONEER/Artwork/00001/gone.jpg");
            assert(after.at(third) == before.at(third));
        }
    }
    std::cout << "case 7 (a backup that has _ for the space in its stick's name) OK\n";

    // 8. The same backup, but a link says "MY_STICK" itself: that is the
    //    stick's real name, and the links to "MY STICK" are another stick's.
    //    They stay as they are, and are counted.
    for (const std::string label : {"NEW ONE", "MY STICK"}) {
        const fs::path stick = root / "underscore-in-the-name" / label;
        fs::create_directories(stick);
        fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine",
                 stick / "Engine Library", fs::copy_options::recursive);
        const fs::path db = stick / "Engine Library" / "Database2" / "m.db";
        sqlite3 *handle = nullptr;
        assert(sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK);
        const std::int64_t own = plant(handle, "image://fileart//media/MY_STICK/PIONEER/Artwork/00001/gone.jpg", true);
        const std::int64_t others = plant(handle, "image://fileart//media/MY STICK/PIONEER/Artwork/00001/gone.jpg", true);
        // The fixture's own links name a third stick, and would be counted.
        exec(handle, "UPDATE Track SET albumArtId = NULL;");
        exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(own) + " WHERE id = 1;");
        exec(handle, "UPDATE Track SET albumArtId = " + std::to_string(others) + " WHERE id = 2;");
        sqlite3_close(handle);
        const Row before = albumArt(db).at(others);
        const LinksSource source{"MY_STICK", [](const std::string &, std::uint64_t) { return true; }};
        const LabelProofArtwork proof = makeArtworkLinksLabelProof(pathToUtf8(stick / "Engine Library"), source, label, 0, 0);
        assert(proof.error.empty() && proof.linkedTracks == 1 && proof.renamed == 1);
        assert(proof.otherSticks == (label == "NEW ONE" ? 1 : 0));
        assert(proof.namesThisStick == (label == "MY STICK" ? 1 : 0));
        const std::map<std::int64_t, Row> after = albumArt(db);
        assert(after.at(own).hash == "image://fileart//media/" + label + "/PIONEER/Artwork/00001/gone.jpg");
        assert(after.at(others) == before);
    }
    std::cout << "case 8 (a stick really called MY_STICK keeps out the links to MY STICK) OK\n";

    std::cout << "All engine_artwork_relabel tests passed." << std::endl;
    return 0;
}
