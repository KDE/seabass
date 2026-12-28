// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Track::myTags (#369), read from exportExt.pdb and from exportLibrary.db:
// three real exports, the cases made from them (mytag_fixture.hpp), and files
// that are damaged. A track whose tags did not all read says so and is never
// one without tags, and nothing that is wrong with the tags costs the rest of
// the library. Fixtures only, copied first.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/my_tags.hpp"
#include "domain/track.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/whole_file.hpp"
#include "mytag_fixture.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using domain::MyTags;
using seabass::testing::ExportExtFile;
using seabass::testing::execOnOneLibrary;
using seabass::testing::sqlShortString;
using seabass::testing::sqlUtf16String;

namespace
{

// tests/fixtures/mytags/README.md
constexpr std::uint32_t kEight = 2382471205;    // category 1, position 7, then 8
constexpr std::uint32_t kFifteen = 2226801761;  // category 1, position 8, then 7
constexpr std::uint32_t kNine = 1374247041;     // category 4, renamed in export3

using Ids = std::vector<std::uint32_t>;
using ByTrack = std::map<std::string, MyTags>;

fs::path fixtures;
fs::path scratch;

Ids idsOf(const MyTags &tags)
{
    Ids ids;
    for (const auto &tag : tags.tags) {
        ids.push_back(tag.id);
    }
    return ids;
}

// A stick of its own with that export.
fs::path stickWith(const std::string &name, int number = 1)
{
    const fs::path stick = scratch / name;
    fs::create_directories(stick);
    fs::copy(fixtures / "mytags" / ("export" + std::to_string(number)) / "PIONEER", stick / "PIONEER",
             fs::copy_options::recursive);
    return stick;
}

fs::path extOf(const fs::path &stick)
{
    return stick / "PIONEER" / "rekordbox" / "exportExt.pdb";
}

std::vector<domain::Track> rekordboxTracks(const fs::path &stick)
{
    return infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick / "PIONEER")).readTracks();
}

std::vector<domain::Track> oneLibraryTracks(const fs::path &stick)
{
    return infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick / "PIONEER"), infrastructure::ReadFor::Writing)
        .readTracks();
}

ByTrack tagsOf(const std::vector<domain::Track> &tracks)
{
    ByTrack tags;
    for (const auto &track : tracks) {
        tags[track.sourceId] = track.myTags;
    }
    return tags;
}

std::vector<domain::Track> collapsed(const fs::path &stick)
{
    std::vector<domain::Track> rows = rekordboxTracks(stick);
    const std::vector<domain::Track> plus = oneLibraryTracks(stick);
    rows.insert(rows.end(), plus.begin(), plus.end());
    return application::collapseCatalogRows(rows);
}

domain::Track fileOf(const std::vector<domain::Track> &files, const std::string &sourceId)
{
    const auto it = std::find_if(files.begin(), files.end(), [&](const domain::Track &t) { return t.sourceId == sourceId; });
    assert(it != files.end());
    return *it;
}

void exportsAsRekordboxWroteThem()
{
    const std::map<int, std::map<std::string, Ids>> expected = {
        {1, {{"1", {kEight, kNine}}, {"2", {kEight}}, {"3", {kFifteen}}}},
        // Track 3's tag was taken off: its row is there, not present.
        {2, {{"1", {kEight, kNine}}, {"2", {kEight}}, {"3", {}}}},
        {3, {{"1", {kEight, kNine}}, {"2", {kEight, kNine}}, {"3", {}}}},
    };
    for (const auto &[number, byTrack] : expected) {
        const fs::path stick = stickWith("export" + std::to_string(number), number);
        const ByTrack pdb = tagsOf(rekordboxTracks(stick));
        const ByTrack plus = tagsOf(oneLibraryTracks(stick));
        for (const ByTrack *read : {&pdb, &plus}) {
            assert(read->size() == 3);
            for (const auto &[track, ids] : byTrack) {
                const MyTags &tags = read->at(track);
                assert(tags.read() && idsOf(tags) == ids);
                assert(tags.none() == ids.empty());
                // The deleted rows of the page are not read as tags.
                assert(tags.vocabulary && tags.vocabulary->complete);
                assert(tags.vocabulary->categories.size() == 4 && tags.vocabulary->tags.size() == 27);
            }
            const MyTags &one = read->at("1");
            assert(one.tags[0].name == "Ta18x" && one.tags[0].category == "Ca01x" && one.tags[0].categoryId == 1);
            assert(one.tags[1].name == (number == 3 ? "Tag 009" : "Ta09x") && one.tags[1].category == "Ca04xxx");
            // The two that swapped places, in the vocabulary's own order.
            const auto &all = one.vocabulary->tags;
            const auto *eight = one.vocabulary->find(kEight);
            const auto *fifteen = one.vocabulary->find(kFifteen);
            assert(eight && fifteen && (eight - all.data() < fifteen - all.data()) == (number != 3));
        }
        // The two files hold the same vocabulary, in the same order.
        assert(pdb.at("1").vocabulary->tags == plus.at("1").vocabulary->tags);
        assert(pdb.at("1").vocabulary->categories == plus.at("1").vocabulary->categories);
        const auto files = collapsed(stick);
        assert(files.size() == 3);
        for (const auto &[track, ids] : byTrack) {
            assert(fileOf(files, track).myTags.read() && idsOf(fileOf(files, track).myTags) == ids);
        }
    }
    std::cout << "three exports OK\n";
}

// A library whose DJ never tagged a track: read, and none.
void untagged()
{
    const fs::path stick = scratch / "untagged";
    fs::create_directories(stick / "PIONEER" / "rekordbox");
    for (const char *file : {"export.pdb", "exportExt.pdb", "exportLibrary.db"}) {
        fs::copy_file(fixtures / "testshark_t73" / "stick" / "PIONEER" / "rekordbox" / file,
                      stick / "PIONEER" / "rekordbox" / file);
    }
    for (const ByTrack &read : {tagsOf(rekordboxTracks(stick)), tagsOf(oneLibraryTracks(stick))}) {
        assert(read.size() == 11);
        for (const auto &[track, tags] : read) {
            assert(tags.none() && tags.vocabulary->tags.size() == 24);
        }
    }
    std::cout << "untagged library OK\n";
}

void taggedInOneFileOnly()
{
    const fs::path stick = stickWith("one-file");
    execOnOneLibrary(pathToUtf8(stick), "DELETE FROM myTag_content WHERE content_id = 2");
    {
        ExportExtFile ext(extOf(stick));
        ext.clearPresent(ext.tagged(3));
        ext.save();
    }
    assert(tagsOf(oneLibraryTracks(stick)).at("2").none() && !tagsOf(rekordboxTracks(stick)).at("2").none());
    assert(tagsOf(rekordboxTracks(stick)).at("3").none() && "its presence bit is clear");
    const auto files = collapsed(stick);
    assert(fileOf(files, "1").myTags.read());
    for (const char *track : {"2", "3"}) {
        assert(fileOf(files, track).myTags.unread() && fileOf(files, track).myTags.tags.size() == 1);
    }
    std::cout << "tagged in one file only OK\n";
}

void names()
{
    const fs::path stick = stickWith("names");
    const std::string utf8 = "D\xc3\xbcster \xe9\x9f\xb3";  // the same name in exportLibrary.db
    {
        ExportExtFile ext(extOf(stick));
        ext.addTag(3000000001u, 1, 20, sqlUtf16String(u"Düster 音"));
        ext.addTag(3000000002u, 1, 21, sqlShortString("Warm; Up"));
        ext.addTag(3000000003u, 1, 22, sqlShortString("Twice"));
        ext.addTag(3000000004u, 2, 20, sqlShortString("Twice"));
        ext.tagTrack(1, 3000000001u);
        ext.tagTrack(1, 3000000002u);
        ext.tagTrack(2, 3000000003u);
        ext.tagTrack(3, 3000000004u);
        ext.save();
    }
    // Other ids than exportExt.pdb's, as an older export had them.
    execOnOneLibrary(pathToUtf8(stick), "INSERT INTO myTag VALUES (41, 20, '" + utf8 + "', 0, 1), (42, 21, 'Warm; Up', 0, 1), "
                                        "(43, 22, 'Twice', 0, 1), (44, 20, 'Twice', 0, 2)");
    // Track 3 has the "Twice" of the other category here.
    execOnOneLibrary(pathToUtf8(stick), "INSERT INTO myTag_content VALUES (41, 1), (42, 1), (43, 2), (43, 3)");

    const ByTrack pdb = tagsOf(rekordboxTracks(stick));
    const ByTrack plus = tagsOf(oneLibraryTracks(stick));
    for (const ByTrack *read : {&pdb, &plus}) {
        const MyTags &one = read->at("1");
        assert(one.read() && one.tags.size() == 4);
        assert(one.tags[1].name == utf8 && one.tags[2].name == "Warm; Up");
        assert(read->at("2").tags.back().name == "Twice" && read->at("2").tags.back().category == "Ca01x");
    }
    assert(pdb.at("3").tags.back().category == "Ca02xxxxxx");
    assert(domain::sameMyTags(pdb.at("1"), plus.at("1")) && "by name, the ids differ");
    assert(domain::sameMyTags(pdb.at("2"), plus.at("2")));
    assert(!domain::sameMyTags(pdb.at("3"), plus.at("3")) && "one name in two categories is two tags");
    std::cout << "names OK\n";
}

// Two rows of one file, each with its own tags: by id, never by path.
void twinPaths()
{
    const fs::path stick = stickWith("twins");
    const std::string twin = seabass::testing::copyOneLibraryRow(pathToUtf8(stick), "1");
    execOnOneLibrary(pathToUtf8(stick), "INSERT INTO myTag_content VALUES (" + std::to_string(kFifteen) + ", " + twin + ")");
    const ByTrack plus = tagsOf(oneLibraryTracks(stick));
    assert((idsOf(plus.at("1")) == Ids{kEight, kNine}) && idsOf(plus.at(twin)) == Ids{kFifteen});
    const auto files = collapsed(stick);
    assert(files.size() == 3);
    const domain::Track file = fileOf(files, "1");
    assert(file.catalogRows.size() == 3 && file.myTags.unread() && file.myTags.tags.size() == 3);
    std::cout << "twin paths OK\n";
}

void tagsOnASecondPage()
{
    const fs::path stick = stickWith("second-page");
    ExportExtFile ext(extOf(stick));
    ext.addPage(ExportExtFile::TagTracks);
    ext.tagTrack(3, kNine);
    ext.save();
    const ByTrack read = tagsOf(rekordboxTracks(stick));
    assert((idsOf(read.at("3")) == Ids{kFifteen, kNine}) && (idsOf(read.at("2")) == Ids{kEight}));
    std::cout << "second page OK\n";
}

void missingFile()
{
    const fs::path stick = stickWith("missing");
    fs::remove(extOf(stick));
    const auto tracks = rekordboxTracks(stick);
    assert(tracks.size() == 3);
    for (const auto &track : tracks) {
        assert(track.myTags.state == MyTags::State::NotCarried && !track.myTags.none());
    }
    // exportLibrary.db's stand alone then.
    assert((idsOf(fileOf(collapsed(stick), "1").myTags) == Ids{kEight, kNine}));
    assert(fileOf(collapsed(stick), "1").myTags.read());
    std::cout << "missing exportExt.pdb OK\n";
}

// exportExt.pdb with something wrong with it: every track still comes back,
// and `unread` are the ones whose tags did not all read. The others read as
// they were.
void damaged(const std::string &name, const std::function<void(ExportExtFile &)> &damage, const std::vector<std::string> &unread)
{
    const fs::path stick = stickWith("damaged-" + name);
    {
        ExportExtFile ext(extOf(stick));
        damage(ext);
        ext.save();
    }
    const auto tracks = rekordboxTracks(stick);
    assert(tracks.size() == 3);
    const std::map<std::string, Ids> whole = {{"1", {kEight, kNine}}, {"2", {kEight}}, {"3", {kFifteen}}};
    for (const auto &track : tracks) {
        assert(!track.title.empty() && !track.filePath.empty() && "the rest of the library reads");
        const bool expected = std::find(unread.begin(), unread.end(), track.sourceId) != unread.end();
        if (track.myTags.unread() != expected || track.myTags.read() == expected
            || (!expected && idsOf(track.myTags) != whole.at(track.sourceId))) {
            std::cerr << name << ": track " << track.sourceId << " reads wrong\n";
            assert(false);
        }
    }
    std::cout << "damaged, " << name << " OK\n";
}

void damagedFiles()
{
    const std::vector<std::string> all = {"1", "2", "3"};
    using File = ExportExtFile;
    for (const std::uint32_t type : {File::Tags, File::TagTracks}) {
        const std::string of = type == File::Tags ? "tags" : "tagged-tracks";
        damaged("page-cycle-" + of, [type](File &f) {
            f.put(f.lastPage(type) + File::NextPage, f.get(f.table(type) + 8));
            f.put(f.table(type) + 12, 17);
        }, all);
        // One that never comes back to the first page, which holds no rows.
        damaged("page-cycle-on-a-data-page-" + of, [type](File &f) {
            f.put(f.lastPage(type) + File::NextPage, f.get(f.table(type) + 12));
            f.put(f.table(type) + 12, 17);
        }, all);
        damaged("page-past-the-end-" + of, [type](File &f) { f.put(f.firstPage(type) + File::NextPage, 0x00ffffff); }, all);
        // 4096 times this number is the last page's place again, in 32 bits.
        damaged("page-number-coming-round-" + of, [type](File &f) {
            const std::uint32_t number = f.get(f.table(type) + 12) + (1u << 20);
            f.put(f.firstPage(type) + File::NextPage, number);
            f.put(f.table(type) + 12, number);
        }, all);
        damaged("page-of-another-table-" + of, [type](File &f) { f.put(f.lastPage(type) + 8, 6); }, all);
        damaged("page-without-rows-" + of, [type](File &f) { f.put(f.lastPage(type) + 27, 0x64, 1); }, all);
        damaged("more-rows-than-fit-" + of, [type](File &f) { f.put(f.lastPage(type) + 24, 0x1fff, 3); }, all);
        damaged("no-table-" + of, [type](File &f) { f.put(f.table(type), 99); }, all);
    }
    damaged("page-length-0", [](File &f) { f.put(4, 0); }, all);
    damaged("page-length-huge", [](File &f) { f.put(4, 0xffffffffu); }, all);
    damaged("no-tables", [](File &f) { f.put(8, 0); }, all);
    damaged("tables-without-end", [](File &f) { f.put(8, 0x7fffffff); }, all);
    damaged("cut-short", [](File &f) { f.bytes.resize(f.pageLength() * 9); }, all);
    damaged("empty", [](File &f) { f.bytes.clear(); }, all);

    // A row that says who has a tag, and cannot be read: nobody knows whose.
    damaged("link-row-outside-the-page", [](File &f) { f.put(f.tagged(2).offsetAt, 0xfff0, 2); }, all);
    damaged("link-row-in-the-index", [](File &f) { f.put(f.tagged(2).offsetAt, 4096 - 40 - 20, 2); }, all);
    damaged("link-row-of-another-shape", [](File &f) {
        const std::size_t row = f.tagged(2).row;
        f.put(row, 7);
        f.put(row + 4, 4711);
    }, all);

    // A tag's own row: only the tracks with that tag.
    damaged("tag-row-outside-the-page", [](File &f) { f.put(f.tag(kNine).offsetAt, 0xfff0, 2); }, {"1"});
    damaged("tag-name-outside-the-page", [](File &f) {
        f.put(f.tag(kFifteen).row, 0x0684, 2);
        f.put(f.tag(kFifteen).row + 30, 0xff00, 2);
    }, {"3"});
    damaged("tag-name-too-long", [](File &f) {
        const std::size_t name = f.tag(kFifteen).row + 31;
        f.put(name, 0x40, 1);
        f.put(name + 1, 0xffff, 2);
    }, {"3"});
    damaged("tag-name-too-long-utf16", [](File &f) {
        const std::size_t name = f.tag(kFifteen).row + 31;
        f.put(name, 0x90, 1);
        f.put(name + 1, 0xffff, 2);
    }, {"3"});
    // The same row first on its page, every good row behind it: the rows
    // before it in the index are gone ones.
    damaged("tag-name-too-long-first-on-the-page", [](File &f) {
        const File::Slot first = f.tag(1);
        const File::Slot fifteen = f.tag(kFifteen);
        const std::uint32_t firstRow = f.get(first.offsetAt, 2);
        f.put(first.offsetAt, f.get(fifteen.offsetAt, 2), 2);
        f.put(fifteen.offsetAt, firstRow, 2);
        const std::size_t name = f.tag(kFifteen).row + 31;
        f.put(name, 0x40, 1);
        f.put(name + 1, 0xffff, 2);
    }, {"3"});
    // Bytes that are UTF-8 where the format has ASCII: not guessed at.
    damaged("tag-name-of-other-bytes", [](File &f) { f.put(f.tag(kFifteen).row + 32, 0xbcc3, 2); }, {"3"});
    damaged("category-row-gone", [](File &f) { f.clearPresent(f.tag(4)); }, {"1"});
    damaged("tag-that-is-not-there", [](File &f) { f.tagTrack(2, 4711); }, {"2"});
    // A track export.pdb does not list: passed over.
    damaged("track-that-is-not-there", [](File &f) { f.tagTrack(4711, kEight); }, {});

    // The vocabulary says when a tag may be missing from it.
    const fs::path stick = stickWith("incomplete");
    ExportExtFile ext(extOf(stick));
    ext.put(ext.tag(kNine).offsetAt, 0xfff0, 2);
    ext.save();
    const ByTrack read = tagsOf(rekordboxTracks(stick));
    assert(!read.at("2").vocabulary->complete && read.at("2").vocabulary->tags.size() == 26);
}

// The file is there and its bytes do not come, or it is no file.
void fileThatDoesNotRead()
{
    const fs::path stick = stickWith("half-read");
    infrastructure::readStopsAtForTesting() = [](const std::string &path) -> std::optional<std::size_t> {
        if (path.find("exportExt.pdb") != std::string::npos) {
            return 50000;
        }
        return std::nullopt;
    };
    const ByTrack half = tagsOf(rekordboxTracks(stick));
    infrastructure::readStopsAtForTesting() = nullptr;
    fs::remove(extOf(stick));
    fs::create_directory(extOf(stick));
    const ByTrack folder = tagsOf(rekordboxTracks(stick));
    for (const ByTrack *read : {&half, &folder}) {
        assert(read->size() == 3);
        for (const auto &[track, tags] : *read) {
            assert(tags.unread() && tags.tags.empty());
        }
    }
    // Unread in one file: the other's do not speak for the track.
    assert(fileOf(collapsed(stick), "1").myTags.unread());
    std::cout << "file that does not read OK\n";
}

void damagedOneLibrary()
{
    const auto after = [](const std::string &name, const std::vector<std::string> &statements) {
        const fs::path stick = stickWith("onelibrary-" + name);
        for (const std::string &sql : statements) {
            execOnOneLibrary(pathToUtf8(stick), sql);
        }
        const auto tracks = oneLibraryTracks(stick);
        assert(tracks.size() == 3 && !tracks[0].title.empty());
        return tagsOf(tracks);
    };
    for (const auto &[track, tags] : after("no-tables", {"DROP TABLE myTag", "DROP TABLE myTag_content"})) {
        assert(tags.state == MyTags::State::NotCarried);
    }
    for (const char *drop : {"DROP TABLE myTag", "DROP TABLE myTag_content", "ALTER TABLE myTag RENAME COLUMN name TO other"}) {
        for (const auto &[track, tags] : after("half-" + std::to_string(std::string(drop).size()), {drop})) {
            assert(tags.unread() && "one of the two tables cannot say");
        }
    }
    const ByTrack unknownTag = after("unknown-tag", {"INSERT INTO myTag_content VALUES (4711, 2)"});
    assert(unknownTag.at("2").unread() && (idsOf(unknownTag.at("2")) == Ids{kEight}) && unknownTag.at("1").read());
    const ByTrack noTag = after("no-tag", {"INSERT INTO myTag_content VALUES (NULL, 2)"});
    assert(noTag.at("2").unread() && noTag.at("3").read());
    const ByTrack unknownTrack = after("unknown-track", {"INSERT INTO myTag_content VALUES (" + std::to_string(kEight) + ", 4711)"});
    for (const auto &[track, tags] : unknownTrack) {
        assert(tags.read());
    }
    const ByTrack noCategory = after("no-category", {"DELETE FROM myTag WHERE myTag_id = 4"});
    assert(noCategory.at("1").unread() && noCategory.at("2").read() && !noCategory.at("2").vocabulary->complete);
    const ByTrack noName = after("no-name", {"UPDATE myTag SET name = NULL WHERE myTag_id = " + std::to_string(kFifteen)});
    assert(noName.at("3").unread() && noName.at("1").read());
    std::cout << "damaged exportLibrary.db OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: my_tag_readers_test <tests/fixtures>\n";
        return 2;
    }
    fixtures = pathFromUtf8(argv[1]);
    scratch = testing::scratchRoot() / "seabass_my_tag_readers_test";
    fs::remove_all(scratch);
    exportsAsRekordboxWroteThem();
    untagged();
    taggedInOneFileOnly();
    names();
    twinPaths();
    tagsOnASecondPage();
    missingFile();
    damagedFiles();
    fileThatDoesNotRead();
    damagedOneLibrary();
    fs::remove_all(scratch);
    return 0;
}
