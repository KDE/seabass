// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// PdbRowWriter::setTrackGenre() (#370): a genres row reused only by its
// exact spelling, a new one with the next id, none as id 0, the old row
// left where nothing names it, a full genres page followed by a new one,
// and the writer with its row index giving the bytes of the one without.
// Every file read back by the reader Browse reads with. Fixtures only,
// copied first.
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure::rekordbox;
using Pdb = rekordbox_pdb_t;

namespace
{

std::string readFile(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

struct Parsed
{
    std::map<std::uint32_t, std::string> genres;   // present genres rows, id to name
    std::map<std::uint32_t, std::uint32_t> genreOf;  // track id to genre_id
};

Parsed parse(const std::string &bytes)
{
    Parsed out;
    std::istringstream in(bytes);
    kaitai::kstream ks(&in);
    Pdb pdb(false, &ks);
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_GENRES && table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    if (auto *g = dynamic_cast<Pdb::genre_row_t *>(row->body())) {
                        assert(out.genres.emplace(g->id(), sqlText(g->name())).second && "one row per genre id");
                    } else if (auto *t = dynamic_cast<Pdb::track_row_t *>(row->body())) {
                        out.genreOf[t->id()] = t->genre_id();
                    }
                }
            }
        });
    }
    return out;
}

std::uint32_t highest(const std::map<std::uint32_t, std::string> &genres)
{
    return genres.empty() ? 0 : genres.rbegin()->first;
}

// The genre every track reads with, by title.
std::map<std::string, std::string> genresRead(const fs::path &stick)
{
    KaitaiRekordboxReader reader(pathToUtf8(stick / "PIONEER"));
    std::map<std::string, std::string> byTitle;
    for (const auto &t : reader.readAll()) {
        byTitle[t.title] = t.genre;
        assert(!t.genreUnread && "every genre_id names a row");
    }
    return byTitle;
}

struct Stick
{
    fs::path root;
    fs::path pdb;
    std::map<std::string, std::uint32_t> ids;  // the added tracks by title
};

// The fixture's export.pdb with three tracks added: one of genre
// "Techno", one of "House", one of none.
Stick freshStick(const fs::path &fixture, const fs::path &scratch, const std::string &name)
{
    Stick s;
    s.root = scratch / name;
    s.pdb = s.root / "PIONEER" / "rekordbox" / "export.pdb";
    fs::create_directories(s.pdb.parent_path());
    fs::copy_file(fixture / "stick" / "PIONEER" / "rekordbox" / "export.pdb", s.pdb);
    PdbRowWriter w(pathToUtf8(s.pdb));
    for (const auto &[title, genre] : std::vector<std::pair<std::string, std::string>>{
             {"g-techno", "Techno"}, {"g-house", "House"}, {"g-none", ""}}) {
        PdbRowWriter::NewTrack t;
        t.pathOnStick = "/Contents/A/B/" + title + ".mp3";
        t.title = title;
        t.genre = genre;
        t.date = "2026-12-26";
        s.ids[title] = w.addTrack(t);
    }
    assert(w.commit());
    return s;
}

void reuseAndNew(const fs::path &fixture, const fs::path &scratch)
{
    const Stick s = freshStick(fixture, scratch, "reuse");
    const Parsed before = parse(readFile(s.pdb));
    std::uint32_t technoId = 0;
    for (const auto &[id, name] : before.genres) {
        if (name == "Techno") {
            technoId = id;
        }
    }
    assert(technoId != 0);
    assert(before.genreOf.at(s.ids.at("g-none")) == 0);
    {
        PdbRowWriter w(pathToUtf8(s.pdb));
        // The exact spelling: the row there is reused, none is added.
        assert(w.setTrackGenre(s.ids.at("g-none"), "Techno"));
        assert(w.commit());
    }
    Parsed after = parse(readFile(s.pdb));
    assert(after.genres == before.genres && "an exact spelling adds no row");
    assert(after.genreOf.at(s.ids.at("g-none")) == technoId);
    assert(genresRead(s.root).at("g-none") == "Techno");

    // Another case is another spelling: a new row, with the next id.
    const std::uint32_t next = highest(after.genres) + 1;
    {
        PdbRowWriter w(pathToUtf8(s.pdb));
        assert(w.setTrackGenre(s.ids.at("g-house"), "techno"));
        assert(w.commit());
    }
    after = parse(readFile(s.pdb));
    assert(after.genres.size() == before.genres.size() + 1);
    assert(after.genres.at(next) == "techno");
    assert(after.genreOf.at(s.ids.at("g-house")) == next);
    // "House" is named by no track now, and stays (orphaned rows are left).
    bool houseThere = false;
    for (const auto &[id, name] : after.genres) {
        houseThere = houseThere || name == "House";
    }
    assert(houseThere && "a genres row nothing names is left");

    // A name in UTF-8, and none: id 0, the genres rows untouched.
    const std::string utf8 = "D\xc3\xbcster T\xc3\xab" "chno \xe2\x80\x93 \xe9\x9f\xb3\xe6\xa5\xbd";
    {
        PdbRowWriter w(pathToUtf8(s.pdb));
        assert(w.setTrackGenre(s.ids.at("g-techno"), utf8));
        assert(w.setTrackGenre(s.ids.at("g-none"), ""));
        assert(w.commit());
    }
    after = parse(readFile(s.pdb));
    assert(after.genreOf.at(s.ids.at("g-none")) == 0 && "none is genre_id 0");
    const auto read = genresRead(s.root);
    assert(read.at("g-techno") == utf8);
    assert(read.at("g-none").empty());
    assert(read.at("g-house") == "techno");
    std::cout << "reuse, new row, none OK\n";
}

void refusals(const fs::path &fixture, const fs::path &scratch)
{
    const Stick s = freshStick(fixture, scratch, "refusals");
    const std::string bytes = readFile(s.pdb);
    PdbRowWriter w(pathToUtf8(s.pdb));
    assert(!w.setTrackGenre(999999, "Techno") && "no such track row");
    bool threw = false;
    try {
        (void)w.setTrackGenre(s.ids.at("g-none"), "Trailing ");
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw && "a genre ending in a blank is not storable");
    threw = false;
    try {
        (void)w.setTrackGenre(s.ids.at("g-none"), std::string("\xff\xfe", 2));
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw && "a genre that is not UTF-8 is not storable");
    assert(!w.commit() && "nothing was edited, so nothing is committed");
    assert(readFile(s.pdb) == bytes && "nothing refused was written");
    std::cout << "refusals OK\n";
}

// The same edits with and without the row index, many of them new rows
// with long names, so the genres table runs past its page: the files
// come out byte for byte the same, a new page is started, and every
// genre reads back.
void indexedEqualsUnindexedAndNewPage(const fs::path &fixture, const fs::path &scratch)
{
    std::map<bool, std::string> bytes;
    std::map<bool, Stick> sticks;
    constexpr int NewGenres = 60;
    const auto genreName = [](int i) { return "Genre " + std::to_string(i) + " " + std::string(180, 'g'); };
    for (const bool indexed : {true, false}) {
        Stick s = freshStick(fixture, scratch, indexed ? "indexed" : "unindexed");
        const std::size_t sizeBefore = fs::file_size(s.pdb);
        PdbRowWriter w(pathToUtf8(s.pdb));
        w.setIndexedForTesting(indexed);
        if (indexed) {
            w.buildIndexForTesting();
        }
        const auto check = [&](const std::string &what) {
            if (!indexed) {
                return;
            }
            const std::string mismatch = w.indexMismatchForTesting();
            if (!mismatch.empty()) {
                std::cerr << "after " << what << " the index differs from the buffer in: " << mismatch << "\n";
            }
            assert(mismatch.empty());
        };
        for (int i = 0; i < NewGenres; ++i) {
            const std::string title = i % 3 == 0 ? "g-techno" : (i % 3 == 1 ? "g-house" : "g-none");
            assert(w.setTrackGenre(s.ids.at(title), genreName(i)));
            check("new genre " + std::to_string(i));
        }
        assert(w.setTrackGenre(s.ids.at("g-techno"), "House"));
        check("an existing genre");
        assert(w.setTrackGenre(s.ids.at("g-house"), ""));
        check("none");
        assert(w.setTrackGenre(s.ids.at("g-none"), genreName(7)));
        check("a genre made in this session");
        assert(w.commit());
        assert(fs::file_size(s.pdb) > sizeBefore && "the genres table grew by a page");
        bytes[indexed] = readFile(s.pdb);
        sticks[indexed] = s;
    }
    assert(bytes[true] == bytes[false] && "with and without the index: the same bytes");
    const Parsed parsed = parse(bytes[true]);
    int made = 0;
    for (const auto &[id, name] : parsed.genres) {
        made += name.rfind("Genre ", 0) == 0 ? 1 : 0;
    }
    assert(made == NewGenres && "every new genre is one row");
    const auto read = genresRead(sticks[true].root);
    assert(read.at("g-techno") == "House");
    assert(read.at("g-house").empty());
    assert(read.at("g-none") == genreName(7));
    std::cout << "indexed equals unindexed, new page OK\n";
}


// Genres at the cap (#370 R2-N2): 255 UTF-16 units, odd, as long ASCII
// (a 263-byte row) and as UTF-16 (518 bytes), one after another until the
// genres pages have had to start new ones: each lands on the last page
// when it fits and on a new page when it does not, never refused for its
// size. With and without the index the same bytes, every name read back.
void atTheCapOnAFullPage(const fs::path &fixture, const fs::path &scratch)
{
    constexpr int Names = 24;
    const auto nameOf = [](int i) {
        const std::string digits = std::to_string(i);
        if (i % 2 == 0) {
            return digits + std::string(255 - digits.size(), 'g');
        }
        std::string wide = digits;
        for (std::size_t n = digits.size(); n < 255; ++n) {
            wide += "\xc3\xa9";  // é, one UTF-16 unit
        }
        return wide;
    };
    std::map<bool, std::string> bytes;
    for (const bool indexed : {true, false}) {
        Stick s = freshStick(fixture, scratch, indexed ? "cap-indexed" : "cap-unindexed");
        const std::size_t sizeBefore = fs::file_size(s.pdb);
        PdbRowWriter w(pathToUtf8(s.pdb));
        w.setIndexedForTesting(indexed);
        if (indexed) {
            w.buildIndexForTesting();
        }
        const char *titles[] = {"g-techno", "g-house", "g-none"};
        for (int i = 0; i < Names; ++i) {
            assert(w.setTrackGenre(s.ids.at(titles[i % 3]), nameOf(i)));
            if (indexed) {
                assert(w.indexMismatchForTesting().empty());
            }
        }
        assert(w.commit());
        // 12 rows of 264 and 12 of 520 bytes: more than two pages hold.
        assert(fs::file_size(s.pdb) >= sizeBefore + 2 * 4096 && "the genres pages started new ones");
        bytes[indexed] = readFile(s.pdb);
    }
    assert(bytes[true] == bytes[false] && "with and without the index: the same bytes");
    const Parsed parsed = parse(bytes[true]);
    std::set<std::string> names;
    for (const auto &[id, name] : parsed.genres) {
        names.insert(name);
    }
    for (int i = 0; i < Names; ++i) {
        assert(names.count(nameOf(i)) == 1 && "every genre at the cap is one row, read back as written");
    }
    std::cout << "genres at the cap start new pages OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: pdb_genre_write_test <fixture dir>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = seabass::testing::scratchRoot() / "pdb_genre_write_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    reuseAndNew(fixture, scratch);
    refusals(fixture, scratch);
    indexedEqualsUnindexedAndNewPage(fixture, scratch);
    atTheCapOnAFullPage(fixture, scratch);
    fs::remove_all(scratch);
    std::cout << "pdb_genre_write_test OK\n";
    return 0;
}
