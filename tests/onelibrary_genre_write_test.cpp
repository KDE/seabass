// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// OneLibraryCueWriter::writeGenreForPath() (#370): a genre row reused only
// by its exact spelling, a new one where there is none, none stored as
// NULL, the old row left where nothing names it, and every value read back
// by the reader Browse reads with. Fixtures only, copied first.
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using seabass::infrastructure::onelibrary::OneLibraryCueWriter;
using seabass::infrastructure::onelibrary::OneLibraryRowMissing;
using seabass::infrastructure::onelibrary::SqlCipherDb;
using seabass::infrastructure::onelibrary::SqlCipherLibrary;
using seabass::infrastructure::onelibrary::SqlCipherStatement;

namespace
{

void touch(const fs::path &path)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << "audio";
}

struct Db
{
    std::map<std::int64_t, std::string> genres;              // genre rows, id to name
    std::map<std::string, std::optional<std::int64_t>> genreOf;  // title to content.genre_id
};

Db readDb(const std::string &dbFile)
{
    Db out;
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, dbFile, /*readOnly=*/true);
    db.exec(infrastructure::onelibrary::oneLibraryKeyPragma(dbFile));
    SqlCipherStatement genres(db, "SELECT genre_id, name FROM genre");
    while (genres.step()) {
        out.genres[genres.columnInt64(0)] = genres.columnText(1);
    }
    SqlCipherStatement content(db, "SELECT title, genre_id FROM content WHERE title LIKE 'g-%'");
    while (content.step()) {
        out.genreOf[content.columnText(0)] =
            content.columnIsNull(1) ? std::nullopt : std::optional<std::int64_t>(content.columnInt64(1));
    }
    return out;
}

std::map<std::string, std::string> genresRead(const fs::path &stick)
{
    infrastructure::onelibrary::OneLibraryReader reader(pathToUtf8(stick / "PIONEER"), infrastructure::ReadFor::Writing);
    std::map<std::string, std::string> byTitle;
    for (const auto &t : reader.readAll()) {
        byTitle[t.title] = t.genre;
        assert(!t.genreUnread && "every genre_id names a row");
    }
    return byTitle;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: onelibrary_genre_write_test <fixture dir>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = seabass::testing::scratchRoot() / "onelibrary_genre_write_test";
    fs::remove_all(scratch);
    const fs::path stick = scratch / "stick";
    fs::create_directories(stick / "PIONEER" / "rekordbox");
    fs::copy_file(fixture / "stick" / "PIONEER" / "rekordbox" / "exportLibrary.db",
                  stick / "PIONEER" / "rekordbox" / "exportLibrary.db");
    const std::string dbFile = pathToUtf8(stick / "PIONEER" / "rekordbox" / "exportLibrary.db");
    std::map<std::string, std::string> files;
    {
        OneLibraryCueWriter w(pathToUtf8(stick / "PIONEER"));
        for (const auto &[title, genre] : std::map<std::string, std::string>{
                 {"g-techno", "Techno"}, {"g-house", "House"}, {"g-none", ""}}) {
            const fs::path f = stick / "Contents" / "A" / "B" / (title + ".flac");
            touch(f);
            files[title] = pathToUtf8(f);
            OneLibraryCueWriter::NewTrack t;
            t.filePath = files[title];
            t.title = title;
            t.genre = genre;
            t.date = "2026-12-26";
            (void)w.addTrack(t);
        }
    }
    const Db before = readDb(dbFile);
    std::int64_t technoId = 0;
    for (const auto &[id, name] : before.genres) {
        if (name == "Techno") {
            technoId = id;
        }
    }
    assert(technoId != 0);
    assert(!before.genreOf.at("g-none"));

    // 1. The exact spelling: the row there is reused, none is added.
    {
        OneLibraryCueWriter w(pathToUtf8(stick / "PIONEER"));
        w.writeGenreForPath(files.at("g-none"), "Techno");
    }
    Db after = readDb(dbFile);
    assert(after.genres == before.genres && "an exact spelling adds no row");
    assert(after.genreOf.at("g-none") == technoId);
    assert(genresRead(stick).at("g-none") == "Techno");
    std::cout << "reuse OK\n";

    // 2. Another case is another spelling: a new row. "House" is named by
    //    nothing after it, and stays.
    {
        OneLibraryCueWriter w(pathToUtf8(stick / "PIONEER"));
        w.writeGenreForPath(files.at("g-house"), "techno");
    }
    after = readDb(dbFile);
    assert(after.genres.size() == before.genres.size() + 1);
    const std::int64_t madeId = after.genres.rbegin()->first;
    assert(after.genres.at(madeId) == "techno" && madeId > technoId);
    assert(after.genreOf.at("g-house") == madeId);
    bool houseThere = false;
    for (const auto &[id, name] : after.genres) {
        houseThere = houseThere || name == "House";
    }
    assert(houseThere && "a genre row nothing names is left");
    std::cout << "new row OK\n";

    // 3. A name in UTF-8, and none as NULL.
    const std::string utf8 = "D\xc3\xbcster T\xc3\xab" "chno \xe2\x80\x93 \xe9\x9f\xb3\xe6\xa5\xbd";
    {
        OneLibraryCueWriter w(pathToUtf8(stick / "PIONEER"));
        w.writeGenreForPath(files.at("g-techno"), utf8);
        w.writeGenreForPath(files.at("g-none"), "");
    }
    after = readDb(dbFile);
    assert(!after.genreOf.at("g-none") && "none is NULL, as addTrack() stores it");
    const auto read = genresRead(stick);
    assert(read.at("g-techno") == utf8);
    assert(read.at("g-none").empty());
    assert(read.at("g-house") == "techno");
    std::cout << "utf-8 and none OK\n";

    // 4. Refusals write nothing.
    {
        const Db unchanged = readDb(dbFile);
        OneLibraryCueWriter w(pathToUtf8(stick / "PIONEER"));
        bool threw = false;
        try {
            w.writeGenreForPath(pathToUtf8(stick / "Contents" / "nobody.flac"), "Techno");
        } catch (const OneLibraryRowMissing &) {
            threw = true;
        }
        assert(threw && "no row lists the file");
        threw = false;
        try {
            w.writeGenreForPath(files.at("g-none"), "Trailing ");
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw && "a genre ending in a blank is not storable");
        const Db now = readDb(dbFile);
        assert(now.genres == unchanged.genres && now.genreOf == unchanged.genreOf);
    }
    std::cout << "refusals OK\n";

    fs::remove_all(scratch);
    std::cout << "onelibrary_genre_write_test OK\n";
    return 0;
}
