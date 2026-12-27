// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Track::genre (#368), read from each of the three catalogs: the name a
// genre row gives, a name in UTF-8, and every spelling of "none" (id 0,
// NULL, an empty name, an empty text) as an empty string. Fixtures only,
// copied first.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "domain/engine_update_planning.hpp"
#include "domain/track.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using seabass::infrastructure::onelibrary::OneLibraryCueWriter;
using seabass::infrastructure::rekordbox::PdbRowWriter;

namespace
{

const std::string kUtf8Genre = "D\xc3\xbcster T\xc3\xab" "chno \xe2\x80\x93" "\xe9\x9f\xb3\xe6\xa5\xbd";

std::map<std::string, std::string> genresByTitle(const std::vector<domain::Track> &tracks)
{
    std::map<std::string, std::string> byTitle;
    for (const auto &t : tracks) {
        assert(byTitle.emplace(t.title, t.genre).second && "titles are unique here");
    }
    return byTitle;
}

void touch(const fs::path &path)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << "audio";
}

void pdbCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "pdb";
    fs::create_directories(stick / "PIONEER" / "rekordbox");
    fs::copy_file(fixture / "stick" / "PIONEER" / "rekordbox" / "export.pdb",
                  stick / "PIONEER" / "rekordbox" / "export.pdb");
    {
        PdbRowWriter writer(pathToUtf8(stick / "PIONEER" / "rekordbox" / "export.pdb"));
        const auto add = [&](const char *title, const std::string &genre) {
            PdbRowWriter::NewTrack t;
            t.pathOnStick = std::string("/Contents/A/B/") + title + ".mp3";
            t.title = title;
            t.genre = genre;
            t.date = "2026-12-25";
            (void)writer.addTrack(t);
        };
        add("g-techno", "Techno");
        add("g-utf8", kUtf8Genre);
        add("g-none", "");
        assert(writer.commit());
    }
    infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick / "PIONEER"));
    const auto tracks = reader.readAll();
    const auto g = genresByTitle(tracks);
    assert(tracks.size() == 14);
    assert(g.at("g-techno") == "Techno");
    assert(g.at("g-utf8") == kUtf8Genre);
    assert(g.at("g-none").empty() && "genre_id 0 is none");
    int fromFixture = 0;
    for (const auto &t : tracks) {
        if (t.title.rfind("g-", 0) != 0) {
            assert(t.genre.empty() && "the fixture's own rows name no genre");
            ++fromFixture;
        }
    }
    assert(fromFixture == 11);
    std::cout << "pdb genre OK\n";
}

void oneLibraryCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "onelibrary";
    fs::create_directories(stick / "PIONEER" / "rekordbox");
    fs::copy_file(fixture / "stick" / "PIONEER" / "rekordbox" / "exportLibrary.db",
                  stick / "PIONEER" / "rekordbox" / "exportLibrary.db");
    const std::string dbFile = pathToUtf8(stick / "PIONEER" / "rekordbox" / "exportLibrary.db");
    {
        OneLibraryCueWriter w(pathToUtf8(stick / "PIONEER"));
        const auto add = [&](const char *title, const std::string &genre) {
            const fs::path f = stick / "Contents" / "A" / "B" / (std::string(title) + ".flac");
            touch(f);
            OneLibraryCueWriter::NewTrack t;
            t.filePath = pathToUtf8(f);
            t.title = title;
            t.genre = genre;
            t.date = "2026-12-25";
            return w.addTrack(t);
        };
        add("g-techno", "Techno");
        add("g-utf8", kUtf8Genre);
        add("g-none", "");
        const auto emptyName = add("g-emptyname", "Placeholder");
        // A genre row with an empty name is none as well.
        infrastructure::onelibrary::SqlCipherLibrary lib;
        infrastructure::onelibrary::SqlCipherDb db(lib, dbFile, false);
        db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(dbFile));
        db.exec("UPDATE genre SET name = '' WHERE name = 'Placeholder'");
        (void)emptyName;
    }
    infrastructure::onelibrary::OneLibraryReader reader(pathToUtf8(stick / "PIONEER"),
                                                         infrastructure::ReadFor::Writing);
    const auto tracks = reader.readAll();
    const auto g = genresByTitle(tracks);
    assert(tracks.size() == 15);
    assert(g.at("g-techno") == "Techno");
    assert(g.at("g-utf8") == kUtf8Genre);
    assert(g.at("g-none").empty() && "a NULL genre_id is none");
    assert(g.at("g-emptyname").empty() && "a genre row with an empty name is none");
    int fromFixture = 0;
    for (const auto &t : tracks) {
        if (t.title.rfind("g-", 0) != 0) {
            assert(t.genre.empty());
            ++fromFixture;
        }
    }
    assert(fromFixture == 11);
    std::cout << "onelibrary genre OK\n";
}

void engineCase(const fs::path &scratch)
{
    const fs::path root = scratch / "engine" / "Engine Library";
    fs::create_directories(root.parent_path());
    {
        auto db = djinterop::engine::create_database(pathToUtf8(root));
        const auto add = [&](const char *title, std::optional<std::string> genre) {
            djinterop::track_snapshot s;
            s.title = title;
            s.relative_path = std::string("../Contents/") + title + ".mp3";
            s.genre = genre;
            db.create_track(s);
        };
        add("g-techno", "Techno");
        add("g-utf8", kUtf8Genre);
        add("g-null", std::nullopt);
        add("g-empty", std::string());
    }
    infrastructure::engine::LibdjinteropEngineReader reader(pathToUtf8(root));
    const auto tracks = reader.readAll();
    const auto g = genresByTitle(tracks);
    assert(tracks.size() == 4);
    assert(g.at("g-techno") == "Techno");
    assert(g.at("g-utf8") == kUtf8Genre);
    assert(g.at("g-null").empty());
    assert(g.at("g-empty").empty());
    std::cout << "engine genre OK\n";
}

}  // namespace

std::uint32_t u4At(const std::string &bytes, std::size_t at)
{
    return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at]))
        | static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + 1])) << 8
        | static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + 2])) << 16
        | static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + 3])) << 24;
}

// A track row whose genre_id names no genre row (#368): read as genreUnread
// with no genre, and Sync plans nothing on the strength of it. The row is
// edited by hand: subtype 0x24 at its start, genre_id at 60, id at 72.
void pdbDanglingCase(const fs::path &fixture, const fs::path &scratch)
{
    const fs::path stick = scratch / "pdb-dangling";
    const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
    fs::create_directories(pdb.parent_path());
    fs::copy_file(fixture / "stick" / "PIONEER" / "rekordbox" / "export.pdb", pdb);
    std::uint32_t id = 0;
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        PdbRowWriter::NewTrack t;
        t.pathOnStick = "/Contents/A/B/g-dangling.mp3";
        t.title = "g-dangling";
        t.genre = "Techno";
        t.date = "2026-12-25";
        id = writer.addTrack(t);
        assert(writer.commit());
    }
    std::string bytes;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    std::size_t row = std::string::npos;
    for (std::size_t at = 0; at + 76 <= bytes.size(); ++at) {
        if (bytes[at] == '\x24' && bytes[at + 1] == '\0' && u4At(bytes, at + 72) == id && u4At(bytes, at + 60) != 0) {
            assert(row == std::string::npos && "one row matches");
            row = at;
        }
    }
    assert(row != std::string::npos && "the new track's row");
    for (int i = 0; i < 4; ++i) {
        bytes[row + 60 + i] = i == 0 ? '\x0f' : i == 1 ? '\x27' : '\0';  // 9999: no such genre row
    }
    {
        std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
        out << bytes;
    }
    infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick / "PIONEER"));
    const auto tracks = reader.readAll();
    const auto it = std::find_if(tracks.begin(), tracks.end(), [](const auto &t) { return t.title == "g-dangling"; });
    assert(it != tracks.end());
    assert(it->genre.empty() && it->genreUnread && "a genre_id that names no genre row is unread, not none");
    for (const auto &t : tracks) {
        assert((t.title == "g-dangling") == t.genreUnread);
    }

    // Sync: Engine has a genre, the record had it on both sides. Read as
    // "rekordbox has none", that asks to clear Engine's; unread, nothing.
    domain::Track engine = *it;
    engine.format = "engine";
    engine.sourceId = "e1";
    engine.genre = "House";
    engine.genreUnread = false;
    domain::EngineUpdateInput in;
    in.rekordbox = {*it};
    in.engine = {engine};
    in.stickRelativeOf = [](const std::string &path) { return path; };
    in.pathKeyOf = [](const std::string &path) { return path; };
    in.genresRecorded = true;
    in.recordedGenres[{it->filePath, it->filePath}] = "House";
    in.baseline = domain::baselineFrom(in.rekordbox, {}, 1, in.stickRelativeOf, in.pathKeyOf);
    const auto proposal = domain::EngineUpdatePlanner::plan(in);
    for (const auto &m : proposal.metadataToEngine) {
        assert(m.field != domain::MetadataEdit::Field::Genre && "nothing ticked");
    }
    for (const auto &c : proposal.conflicts) {
        assert(c.header.key.rfind("genre", 0) != 0 && "nothing asked on an unread genre");
    }
    for (const auto &k : proposal.engineOwnKept) {
        assert(k.header.key.rfind("genre", 0) != 0);
    }
    std::cout << "pdb dangling genre_id: unread, and Sync plans nothing on it OK\n";
}

// One damaged row in a lookup table of export.pdb (#506): a long ASCII
// header whose length is shorter than the header itself, which the string
// reader refuses with std::length_error. The whole list used to stop at it
// and Browse showed a DJ nothing. Every track must still come back; the
// tracks naming the damaged row lose that one field, and a genre says so
// (genreUnread), where an empty one would read as "no genre".
enum class Lookup { Genre, Artist, Album, Key };

void pdbDamagedLookupCase(const fs::path &fixture, const fs::path &scratch, Lookup which, const char *label)
{
    const fs::path stick = scratch / (std::string("pdb-damaged-") + label);
    const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
    fs::create_directories(pdb.parent_path());
    fs::copy_file(fixture / "stick" / "PIONEER" / "rekordbox" / "export.pdb", pdb);
    const std::string broken = "Zzbroken";
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        const auto add = [&](const char *title, bool damaged) {
            PdbRowWriter::NewTrack t;
            t.pathOnStick = std::string("/Contents/A/B/") + title + ".mp3";
            t.title = title;
            t.date = "2026-12-25";
            t.artist = which == Lookup::Artist && damaged ? broken : "Fine Artist";
            t.album = which == Lookup::Album && damaged ? broken : "Fine Album";
            t.genre = which == Lookup::Genre && damaged ? broken : "Fine Genre";
            t.key = which == Lookup::Key && damaged ? broken : "Fm";
            (void)writer.addTrack(t);
        };
        add("d-whole-a", false);
        add("d-damaged", true);
        add("d-whole-b", false);
        assert(writer.commit());
    }
    std::string bytes;
    {
        std::ifstream in(pdb, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    const std::string named = std::string("\x13") + broken;  // short ASCII: (8 + 1) * 2 + 1
    const auto at = bytes.find(named);
    assert(at != std::string::npos && bytes.find(named, at + 1) == std::string::npos && "one row spells it");
    bytes[at] = '\x40';
    bytes[at + 1] = '\x01';
    bytes[at + 2] = '\0';
    {
        std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
        out << bytes;
    }
    infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick / "PIONEER"));
    const auto tracks = reader.readAll();
    assert(tracks.size() == 14 && "every track comes back, the damaged row stops nothing");
    int seen = 0;
    for (const auto &t : tracks) {
        if (t.title.rfind("d-", 0) != 0) {
            assert(!t.genreUnread && !t.namesUnread && "the fixture's own rows are whole");
            continue;
        }
        ++seen;
        const bool damaged = t.title == "d-damaged";
        assert((t.genreUnread) == (damaged && which == Lookup::Genre) && "only a genre says it was unreadable");
        assert((t.genre.empty()) == (damaged && which == Lookup::Genre));
        assert(t.namesUnread == (damaged && which != Lookup::Genre) && "an unread artist, album or key says so");
        assert(t.keyUnread == (damaged && which == Lookup::Key) && "only an unread key says the key is unread");
        assert((t.artist == "Fine Artist") == !(damaged && which == Lookup::Artist));
        assert((t.album == "Fine Album") == !(damaged && which == Lookup::Album));
        assert((t.key == "Fm") == !(damaged && which == Lookup::Key));
        if (!damaged) {
            assert(t.genre == "Fine Genre" && t.artist == "Fine Artist" && t.album == "Fine Album" && t.key == "Fm");
        }
    }
    assert(seen == 3);
    std::cout << "pdb damaged " << label << " row: the list still reads OK\n";

    // A save that adds a track reads every row of the table: it is refused
    // in words that say the damage was there before, and what to do. One
    // that changes a track's own row is written.
    if (which == Lookup::Genre) {
        return;
    }
    const auto whole = std::find_if(tracks.begin(), tracks.end(), [](const auto &t) { return t.title == "d-whole-a"; });
    assert(whole != tracks.end());
    std::string said;
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        PdbRowWriter::NewTrack t;
        t.pathOnStick = "/Contents/A/B/d-new.mp3";
        t.title = "d-new";
        t.date = "2026-12-27";
        t.artist = "Fine Artist";
        t.album = "Fine Album";
        t.key = "Fm";
        try {
            (void)writer.addTrack(t);
        } catch (const std::exception &e) {
            said = e.what();
        }
    }
    const std::string table = which == Lookup::Artist ? "artists" : which == Lookup::Album ? "albums" : "keys";
    if (said != "export.pdb was damaged before Seabass changed anything in it: a row of its " + table
                    + " table does not read, so Seabass cannot add to that table. Export your library from rekordbox again, "
                      "then make the change again") {
        std::cerr << "said: " << said << "\n";
        assert(false && "adding a track says the damage was there before");
    }
    // Where the file cannot be read again just then (pulled, a folder in its
    // place), nobody knows it came damaged: the read error keeps its words.
    for (const bool folderInPlace : {false, true}) {
        const fs::path aside = pdb.parent_path() / "export.pdb.aside";
        std::string unreadSaid;
        {
            PdbRowWriter writer(pathToUtf8(pdb));
            fs::rename(pdb, aside);
            if (folderInPlace) {
                fs::create_directory(pdb);
            }
            PdbRowWriter::NewTrack t;
            t.pathOnStick = "/Contents/A/B/d-new.mp3";
            t.title = "d-new";
            t.date = "2026-12-27";
            t.artist = "Fine Artist";
            t.album = "Fine Album";
            t.key = "Fm";
            try {
                (void)writer.addTrack(t);
            } catch (const std::exception &e) {
                unreadSaid = e.what();
            }
        }
        fs::remove(pdb);
        fs::rename(aside, pdb);
        if (unreadSaid.find("damaged before") != std::string::npos || unreadSaid.find(pathToUtf8(pdb)) == std::string::npos) {
            std::cerr << "said with the file unreadable: " << unreadSaid << "\n";
            assert(false && "a file that cannot be read again is not called damaged");
        }
    }
    {
        PdbRowWriter writer(pathToUtf8(pdb));
        assert(writer.setTrackRating(static_cast<uint32_t>(std::stoul(whole->sourceId)), 3));
        assert(writer.commit() && "a change to a track's own row is written");
    }
    std::cout << "pdb damaged " << label << " row: a save says what it can do OK\n";
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: genre_readers_test <tests/fixtures/testshark_t73>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "seabass_genre_readers_test";
    fs::remove_all(scratch);
    pdbCase(fixture, scratch);
    pdbDanglingCase(fixture, scratch);
    pdbDamagedLookupCase(fixture, scratch, Lookup::Genre, "genre");
    pdbDamagedLookupCase(fixture, scratch, Lookup::Artist, "artist");
    pdbDamagedLookupCase(fixture, scratch, Lookup::Album, "album");
    pdbDamagedLookupCase(fixture, scratch, Lookup::Key, "key");
    oneLibraryCase(fixture, scratch);
    engineCase(scratch);
    fs::remove_all(scratch);
    return 0;
}
