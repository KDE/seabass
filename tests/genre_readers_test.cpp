// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Track::genre (#368), read from each of the three catalogs: the name a
// genre row gives, a name in UTF-8, and every spelling of "none" (id 0,
// NULL, an empty name, an empty text) as an empty string. Fixtures only,
// copied first.
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>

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
    oneLibraryCase(fixture, scratch);
    engineCase(scratch);
    fs::remove_all(scratch);
    return 0;
}
