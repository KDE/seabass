// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The empty export.pdb and exportLibrary.db a stick without a library
// gets (#367), held against the ones rekordbox 7.2.18 wrote (the T73
// fixture), then used: read with our readers, and a track and a playlist
// written into them the way Track Import does.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "infrastructure/onelibrary/empty_export_library.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/empty_export_pdb.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::pathToUtf8;
using namespace seabass::infrastructure;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cout << "FAIL: " << what << "\n";
    }
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::uint32_t u32(const std::string &b, std::size_t at)
{
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        v |= static_cast<std::uint32_t>(static_cast<unsigned char>(b[at + i])) << (8 * i);
    }
    return v;
}

// Every row of `sql`, its columns joined, over a connection of its own.
std::vector<std::string> query(const fs::path &file, const std::string &sql, int columns)
{
    const onelibrary::SqlCipherLibrary lib;
    const std::string db = pathToUtf8(file);
    const onelibrary::SqlCipherDb connection(lib, db, true);
    connection.exec(onelibrary::oneLibraryKeyPragma(db));
    onelibrary::SqlCipherStatement statement(connection, sql);
    std::vector<std::string> rows;
    while (statement.step()) {
        std::string row;
        for (int c = 0; c < columns; ++c) {
            row += (c ? "|" : "") + (statement.columnIsNull(c) ? std::string("<null>") : statement.columnText(c));
        }
        rows.push_back(row);
    }
    return rows;
}

bool refuses(const std::function<void()> &what)
{
    try {
        what();
    } catch (const std::invalid_argument &) {
        return true;
    }
    return false;
}

void pdbIsRekordboxsOwn(const std::string &theirs)
{
    constexpr std::size_t L = 4096;
    const std::string ours = rekordbox::emptyExportPdb("2026-11-13");
    check(ours.size() == 41 * L, "pdb: 41 pages");
    check(u32(ours, 4) == L && u32(ours, 8) == 20, "pdb: page size and tables");

    // Page by page, every page the T73 export left as rekordbox starts it:
    // the tables with fixed rows, and those it never put a row in.
    int compared = 0;
    for (std::uint32_t table = 0; table < 20; ++table) {
        const std::size_t entry = 28 + 16 * table;
        const std::uint32_t index = u32(theirs, entry + 8);
        check(index == 2 * table + 1 && u32(ours, entry + 8) == index && u32(ours, entry) == table,
              "pdb: table " + std::to_string(table) + " starts where rekordbox starts it");
        const bool neverUsed = u32(theirs, entry + 12) == index;
        const bool fixedRows = table == 6 || (table >= 16 && table <= 18);
        if (!neverUsed && !fixedRows) {
            continue;
        }
        ++compared;
        for (const std::uint32_t page : {index, index + 1}) {
            check(ours.compare(page * L, L, theirs, page * L, L) == 0,
                  "pdb: page " + std::to_string(page) + " is rekordbox's, byte for byte");
        }
        check(ours.compare(entry, 16, theirs, entry, 16) == 0,
              "pdb: table " + std::to_string(table) + "'s line in the header is rekordbox's");
    }
    check(compared == 13, "pdb: 13 tables compared, not " + std::to_string(compared));

    // The history table's first row is still in their export: no tracks,
    // the date, the version.
    check(ours.compare(40 * L + 40, 40, theirs, 40 * L + 40, 40) == 0, "pdb: the export's own row is rekordbox's first one");

    check(refuses([] { (void)rekordbox::emptyExportPdb("13 November"); }), "pdb: a date that is none is refused");
}

void databaseIsRekordboxsOwn(const fs::path &ours, const fs::path &theirs)
{
    for (const auto &[sql, columns] : std::vector<std::pair<std::string, int>>{
             {"SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY rowid", 4},
             {"PRAGMA page_size", 1},
             {"PRAGMA encoding", 1},
             {"PRAGMA user_version", 1},
             {"PRAGMA application_id", 1},
             {"PRAGMA auto_vacuum", 1},
             {"PRAGMA journal_mode", 1},
             {"SELECT * FROM color ORDER BY 1", 2},
             {"SELECT * FROM menuItem ORDER BY 1", 3},
             {"SELECT * FROM category ORDER BY 1", 4},
             {"SELECT * FROM sort ORDER BY 1", 5},
             {"SELECT deviceName, dbVersion, createdDate, backGroundColorType FROM property", 4}}) {
        const auto a = query(ours, sql, columns);
        const auto b = query(theirs, sql, columns);
        check(!b.empty() && a == b, "database: the same as rekordbox's: " + sql);
    }
    check(query(ours, "SELECT numberOfContents, myTagMasterDBID FROM property", 2) == std::vector<std::string>{"0|0"},
          "database: no tracks, and nobody's rekordbox named");
    const std::set<std::string> filled = {"color", "menuItem", "category", "sort", "property"};
    int empty = 0;
    for (const std::string &table : query(ours, "SELECT name FROM sqlite_master WHERE type = 'table'", 1)) {
        const bool none = query(ours, "SELECT count(*) FROM \"" + table + "\"", 1) == std::vector<std::string>{"0"};
        check(none == !filled.count(table), "database: " + table + (none ? " is empty" : " has rows"));
        empty += none ? 1 : 0;
    }
    check(empty == 17, "database: 17 empty tables, not " + std::to_string(empty));
    check(query(ours, "PRAGMA integrity_check", 1) == std::vector<std::string>{"ok"}, "database: SQLite finds it whole");
}

// Forty tracks (more than a page), each with an artist and an album of its
// own, and a playlist of them all.
void takesTracks(const fs::path &stick)
{
    constexpr int Tracks = 40;
    const fs::path pioneer = stick / "PIONEER";
    const std::string pdb = pathToUtf8(pioneer / "rekordbox" / "export.pdb");
    check(rekordbox::KaitaiRekordboxReader(pathToUtf8(pioneer)).readTracks().empty(), "use: export.pdb reads as no tracks");
    check(onelibrary::OneLibraryReader(pathToUtf8(pioneer)).readTracks().empty(), "use: exportLibrary.db reads as no tracks");

    fs::create_directories(stick / "Contents" / "A");
    rekordbox::PdbRowWriter writer(pdb);
    onelibrary::OneLibraryCueWriter library(pathToUtf8(pioneer));
    std::vector<std::uint32_t> ids;
    for (int i = 1; i <= Tracks; ++i) {
        const std::string n = std::to_string(i);
        const fs::path file = stick / "Contents" / "A" / (n + ".flac");
        std::ofstream(file, std::ios::binary) << "x";
        rekordbox::PdbRowWriter::NewTrack row;
        row.pathOnStick = "/Contents/A/" + n + ".flac";
        row.title = "Title " + n;
        row.artist = "Artist " + n;
        row.album = "Album " + n;
        row.genre = "Techno";
        row.key = "Bm";
        row.bpm = 128.0;
        row.durationSeconds = 180;
        row.sampleRateHz = 44100;
        row.fileSizeBytes = 1;
        row.date = "2026-12-26";
        ids.push_back(writer.addTrack(row));
        onelibrary::OneLibraryCueWriter::NewTrack content;
        content.filePath = pathToUtf8(file);
        content.title = row.title;
        content.artist = row.artist;
        content.album = row.album;
        content.genre = row.genre;
        content.key = row.key;
        content.bpm = row.bpm;
        content.lengthSeconds = row.durationSeconds;
        content.sampleRateHz = row.sampleRateHz;
        content.fileSizeBytes = row.fileSizeBytes;
        content.date = row.date;
        check(library.addTrack(content) == i, "use: exportLibrary.db's track " + n + " gets id " + n);
    }
    check(ids.front() == 1 && ids.back() == Tracks, "use: export.pdb numbers its tracks from 1");
    const std::uint32_t list = writer.createPlaylist(0, "First", false);
    check(writer.appendPlaylistEntries(list, ids) == ids.size(), "use: the playlist takes every track");
    check(writer.commit(), "use: export.pdb is written");
    library.finishWriting();

    const auto tracks = rekordbox::KaitaiRekordboxReader(pathToUtf8(pioneer)).readTracks();
    const auto contents = onelibrary::OneLibraryReader(pathToUtf8(pioneer)).readTracks();
    check(tracks.size() == Tracks && contents.size() == Tracks, "use: both read back forty tracks");
    for (const auto &read : {tracks, contents}) {
        std::set<std::string> seen;
        for (const auto &t : read) {
            const std::string n = t.title.substr(t.title.find(' ') + 1);
            check(t.artist == "Artist " + n && t.album == "Album " + n && t.genre == "Techno" && t.key == "Bm",
                  "use: " + t.format + ": " + t.title + " reads back whole");
            seen.insert(n);
        }
        check(seen.size() == Tracks, "use: each once");
    }
    check(!tracks.empty() && tracks.front().playlists.size() == 1 && tracks.front().playlists.front().name == "First",
          "use: the playlist reads back");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: empty_export_test <tests/fixtures/testshark_t73>\n";
        return 2;
    }
    const fs::path theirs = seabass::pathFromUtf8(argv[1]) / "stick" / "PIONEER" / "rekordbox";
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_empty_export_test";
    fs::remove_all(scratch);
    const fs::path rekordboxFolder = scratch / "stick" / "PIONEER" / "rekordbox";
    fs::create_directories(rekordboxFolder);

    pdbIsRekordboxsOwn(bytesOf(theirs / "export.pdb"));

    // A copy: opening a database beside the fixtures may write there.
    fs::copy_file(theirs / "exportLibrary.db", scratch / "theirs.db");
    const fs::path db = rekordboxFolder / "exportLibrary.db";
    onelibrary::createEmptyExportLibrary(pathToUtf8(db), "2026-11-13");
    check(!fs::exists(rekordboxFolder / "exportLibrary.db-wal") && !fs::exists(rekordboxFolder / "exportLibrary.db-shm"),
          "database: one file, nothing beside it");
    databaseIsRekordboxsOwn(db, scratch / "theirs.db");
    check(refuses([&] { onelibrary::createEmptyExportLibrary(pathToUtf8(db), "2026-11-13"); }),
          "database: a file that is there is not written over");
    check(refuses([&] { onelibrary::createEmptyExportLibrary(pathToUtf8(scratch / "x.db"), "1' OR"); })
              && !fs::exists(scratch / "x.db"),
          "database: a date that is none is refused, nothing made");

    std::ofstream(rekordboxFolder / "export.pdb", std::ios::binary) << rekordbox::emptyExportPdb("2026-11-13");
    takesTracks(scratch / "stick");

    fs::remove_all(scratch);
    std::cout << (failures ? std::to_string(failures) + " failures\n" : std::string("empty_export_test: all passed\n"));
    return failures ? 1 : 0;
}
