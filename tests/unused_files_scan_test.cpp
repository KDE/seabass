// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The files no library on a stick uses (#385), listed and never touched:
// who says a file is used, what is kept when in doubt, and every case where
// nothing is offered.

#include <algorithm>
#include <chrono>
#include <iterator>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "fixture_copy.hpp"
#include "infrastructure/cleanup/unused_files_scan.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure::cleanup;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

void put(const fs::path &file, const std::string &bytes = "x")
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

std::string utf16(const std::string &ascii)
{
    std::string out;
    for (const char c : ascii) {
        out += c;
        out += '\0';
    }
    return out;
}

std::set<std::string> names(const UnusedFilesScan &scan)
{
    std::set<std::string> out;
    for (const UnusedFile &file : scan.files) {
        out.insert(file.relativePath);
    }
    return out;
}

// A string of export.pdb overwritten, its text and all (#508): its header
// made a long string's with a length no row holds, so the row's text does
// not read, and the text itself garbled, so no scan of the bytes finds the
// path in it either. The text must be in the file once, as a whole short
// string. False when it is not.
bool garbleString(std::string &bytes, const std::string &text)
{
    const std::size_t at = bytes.find(text);
    if (at == std::string::npos || at == 0 || bytes.find(text, at + 1) != std::string::npos) {
        return false;
    }
    const auto header = static_cast<unsigned char>(bytes[at - 1]);
    if (header != (((text.size() + 1) * 2 + 1) & 0xff)) {
        return false;
    }
    bytes[at - 1] = '\x40';
    bytes[at] = '\x01';
    bytes[at + 1] = '\0';
    for (std::size_t i = at + 2; i < at + text.size(); ++i) {
        bytes[i] = 'x';
    }
    return true;
}

// The part of a path that starts at `folder`, as export.pdb writes it: a
// reader names a file with the system's own separators.
std::string partFrom(const std::string &path, const std::string &folder)
{
    const std::string written = seabass::pathToGenericUtf8(seabass::pathFromUtf8(path));
    const std::size_t from = written.rfind(folder);
    return from == std::string::npos ? std::string() : written.substr(from);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: unused_files_scan_test <anonymized_library fixture>\n";
        return 2;
    }
    const fs::path fixture = seabass::pathFromUtf8(argv[1]);
    const fs::path scratch = seabass::testing::scratchRoot() / "unused_files_scan";
    seabass::testing::sandboxSeabassHome(scratch / "home");
    const auto cancel = seabass::application::CancellationToken::none();
    const auto fresh = [&](const std::string &name) {
        const fs::path stick = scratch / name;
        fs::remove_all(stick);
        fs::create_directories(stick);
        std::error_code ec;
        seabass::testing::copyPioneerFixture(fixture / "rekordbox", stick / "PIONEER", ec);
        check(!ec, "the fixture copies");
        return stick;
    };
    const auto scanOf = [&](const fs::path &stick, std::vector<std::string> failed = {}, std::int64_t grace = 600) {
        return scanUnusedFiles(seabass::pathToUtf8(stick), failed, cancel, grace);
    };

    // The pristine fixture: whatever its libraries name is used. Nothing new
    // is planted, so what is listed is the baseline for every case below.
    const fs::path stick = fresh("main");
    const UnusedFilesScan base = scanOf(stick);
    check(base.usable, "a readable stick: " + base.refusal);
    check(base.consulted.size() == 2 && base.consulted[0] == "export.pdb" && base.consulted[1] == "exportLibrary.db",
          "both libraries are asked");
    const std::set<std::string> baseline = names(base);
    std::cout << "fixture baseline: " << baseline.size() << " unused of its analysis files\n";

    // Planted: the three files of one analysis nobody names, an extra
    // ANLZ0001 beside a referenced one is not planted (it would be a track's).
    const fs::path anlz = stick / "PIONEER" / "USBANLZ";
    for (const char *ext : {"DAT", "EXT", "2EX"}) {
        put(anlz / "P0ZZ" / "DEADBEEF" / (std::string("ANLZ0000.") + ext), "analysis");
    }
    put(stick / "PIONEER" / "Artwork" / "00099" / "a99.jpg", "art");
    put(stick / "PIONEER" / "Artwork" / "00099" / "a99_m.jpg", "art");
    put(stick / "PIONEER" / "rekordbox" / "export.pdb.tmp-seabass-write", "half a write");
    put(stick / "Seabass" / "backups" / "something", "ours");
    put(anlz / "P0ZZ" / "DEADBEEF" / "NOTES.txt", "not an analysis file");
    UnusedFilesScan planted = scanOf(stick);
    check(planted.usable, "still usable");
    const std::set<std::string> found = names(planted);
    const auto has = [&](const std::string &name) { return found.count(name) != 0; };
    check(has("PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.DAT") && has("PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.EXT")
              && has("PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.2EX"),
          "the three files of an analysis no row names");
    check(!has("PIONEER/USBANLZ/P0ZZ/DEADBEEF/NOTES.txt"), "a file that is not an analysis file is left alone");
    check(has("PIONEER/Artwork/00099/a99.jpg") && has("PIONEER/Artwork/00099/a99_m.jpg"),
          "an artwork image no row names, with its medium size");
    check(!has("PIONEER/rekordbox/export.pdb.tmp-seabass-write"), "a temp file of the last ten minutes may be a save in progress");
    check(!has("Seabass/backups/something"), "Seabass' own folder is never offered");
    check(planted.files.size() == baseline.size() + 5, "nothing else changed: " + std::to_string(planted.files.size()));
    std::uint64_t sum = 0;
    for (const UnusedFile &file : planted.files) {
        sum += file.bytes;
    }
    check(planted.bytes == sum, "the size is the files' sizes added");
    check(planted.files.size() >= 3, "the count");

    // A temporary file past the grace time.
    const UnusedFilesScan old = scanOf(stick, {}, 0);
    check(names(old).count("PIONEER/rekordbox/export.pdb.tmp-seabass-write") == 1, "an old temp file is offered");
    for (const UnusedFile &file : old.files) {
        if (file.relativePath.find("tmp-seabass-write") != std::string::npos) {
            check(file.kind == UnusedFileKind::WriteTemp, "it is a write temp");
        }
    }

    // A file only exportExt.pdb names stays, in ASCII or UTF-16.
    put(stick / "PIONEER" / "rekordbox" / "exportExt.pdb",
        "xx" + std::string("/PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.DAT") + utf16("/PIONEER/Artwork/00099/a99.jpg"));
    UnusedFilesScan kept = scanOf(stick);
    check(names(kept).count("PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.DAT") == 0, "exportExt.pdb names it (ASCII): kept, with its .EXT and .2EX");
    check(names(kept).count("PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.EXT") == 0 && names(kept).count("PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.2EX") == 0,
          "the siblings of a named .DAT are used with it");
    check(kept.consulted.size() == 3, "exportExt.pdb is asked too");
    check(names(kept).count("PIONEER/Artwork/00099/a99.jpg") == 0 && names(kept).count("PIONEER/Artwork/00099/a99_m.jpg") == 0,
          "exportExt.pdb names the artwork in UTF-16 right after a path: both sizes kept");
    check(kept.files.size() == baseline.size(), "back to the baseline");

    // An unreadable exportExt.pdb: nothing offered.
    {
        const fs::path emptied = fresh("emptyext");
        put(emptied / "PIONEER" / "rekordbox" / "exportExt.pdb", "");
        const UnusedFilesScan refused = scanOf(emptied);
        check(!refused.usable && !refused.refusal.empty() && refused.files.empty(), "an empty exportExt.pdb is not 'names nothing'");
    }
    // A library the caller could not read.
    {
        const UnusedFilesScan refused = scanOf(stick, {"Engine DJ"});
        check(!refused.usable && refused.files.empty() && refused.refusal.find("Engine DJ") != std::string::npos, "a library that could not be read: nothing offered, named");
    }
    // OneLibrary that cannot be opened.
    {
        const fs::path broken = fresh("brokenone");
        fs::remove(broken / "PIONEER" / "rekordbox" / "exportLibrary.db");
        put(broken / "PIONEER" / "rekordbox" / "exportLibrary.db", "this is not a database");
        const UnusedFilesScan refused = scanOf(broken);
        check(!refused.usable && refused.files.empty() && refused.refusal.find("exportLibrary.db") != std::string::npos,
              "a OneLibrary that cannot be read: nothing offered, said why: " + refused.refusal);
    }
    // export.pdb that names no analysis files while the stick holds them.
    {
        const fs::path nameless = fresh("nameless");
        put(nameless / "PIONEER" / "rekordbox" / "export.pdb", "a pdb that names nothing");
        fs::remove(nameless / "PIONEER" / "rekordbox" / "exportLibrary.db");
        const UnusedFilesScan refused = scanOf(nameless);
        check(!refused.usable && refused.files.empty(), "analysis files and no library naming any: nothing offered");
    }
    // No library at all.
    {
        const fs::path bare = scratch / "bare";
        fs::remove_all(bare);
        put(bare / "PIONEER" / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT");
        const UnusedFilesScan scan = scanOf(bare);
        check(scan.files.empty(), "no library on the stick: none of it is claimed unused");
    }
    // No PIONEER folder.
    {
        const fs::path empty = scratch / "empty";
        fs::remove_all(empty);
        fs::create_directories(empty);
        const UnusedFilesScan scan = scanOf(empty);
        check(scan.usable && scan.files.empty(), "a stick without PIONEER: nothing to list");
    }
    // Engine's m.db: a rekordbox import stores its covers there by their place under PIONEER.
    {
        const fs::path withEngine = fresh("engine");
        fs::copy(fixture / "engine", withEngine / "Engine Library", fs::copy_options::recursive);
        put(withEngine / "PIONEER" / "Artwork" / "00099" / "a99.jpg");
        put(withEngine / "PIONEER" / "Artwork" / "00099" / "a99_m.jpg");
        put(withEngine / "PIONEER" / "Artwork" / "00098" / "a98.jpg");
        put(withEngine / "PIONEER" / "rekordbox" / "exportExt.pdb", "/PIONEER/Artwork/00001/a1.jpg");  // some artwork is named
        const auto before = names(scanOf(withEngine));
        check(before.count("PIONEER/Artwork/00099/a99.jpg") == 1 && before.count("PIONEER/Artwork/00098/a98.jpg") == 1,
              "artwork nothing names is listed");
        sqlite3 *db = nullptr;
        const std::string mdb = seabass::pathToUtf8(withEngine / "Engine Library" / "Database2" / "m.db");
        check(sqlite3_open(mdb.c_str(), &db) == SQLITE_OK, "m.db opens");
        check(sqlite3_exec(db,
                           "CREATE TABLE PathsOfTheTest (p TEXT); INSERT INTO PathsOfTheTest VALUES "
                           "('image://fileart//media/MY STICK/PIONEER/Artwork/00099/a99.jpg')",
                           nullptr, nullptr, nullptr) == SQLITE_OK,
              "a string naming the cover is planted");
        // The same as a BLOB, as Seabass itself expects some image:// values to be stored.
        check(sqlite3_exec(db,
                           "CREATE TABLE BlobPathsOfTheTest (p); INSERT INTO BlobPathsOfTheTest VALUES "
                           "(CAST('image://fileart//media/MY STICK/PIONEER/Artwork/00098/a98.jpg' AS BLOB))",
                           nullptr, nullptr, nullptr) == SQLITE_OK,
              "a BLOB naming the other cover is planted");
        sqlite3_close(db);
        const UnusedFilesScan after = scanOf(withEngine);
        check(after.usable, "still usable: " + after.refusal);
        check(names(after).count("PIONEER/Artwork/00099/a99.jpg") == 0 && names(after).count("PIONEER/Artwork/00099/a99_m.jpg") == 0,
              "a cover only Engine's m.db names is used, with its other size");
        check(names(after).count("PIONEER/Artwork/00098/a98.jpg") == 0, "a cover Engine's m.db holds as a BLOB is used too");
        put(withEngine / "PIONEER" / "Artwork" / "00097" / "a97.jpg");
        check(names(scanOf(withEngine)).count("PIONEER/Artwork/00097/a97.jpg") == 1, "and one nobody names is not");
        check(std::find(after.consulted.begin(), after.consulted.end(), "m.db") != after.consulted.end(), "m.db is asked");
        // An m.db that cannot be read refuses.
        const fs::path broken = fresh("brokenengine");
        fs::create_directories(broken / "Engine Library" / "Database2");
        put(broken / "Engine Library" / "Database2" / "m.db", "this is not a database");
        const UnusedFilesScan refused = scanOf(broken);
        check(!refused.usable && refused.files.empty() && refused.refusal.find("m.db") != std::string::npos,
              "an m.db that cannot be read: nothing offered: " + refused.refusal);
    }
    // A truncated export.pdb: nothing offered, at any length.
    for (const int percent : {99, 90, 60}) {
        const fs::path cut = fresh("truncated");
        const fs::path pdb = cut / "PIONEER" / "rekordbox" / "export.pdb";
        std::string bytes;
        {
            std::ifstream in(pdb, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        fs::remove(pdb);
        put(pdb, bytes.substr(0, bytes.size() * static_cast<std::size_t>(percent) / 100));
        const UnusedFilesScan refused = scanOf(cut);
        check(!refused.usable && refused.files.empty(),
              "an export.pdb cut to " + std::to_string(percent) + "%: nothing offered: " + refused.refusal);
    }
    // A '%' in a live analysis path: the bytes and the parsed row disagree, and it refuses (the cross-check alone).
    {
        const fs::path patched = fresh("percent");
        const fs::path pdb = patched / "PIONEER" / "rekordbox" / "export.pdb";
        std::string bytes;
        {
            std::ifstream in(pdb, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        // Every one: the file also holds rows no track uses (stale pages), and a live one is among them.
        std::size_t patchedPaths = 0;
        for (std::size_t at = bytes.find("ANLZ0000.DAT"); at != std::string::npos; at = bytes.find("ANLZ0000.DAT", at + 1)) {
            bytes[at + 7] = '%';
            ++patchedPaths;
        }
        check(patchedPaths > 1000, "the fixture's export.pdb holds its analysis paths");
        {
            fs::remove(pdb);
            put(pdb, bytes);
            const UnusedFilesScan refused = scanOf(patched);
            check(!refused.usable && refused.files.empty(), "a '%' in a live analysis path: nothing offered: " + refused.refusal);
            check(refused.refusal.find("not whole") != std::string::npos, "it is the cross-check that refuses: " + refused.refusal);
        }
    }
    // #508: a track's analysis path, its text overwritten. The row reads
    // without it, so export.pdb names none of that track's files, and with
    // only export.pdb on the stick they would be offered: the scan refuses.
    // The same for a track whose artwork row does not read.
    for (const bool artwork : {false, true}) {
        const fs::path stick = fresh(artwork ? "garbled-artwork" : "garbled-analysis");
        fs::remove(stick / "PIONEER" / "rekordbox" / "exportLibrary.db");
        fs::remove(stick / "PIONEER" / "rekordbox" / "exportLibrary.db-wal");
        fs::remove(stick / "PIONEER" / "rekordbox" / "exportLibrary.db-shm");
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        std::string bytes;
        {
            std::ifstream in(pdb, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        std::string garbled;
        {
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(seabass::pathToUtf8(stick / "PIONEER"));
            for (const auto &track : reader.readAll()) {
                const std::string path = partFrom(artwork ? track.artworkPath : track.analysisFile, "/PIONEER/");
                if (!path.empty() && garbleString(bytes, path)) {
                    garbled = path;
                    break;
                }
            }
        }
        check(!garbled.empty(), "a live path spelled once in export.pdb");
        fs::remove(pdb);
        put(pdb, bytes);
        std::vector<std::string> files;
        if (artwork) {
            const std::string medium = garbled.substr(0, garbled.size() - 4) + "_m.jpg";
            for (const std::string &file : {garbled, medium}) {
                put(stick / file.substr(1), "art");
                files.push_back(file.substr(1));
            }
        } else {
            const std::string stem = garbled.substr(1, garbled.size() - 5);
            for (const char *ext : {".DAT", ".EXT"}) {
                if (fs::exists(stick / (stem + ext))) {
                    files.push_back(stem + ext);
                }
            }
            check(!files.empty(), "the track's analysis files are on the stick");
        }
        {
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(seabass::pathToUtf8(stick / "PIONEER"));
            reader.setTolerateDamagedEntries(true);
            bool marked = false;
            for (const auto &track : reader.readAll()) {
                marked = marked || (artwork ? track.artworkUnread : track.cuesDamaged && track.analysisFile.empty());
            }
            check(marked, "the reader marks the track");
            check(bytes.find(garbled.substr(9)) == std::string::npos, "the bytes no longer hold the path");
        }
        const UnusedFilesScan scan = scanOf(stick);
        const std::set<std::string> offered = names(scan);
        for (const std::string &file : files) {
            check(offered.count(file) == 0, "a file of the track whose row does not name it is not offered: " + file);
        }
        const std::string expected = artwork
            ? "A track's cover in export.pdb could not be read, because its entry is damaged, so which image "
              "it uses is unknown. Nothing is offered. Export your library from rekordbox again."
            : "A track's analysis path in export.pdb could not be read, because its entry is damaged, so "
              "which files it uses is unknown. Nothing is offered. Export your library from rekordbox again.";
        check(!scan.usable && scan.files.empty() && scan.refusal == expected,
              std::string(artwork ? "artwork" : "analysis") + " unread: refused, saying so: " + scan.refusal);
    }
    // #508, the review's N3: a track entry that does not read refuses, its
    // sentences not put in brackets after the parser's place for them.
    {
        const fs::path stick = fresh("track-left-out");
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        std::string bytes;
        {
            std::ifstream in(pdb, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        bool damaged = false;
        {
            seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(seabass::pathToUtf8(stick / "PIONEER"));
            for (const auto &track : reader.readAll()) {
                const std::string text = partFrom(track.filePath, "/Contents/");
                if (text.empty()) {
                    continue;
                }
                // Its header only (the fixture's length bytes count padding).
                const std::size_t at = bytes.find(text);
                if (at != std::string::npos && at > 0 && bytes.find(text, at + 1) == std::string::npos
                    && (static_cast<unsigned char>(bytes[at - 1]) & 1) == 1) {
                    bytes[at - 1] = '\x40';
                    bytes[at] = '\x01';
                    bytes[at + 1] = '\0';
                    damaged = true;
                    break;
                }
            }
        }
        check(damaged, "a track's file path spelled once in export.pdb");
        fs::remove(pdb);
        put(pdb, bytes);
        const UnusedFilesScan scan = scanOf(stick);
        check(!scan.usable && scan.files.empty()
                  && scan.refusal
                         == "Which files export.pdb names is unknown, so nothing is offered: 1 track in export.pdb "
                            "could not be read, because its entry is damaged. Export your library from rekordbox "
                            "again.",
              "a track entry that does not read: refused, said plainly: " + scan.refusal);
    }
    // Backslashes in a path a source writes.
    {
        const fs::path slashes = fresh("backslash");
        put(slashes / "PIONEER" / "rekordbox" / "exportExt.pdb", "\\PIONEER\\Artwork\\00077\\a77.jpg");
        put(slashes / "PIONEER" / "Artwork" / "00077" / "a77.jpg");
        put(slashes / "PIONEER" / "Artwork" / "00077" / "a77_m.jpg");
        const auto listed = names(scanOf(slashes));
        check(listed.count("PIONEER/Artwork/00077/a77.jpg") == 0 && listed.count("PIONEER/Artwork/00077/a77_m.jpg") == 0,
              "a path written with backslashes counts");
    }
    // Artwork: a row names a7.jpg, the a7_m.jpg beside it is used with it.
    {
        const fs::path withArt = fresh("art");
        put(withArt / "PIONEER" / "rekordbox" / "exportExt.pdb", "/PIONEER/Artwork/00001/a7.jpg");
        put(withArt / "PIONEER" / "Artwork" / "00001" / "a7.jpg");
        put(withArt / "PIONEER" / "Artwork" / "00001" / "a7_m.jpg");
        put(withArt / "PIONEER" / "Artwork" / "00001" / "a7_s.jpg");
        put(withArt / "PIONEER" / "Artwork" / "00001" / "a70.jpg");
        const auto listed = names(scanOf(withArt));
        check(listed.count("PIONEER/Artwork/00001/a7.jpg") == 0 && listed.count("PIONEER/Artwork/00001/a7_m.jpg") == 0,
              "a7 and a7_m are used");
        check(listed.count("PIONEER/Artwork/00001/a7_s.jpg") == 0, "any a7_<suffix> is used with a7");
        check(listed.count("PIONEER/Artwork/00001/a70.jpg") == 1, "a70 is not a7");
    }
    // A stick whose own path holds a PIONEER (labelled so, or under a folder of that name): the rows' paths are
    // read relative to the stick's root, so the scan is as usable as for any other, and finds the same files.
    {
        const fs::path labelled = fresh("PIONEER/stick");
        const UnusedFilesScan scan = scanOf(labelled);
        check(scan.usable, "a stick under a folder named PIONEER is read: " + scan.refusal);
        check(names(scan) == baseline, "and lists what any other stick with these libraries does");
    }
    // An analysis file no row names that holds cues a player saved for a
    // track still on the stick (#550): kept off the list while the track
    // is there, with a note; a leftover of a deleted track, or one without
    // cues, is listed like any other.
    {
        const fs::path withPlayer = fresh("player-cues");
        seabass::infrastructure::rekordbox::AnlzFile file = seabass::infrastructure::rekordbox::AnlzFile::readRaw(seabass::pathToUtf8(
            fixture.parent_path() / "player_anlz_stubs" / "P076" / "0001FF6E" / "ANLZ0000.DAT"));
        const std::string empty = file.toBytes();
        for (auto &section : file.sections) {
            if (section.fourcc == 0x50434F42 && seabass::infrastructure::rekordbox::readU32BE(section.rawBytes, 12)
                                                    == seabass::infrastructure::rekordbox::CueListTypeHot) {
                seabass::infrastructure::rekordbox::LegacyCueEntry entry;
                entry.hotCueNumber = 1;
                entry.timeMs = 4000;
                section.rawBytes = seabass::infrastructure::rekordbox::AnlzLegacyCueCodec::encodeCues(
                    {entry}, seabass::infrastructure::rekordbox::CueListTypeHot);
            }
        }
        const std::string cued = file.toBytes();
        const fs::path usbanlz = withPlayer / "PIONEER" / "USBANLZ";
        put(usbanlz / "P076" / "0001FF6E" / "ANLZ0000.DAT", cued);
        put(usbanlz / "P076" / "0001FF6E" / "ANLZ0001.DAT", empty);
        const std::string cuedName = "PIONEER/USBANLZ/P076/0001FF6E/ANLZ0000.DAT";
        const std::string emptyName = "PIONEER/USBANLZ/P076/0001FF6E/ANLZ0001.DAT";
        const UnusedFilesScan gone = scanOf(withPlayer);
        check(names(gone).count(cuedName) == 1, "its track not on the stick: a leftover, listed");
        put(withPlayer / "Contents" / "Seabass Test" / "Invented Artist" / "Stub One.mp3", "the track");
        const UnusedFilesScan there = scanOf(withPlayer);
        check(names(there).count(cuedName) == 0, "its track on the stick: the player's cues are not offered for removal");
        check(names(there).count(emptyName) == 1, "the same track's file without cues is listed");
        bool said = false;
        for (const std::string &note : there.notes) {
            said = said || note.find("cue points or a beat grid a player saved") != std::string::npos;
        }
        check(said, "and the scan says why one is not listed");
        // With an .EXT beside it, a whole set: offered whole, the .DAT too.
        put(usbanlz / "P076" / "0001FF6E" / "ANLZ0002.DAT", cued);
        put(usbanlz / "P076" / "0001FF6E" / "ANLZ0002.EXT", "the set's .EXT");
        // A grid set on the player and no cues: kept like cues.
        std::string griddedBytes;
        {
            seabass::infrastructure::rekordbox::AnlzFile gridded = seabass::infrastructure::rekordbox::AnlzFile::fromBytes(empty, "stub");
            for (auto &section : gridded.sections) {
                if (section.fourcc == 0x5051545A) {
                    std::string beat(16, '\0');
                    beat[1] = 1;
                    beat[2] = 0x2E;
                    beat[3] = static_cast<char>(0xE0);
                    beat[7] = 100;
                    section.rawBytes = section.rawBytes.substr(0, 20) + std::string("\0\0\0\1", 4) + beat;
                    section.rawBytes.replace(8, 4, std::string("\0\0\0\x28", 4));
                }
            }
            griddedBytes = gridded.toBytes();
        }
        put(usbanlz / "P076" / "0001FF6E" / "ANLZ0003.DAT", griddedBytes);
        const UnusedFilesScan more = scanOf(withPlayer);
        check(names(more).count("PIONEER/USBANLZ/P076/0001FF6E/ANLZ0002.DAT") == 1
                  && names(more).count("PIONEER/USBANLZ/P076/0001FF6E/ANLZ0002.EXT") == 1,
              "a .DAT with cues and an .EXT beside it is a set: offered whole");
        check(names(more).count("PIONEER/USBANLZ/P076/0001FF6E/ANLZ0003.DAT") == 0, "a player's grid is kept like its cues");
        check(names(more).count(cuedName) == 0, "and the cues still");
        // A PPTH that names no path this system takes is no reason to stop.
        {
            seabass::infrastructure::rekordbox::AnlzFile odd = seabass::infrastructure::rekordbox::AnlzFile::fromBytes(cued, "stub");
            for (auto &section : odd.sections) {
                if (section.fourcc == 0x50505448) {
                    // "/x" with a lone high surrogate after it.
                    section.rawBytes = std::string("PPTH") + std::string("\0\0\0\x10\0\0\0\x18\0\0\0\x08", 12)
                                       + std::string("\0/\0x\xD8\x3C\0\0", 8);
                }
            }
            put(usbanlz / "P076" / "0001FF6E" / "ANLZ0004.DAT", odd.toBytes());
            const UnusedFilesScan scan = scanOf(withPlayer);
            check(scan.usable && names(scan).count("PIONEER/USBANLZ/P076/0001FF6E/ANLZ0004.DAT") == 0,
                  "a damaged PPTH on a file with cues: whose it is cannot be told, so it is kept, and the scan goes on");
        }
    }
    // The stems.
    check(referenceStem("/PIONEER/USBANLZ/P039/000237A3/ANLZ0000.DAT") == "/pioneer/usbanlz/p039/000237a3/anlz0000", "a stem");
    check(referenceStem("PIONEER\\Artwork\\00001\\a7.jpg") == "/pioneer/artwork/00001/a7", "another spelling");
    check(referencedStemsInBytes("zz/PIONEER/USBANLZ/P1/0000/ANLZ0000.DATjunk").front() == "/pioneer/usbanlz/p1/0000/anlz0000",
          "a name glued to what follows it is cut at its extension");

    if (failures != 0) {
        return 1;
    }
    std::cout << "unused_files_scan_test: ok\n";
    return 0;
}
