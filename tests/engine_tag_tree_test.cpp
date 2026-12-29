// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// rekordbox's My Tags as marked playlists in Engine (#369,
// src/infrastructure/engine/engine_tag_tree.hpp), over copies of the
// anonymized fixture's Engine library: 33 playlists at the top, no folders.
// A playlist of the DJ's taken for a tag would be emptied or deleted by the
// next Sync, so every step also asks that theirs are as they were.
//
//  1. Which marks count: id, title and parent, down from the root; another
//     library uuid only with every mark in place.
//  2. The order of a tag's tracks.
//  3. The marks' file: round trip, none, and what is refused.
//  4. The tree beside a DJ's own "My Tags": other title, ";" as ",", every
//     chain walking, the entries under the tracks' own origin uuid.
//  5. It is in no listing, no membership and no "is it in a playlist".
//  6. Renames, a swap, a move, a category renamed: same rows, same tracks.
//  7. Deletes: a tag with a playlist of the DJ's inside stays and is theirs.
//  8. A tag the DJ renamed on the player is theirs, and is made again.
//  9. rekordbox gets a playlist "My Tags": the tree gives up the name.
// 10. A smart playlist filed under a tag keeps the tag's title and place, and
//     the tag stays the one it was renamed to.
// 11. Names with a "/", so that two playlists spell one path: renamed, moved.
// 12. The DJ's edits by a path never find one of the tags' playlists.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <sqlite3.h>

#include "domain/engine_tag_tree.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/engine/engine_tag_tree.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/engine_tag_marks.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using domain::EngineListRow;
using domain::EngineTagList;
using domain::EngineTagMarks;
using domain::EngineTagTreeEdits;
using domain::MyTagName;
using Role = EngineTagList::Role;
using Ids = std::vector<std::int64_t>;
using Titles = std::vector<std::string>;
namespace engine = seabass::infrastructure::engine;
namespace local = seabass::infrastructure::local;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}

using Rows = std::vector<std::vector<std::string>>;

Rows sql(const std::string &file, const std::string &statement)
{
    sqlite3 *db = nullptr;
    require(sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "open " + file);
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, statement.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        require(false, statement + ": " + sqlite3_errmsg(db));
    }
    Rows rows;
    int step = SQLITE_ROW;
    while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::vector<std::string> row;
        for (int c = 0; c < sqlite3_column_count(stmt); ++c) {
            const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(stmt, c));
            row.emplace_back(text ? text : "<null>");
        }
        rows.push_back(std::move(row));
    }
    require(step == SQLITE_DONE, statement + ": " + sqlite3_errmsg(db));
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return rows;
}

struct Stick
{
    fs::path root;
    std::string library;  // the "Engine Library" folder
    std::string db;
};

Stick makeStick(const fs::path &fixture, const std::string &name)
{
    Stick stick;
    stick.root = testing::scratchRoot() / "engine_tag_tree_test" / name;
    fs::remove_all(stick.root);
    fs::create_directories(stick.root);
    fs::copy(fixture / "engine", stick.root / "Engine Library", fs::copy_options::recursive);
    stick.library = pathToUtf8(stick.root / "Engine Library");
    stick.db = pathToUtf8(stick.root / "Engine Library" / "Database2" / "m.db");
    return stick;
}

// As a save does it: the marks read, the tree written, the marks written.
engine::EngineTagTreeWritten apply(const Stick &stick, const EngineTagTreeEdits &edits)
{
    EngineTagMarks marks = local::readEngineTagMarks(stick.root);
    const auto lists = engine::engineTagListsNow(marks, stick.library, &marks.libraryUuid);
    const auto written = engine::writeEngineTagTree(stick.library, lists, edits);
    marks.lists = written.lists;
    require(local::writeEngineTagMarks(stick.root, marks), "the marks are written");
    return written;
}

std::vector<EngineTagList> listsOf(const Stick &stick)
{
    return engine::engineTagLists(stick.library, stick.library).lists;
}

std::int64_t idOf(const Stick &stick, const MyTagName &tag)
{
    for (const EngineTagList &list : listsOf(stick)) {
        if (list.role == Role::Tag && list.tag == tag) {
            return list.id;
        }
    }
    require(false, "no playlist for the tag " + tag.name);
    return 0;
}

bool hasTag(const Stick &stick, const MyTagName &tag)
{
    const auto lists = listsOf(stick);
    return std::any_of(lists.begin(), lists.end(),
                       [&](const EngineTagList &list) { return list.role == Role::Tag && list.tag == tag; });
}

Titles titlesOf(const Stick &stick, const MyTagName &tag)
{
    return engine::enginePlaylistTitlesOfId(stick.library, idOf(stick, tag));
}

// Every playlist whose id is not in `except`, with its entries: what must not
// change. nextListId is left out, as the last playlist of a level points at
// one made after it.
Rows othersOf(const Stick &stick, const std::set<std::int64_t> &except = {})
{
    Rows rows;
    for (const auto &row : sql(stick.db, "SELECT id, title, parentListId, lastEditTime FROM Playlist ORDER BY id;")) {
        if (!except.contains(std::stoll(row[0]))) {
            rows.push_back(row);
        }
    }
    for (const auto &row : sql(stick.db, "SELECT listId, id, trackId, databaseUuid, nextEntityId FROM PlaylistEntity ORDER BY id;")) {
        if (!except.contains(std::stoll(row[0]))) {
            rows.push_back(row);
        }
    }
    return rows;
}

std::set<std::int64_t> tagIds(const Stick &stick)
{
    return engine::engineTagLists(stick.library, stick.library).ids();
}

// Every level's siblings and every list's entries walk as one chain.
void requireChains(const Stick &stick, const std::string &when)
{
    std::set<std::int64_t> parents{0};
    for (const auto &row : sql(stick.db, "SELECT DISTINCT parentListId FROM Playlist;")) {
        parents.insert(std::stoll(row[0]));
    }
    for (const std::int64_t parent : parents) {
        require(engine::engineChildrenInOrder(stick.library, parent).has_value(),
                when + ": the playlists under " + std::to_string(parent) + " walk");
    }
    for (const std::int64_t id : tagIds(stick)) {
        engine::engineTrackIdsInPlaylistById(stick.library, id);  // throws when it does not walk
    }
}

const MyTagName House{"Genre", "House"};
const MyTagName Techno{"Genre", "Techno"};
const MyTagName Drum{"Genre", "Drum;Bass"};
const MyTagName Peak{"Mood", "Peak"};

EngineTagTreeEdits wholeTree()
{
    EngineTagTreeEdits edits;
    edits.categories = {"Genre", "Mood", "Empty"};
    edits.tags = {House, Techno, Drum, Peak};
    return edits;
}

void whichMarksCount()
{
    const EngineTagMarks marks{"uuid",
                               {{Role::Root, 10, 0, "My Tags", {}},
                                {Role::Category, 11, 10, "Genre", {"Genre", ""}},
                                {Role::Tag, 12, 11, "House", House},
                                {Role::Tag, 13, 11, "Techno", Techno}}};
    const std::vector<EngineListRow> rows = {{1, 0, "Mine"}, {10, 0, "My Tags"}, {11, 10, "Genre"}, {12, 11, "House"}, {13, 11, "Techno"}};
    const auto count = [&](const std::string &uuid, std::vector<EngineListRow> now) {
        return domain::tagListsThatCount(marks, uuid, now).size();
    };
    require(count("uuid", rows) == 4, "1: all there");
    auto renamed = rows;
    renamed[3].title = "House 2";
    require(count("uuid", renamed) == 3, "1: one renamed is the DJ's");
    auto moved = rows;
    moved[4].parentId = 0;
    require(count("uuid", moved) == 3, "1: so is one moved out");
    auto category = rows;
    category[2].title = "Styles";
    require(count("uuid", category) == 1, "1: and all in a renamed folder");
    auto top = rows;
    top[1].title = "Tags";
    require(count("uuid", top) == 0, "1: and the whole tree with its top");
    require(count("other", rows) == 4, "1: a library with a new uuid is still this one");
    require(count("other", renamed) == 0, "1: another library is not, where one mark does not hold");

    const auto lists = domain::tagListsThatCount(marks, "uuid", rows);
    require(domain::tagListsToHide(lists, rows) == std::set<std::int64_t>{10, 11, 12, 13}, "1: none is listed");
    auto inside = rows;
    inside.push_back({20, 12, "Mine too"});
    require(domain::tagListsToHide(lists, inside) == std::set<std::int64_t>{13},
            "1: the way to a playlist of the DJ's stays in the listing");
}

void theOrderOfATag()
{
    const std::map<std::int64_t, std::int64_t> places = {{1, 10}, {2, 20}, {3, 30}, {4, 40}};
    require(domain::tagListOrder({}, {}, {3, 1, 9, 2}, places) == Ids{1, 2, 3, 9}, "2: by place, an unknown one last");
    require(domain::tagListOrder({4, 8, 1}, {}, {2}, places) == Ids{4, 8, 1, 2}, "2: the order there stays");
    require(domain::tagListOrder({8, 3}, {}, {1}, places) == Ids{8, 1, 3}, "2: before the first with a higher place");
    require(domain::tagListOrder({1, 2, 3}, {2}, {4, 1}, places) == Ids{1, 3, 4}, "2: out, and one there already once");
}

void theMarksFile()
{
    const fs::path root = testing::scratchRoot() / "engine_tag_tree_test" / "marks";
    fs::remove_all(root);
    fs::create_directories(root);
    require(local::readEngineTagMarks(root) == EngineTagMarks{}, "3: no file, no marks");
    const EngineTagMarks marks{"uu\tid", {{Role::Root, 1, 0, "My Tags", {}}, {Role::Tag, 7, 1, "a\\b,c", {"x\ny", "a\\b;c\r"}}}};
    require(local::writeEngineTagMarks(root, marks) && local::readEngineTagMarks(root) == marks, "3: round trip");
    const fs::path file = infrastructure::paths::stickEngineMyTags(root);
    const std::string head = "seabass-engine-my-tags\t1\tuuid\n";
    for (const std::string &text :
         {std::string(), std::string("something else\n"), std::string("seabass-engine-my-tags\t2\tuuid\n"),
          head + "r\t1\t0\tMy Tags\t\t", head + "r\tone\t0\tMy Tags\t\t\n", head + "q\t1\t0\tMy Tags\t\t\n",
          head + "r\t1\t0\tMy Tags\\x\t\t\n"}) {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
        bool refused = false;
        try {
            local::readEngineTagMarks(root);
        } catch (const local::EngineTagMarksError &) {
            refused = true;
        }
        require(refused, "3: refused, never no marks: " + text);
    }
    require(local::writeEngineTagMarks(root, {}) && !fs::exists(file), "3: no marks, no file");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_tag_tree_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    whichMarksCount();
    theOrderOfATag();
    theMarksFile();

    {
        const Stick stick = makeStick(fixture, "tree");
        const std::int64_t mine = engine::createEnginePlaylist(stick.library, {"My Tags", "Genre", "House"});
        engine::addToEnginePlaylistById(stick.library, mine, 1);
        const Rows before = othersOf(stick);
        const auto written = apply(stick, wholeTree());
        require(written.changed == 8 && listsOf(stick).size() == 8, "4: the top, three categories and four tags");
        require(titlesOf(stick, House) == Titles{"My Tags (rekordbox tags)", "Genre", "House"}, "4: beside the DJ's own");
        require(titlesOf(stick, Drum).back() == "Drum,Bass" && written.notes.size() == 2,
                "4: a name Engine cannot hold, and both said");
        require(othersOf(stick, tagIds(stick)) == before, "4: the DJ's playlists are as they were");
        requireChains(stick, "4");
        require(apply(stick, wholeTree()).changed == 0, "4: there already");

        // A track from another library: the player finds the entry by its origin.
        sql(stick.db, "UPDATE Track SET originDatabaseUuid = 'another-library' WHERE id = 3;");
        const std::map<std::int64_t, std::int64_t> places = {{1, 1}, {2, 2}, {3, 3}, {4, 4}};
        const auto changed = engine::writeEngineTagMembers(stick.library, listsOf(stick), {{House, 4}, {House, 1}, {Peak, 3}},
                                                           {{Techno, 1}, {{"Gone", "Tag"}, 1}}, places);
        require(changed == std::set<MyTagName>{House, Peak}, "4: the tags that changed");
        require(engine::writeEngineTagMembers(stick.library, listsOf(stick), {{House, 3}}, {}, places).size() == 1
                    && engine::engineTrackIdsInPlaylistById(stick.library, idOf(stick, House)) == Ids{1, 3, 4},
                "4: in rekordbox's order");
        require(sql(stick.db, "SELECT DISTINCT databaseUuid FROM PlaylistEntity WHERE trackId = 3 AND listId IN ("
                                  + std::to_string(idOf(stick, House)) + ", " + std::to_string(idOf(stick, Peak)) + ");")
                    == Rows{{"another-library"}},
                "4: under the track's origin");
        require(engine::writeEngineTagMembers(stick.library, listsOf(stick), {}, {{House, 3}}, {}).size() == 1
                    && engine::engineTrackIdsInPlaylistById(stick.library, idOf(stick, House)) == Ids{1, 4},
                "4: and out again");
        bool refused = false;
        try {
            engine::writeEngineTagMembers(stick.library, listsOf(stick), {{House, 2}, {{"No", "Tag"}, 1}}, {}, places);
        } catch (const std::runtime_error &) {
            refused = true;
        }
        require(refused && engine::engineTrackIdsInPlaylistById(stick.library, idOf(stick, House)) == Ids{1, 4},
                "4: a tag without a playlist is refused, nothing written");
        require(othersOf(stick, tagIds(stick)) == before, "4: still the DJ's playlists as they were");

        for (const auto &listing : {engine::listEnginePlaylists(stick.library),
                                    engine::listEnginePlaylistsInPlayerOrder(stick.library)}) {
            std::size_t tags = 0;
            for (const auto &info : listing) {
                tags += info.myTags ? 1 : 0;
                require(info.myTags == tagIds(stick).contains(info.id), "5: marked in the listing: " + info.path);
            }
            require(tags == 8, "5: all of the tree");
        }
        const auto memberships = engine::enginePlaylistMemberships(stick.library);
        for (const auto &[track, lists] : memberships) {
            for (const auto &list : lists) {
                require(list.titles.front() != "My Tags (rekordbox tags)", "5: no track is in a tag's playlist");
            }
        }
        const auto &ofOne = memberships.at(1);
        require(std::any_of(ofOne.begin(), ofOne.end(), [](const auto &list) { return list.name == "My Tags/Genre/House"; }),
                "5: in the DJ's own it is");
        for (const auto &track : engine::LibdjinteropEngineReader(stick.library).readTracks()) {
            for (const auto &list : track.playlists) {
                require(list.titles.front() != "My Tags (rekordbox tags)", "5: nor by the whole read");
            }
        }

        // A track that only a tag holds is in no playlist, and can be deleted.
        const std::int64_t loose = std::stoll(
            sql(stick.db, "SELECT min(id) FROM Track WHERE id NOT IN (SELECT trackId FROM PlaylistEntity);")[0][0]);
        engine::writeEngineTagMembers(stick.library, listsOf(stick), {{Peak, loose}}, {}, {});
        const auto in = [&](const std::set<std::int64_t> &except) {
            const auto ids = engine::engineTracksInAnyPlaylist(stick.library, except);
            return std::find(ids.begin(), ids.end(), loose) != ids.end();
        };
        require(in({}) && !in(tagIds(stick)), "5: a tag is no playlist");
        refused = false;
        try {
            engine::removeEngineTracks(stick.library, {1}, tagIds(stick));
        } catch (const std::runtime_error &) {
            refused = true;
        }
        require(refused, "5: a track in the DJ's own playlist stays");
        require(engine::removeEngineTracks(stick.library, {loose}, tagIds(stick)) == 1, "5: the other goes");
        require(engine::engineTrackIdsInPlaylistById(stick.library, idOf(stick, Peak)) == Ids{3}, "5: and out of its tag");
        requireChains(stick, "5");
    }

    {
        const Stick stick = makeStick(fixture, "renames");
        const Rows before = othersOf(stick);
        apply(stick, wholeTree());
        require(titlesOf(stick, House).front() == "My Tags", "6: the plain name where it is free");
        engine::writeEngineTagMembers(stick.library, listsOf(stick), {{House, 1}, {Techno, 2}, {Drum, 3}}, {}, {});
        const std::int64_t house = idOf(stick, House);
        const std::int64_t techno = idOf(stick, Techno);
        const std::int64_t drum = idOf(stick, Drum);
        const std::int64_t peak = idOf(stick, Peak);

        // House and Techno swap, one gets a new name, one moves, and their
        // category is renamed.
        EngineTagTreeEdits edits;
        edits.renamedTags = {{Drum, {"Style", "Old House"}},
                             {House, {"Style", "Techno"}},
                             {Techno, {"Style", "House"}},
                             {Peak, {"Style", "Peak"}}};
        edits.renamedCategories = {{"Genre", "Style"}};
        apply(stick, edits);
        require(idOf(stick, {"Style", "Techno"}) == house && idOf(stick, {"Style", "House"}) == techno, "6: swapped");
        require(titlesOf(stick, {"Style", "Techno"}) == Titles{"My Tags", "Style", "Techno"}
                    && titlesOf(stick, {"Style", "House"}) == Titles{"My Tags", "Style", "House"},
                "6: with their titles, none in between left");
        require(idOf(stick, {"Style", "Old House"}) == drum && idOf(stick, {"Style", "Peak"}) == peak
                    && titlesOf(stick, {"Style", "Peak"}) == Titles{"My Tags", "Style", "Peak"},
                "6: renamed, and moved");
        require(engine::engineTrackIdsInPlaylistById(stick.library, house) == Ids{1}
                    && engine::engineTrackIdsInPlaylistById(stick.library, drum) == Ids{3},
                "6: the tracks went along");
        requireChains(stick, "6");

        bool refused = false;
        EngineTagTreeEdits twice;
        twice.renamedTags = {{{"Style", "Peak"}, {"Style", "House"}}};
        try {
            apply(stick, twice);
        } catch (const std::runtime_error &) {
            refused = true;
        }
        require(refused, "6: two playlists for one tag are refused");

        // 7.
        const std::int64_t mine = engine::createEnginePlaylist(stick.library, {"My Tags", "Style", "House", "Mine"});
        engine::addToEnginePlaylistById(stick.library, mine, 5);
        EngineTagTreeEdits deletes;
        deletes.deletedTags = {{"Style", "House"}, {"Style", "Peak"}};
        deletes.deletedCategories = {"Empty", "Mood", "Style"};
        const auto written = apply(stick, deletes);
        require(!hasTag(stick, {"Style", "House"}) && !hasTag(stick, {"Style", "Peak"}) && hasTag(stick, {"Style", "Techno"}),
                "7: both are no tags any more");
        require(engine::enginePlaylistTitlesOfId(stick.library, mine) == Titles{"My Tags", "Style", "House", "Mine"}
                    && engine::engineTrackIdsInPlaylistById(stick.library, techno) == Ids{2},
                "7: the one with a playlist of the DJ's in it stays, as it was");
        require(sql(stick.db, "SELECT count(*) FROM Playlist WHERE id = " + std::to_string(peak) + ";") == Rows{{"0"}},
                "7: the other is gone");
        require(written.changed == 3 && written.notes.size() == 2, "7: a tag and two empty categories, the rest said");
        requireChains(stick, "7");
        const auto listing = engine::listEnginePlaylists(stick.library);
        const auto shown = [&](std::int64_t id) {
            return std::any_of(listing.begin(), listing.end(), [&](const auto &info) { return info.id == id && !info.myTags; });
        };
        require(shown(mine) && shown(techno) && !shown(house), "7: and is listed, the way to it too");

        EngineTagTreeEdits rest;
        rest.deletedTags = {{"Style", "Techno"}, {"Style", "Old House"}};
        rest.deletedCategories = {"Style"};
        apply(stick, rest);
        const auto left = listsOf(stick);
        require(left.size() == 1 && left.front().role == Role::Root, "7: what holds the DJ's playlist is theirs, the top stays");
        std::set<std::int64_t> added{left.front().id, techno, mine};
        for (const auto &row : sql(stick.db, "SELECT id FROM Playlist WHERE title = 'Style';")) {
            added.insert(std::stoll(row[0]));
        }
        require(othersOf(stick, added) == before, "7: the DJ's playlists are as they were");
    }

    {
        const Stick stick = makeStick(fixture, "all gone");
        const Rows before = othersOf(stick);
        apply(stick, wholeTree());
        EngineTagTreeEdits edits;
        edits.deletedTags = {House, Techno, Drum, Peak};
        edits.deletedCategories = {"Genre", "Mood", "Empty"};
        apply(stick, edits);
        require(othersOf(stick) == before && !fs::exists(infrastructure::paths::stickEngineMyTags(stick.root)),
                "7: with the last tag the top goes too");
        requireChains(stick, "7");
    }

    {
        const Stick stick = makeStick(fixture, "on the player");
        apply(stick, wholeTree());
        const std::int64_t house = idOf(stick, House);
        engine::writeEngineTagMembers(stick.library, listsOf(stick), {{House, 1}}, {}, {});
        engine::renameEnginePlaylistById(stick.library, house, {"My Tags", "Genre", "Sunday"});
        require(!hasTag(stick, House) && listsOf(stick).size() == 7, "8: renamed there, it is the DJ's");
        const auto written = apply(stick, wholeTree());
        require(written.changed == 1 && idOf(stick, House) != house, "8: the tag gets a new one");
        require(engine::enginePlaylistTitlesOfId(stick.library, house).back() == "Sunday"
                    && engine::engineTrackIdsInPlaylistById(stick.library, house) == Ids{1},
                "8: theirs is as they left it");
        requireChains(stick, "8");

        // 9.
        EngineTagTreeEdits edits = wholeTree();
        edits.rekordboxTopTitles = {"My Tags", "My Tags (rekordbox tags)"};
        const std::int64_t before = idOf(stick, House);
        require(apply(stick, edits).changed == 1, "9: only its top is renamed");
        require(titlesOf(stick, House).front() == "My Tags (rekordbox tags 2)",
                "9: to a name rekordbox does not have: " + titlesOf(stick, House).front());
        require(idOf(stick, House) == before && apply(stick, edits).changed == 0, "9: the same playlists, once");
        requireChains(stick, "9");
    }

    {
        const Stick stick = makeStick(fixture, "smart");
        apply(stick, wholeTree());
        sql(stick.db, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                      "VALUES ('u', 'Smart', 'My Tags;Genre;House;', '', '', '');");
        EngineTagTreeEdits edits;
        edits.renamedTags = {{House, {"Genre", "Deep"}}};
        const auto written = apply(stick, edits);
        require(titlesOf(stick, {"Genre", "Deep"}).back() == "House" && written.changed == 0 && written.notes.size() == 1,
                "10: the renamed tag, under the old title");
        EngineTagTreeEdits deletes;
        deletes.deletedTags = {{"Genre", "Deep"}};
        apply(stick, deletes);
        require(!hasTag(stick, {"Genre", "Deep"})
                    && sql(stick.db, "SELECT count(*) FROM Playlist WHERE title = 'House';") == Rows{{"1"}},
                "10: deleted, it stays as the DJ's");
    }

    {
        // Moved in rekordbox, kept in its old category by the smart playlist;
        // then that category is renamed.
        const Stick stick = makeStick(fixture, "smart, moved");
        apply(stick, wholeTree());
        sql(stick.db, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                      "VALUES ('u', 'Smart', 'My Tags;Genre;House;', '', '', '');");
        const std::int64_t house = idOf(stick, House);
        EngineTagTreeEdits move;
        move.renamedTags = {{House, {"Mood", "House"}}};
        apply(stick, move);
        sql(stick.db, "DELETE FROM Smartlist;");
        EngineTagTreeEdits rename;
        rename.renamedCategories = {{"Genre", "Style"}};
        apply(stick, rename);
        require(idOf(stick, {"Mood", "House"}) == house && !hasTag(stick, {"Style", "House"})
                    && hasTag(stick, {"Style", "Techno"}),
                "10: it is the other category's tag still");

        sql(stick.db, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                      "VALUES ('u', 'Smart', 'My Tags;', '', '', '');");
        EngineTagTreeEdits edits;
        edits.categories = {"Style"};
        edits.rekordboxTopTitles = {"My Tags"};
        require(apply(stick, edits).topInTheWay == "My Tags", "10: a top that cannot give up its name is said");
    }

    {
        // 10b. A playlist to delete that got a track since the DJ was asked.
        const Stick stick = makeStick(fixture, "tracks since");
        EngineTagTreeEdits make;
        make.tags = {House};
        apply(stick, make);
        const std::int64_t track = engine::engineTrackPaths(stick.library).front().first;
        engine::writeEngineTagMembers(stick.library, listsOf(stick), {{House, track}}, {}, {});
        EngineTagTreeEdits edits;
        edits.deletedTags = {House};
        edits.tracksOfDeleted[House] = {};
        require(apply(stick, edits).keptWithNewTracks == std::vector<std::string>{"House"} && hasTag(stick, House),
                "10b: stays, as a tag's playlist still");
        edits.tracksOfDeleted[House] = {track, track + 1};
        require(apply(stick, edits).keptWithNewTracks.empty() && !hasTag(stick, House), "10b: goes with the tracks told of");
    }

    {
        // 11. Two that spell one path, by a "/" in their names.
        const Stick stick = makeStick(fixture, "slashes");
        engine::createEnginePlaylist(stick.library, {"My Tags/Genre/Deep"}, true);
        EngineTagTreeEdits edits;
        edits.categories = {"Genre", "Genre/House"};
        edits.tags = {{"Genre", "House/Deep"}, {"Genre/House", "Dub"}, {"Genre", "Dub"}};
        apply(stick, edits);
        EngineTagTreeEdits renames;
        renames.renamedTags = {{{"Genre/House", "Dub"}, {"Genre/House", "Deep"}}, {{"Genre", "Dub"}, {"Genre", "Deep"}}};
        apply(stick, renames);
        require(titlesOf(stick, {"Genre/House", "Deep"}) == Titles{"My Tags", "Genre/House", "Deep"}
                    && titlesOf(stick, {"Genre", "Deep"}) == Titles{"My Tags", "Genre", "Deep"},
                "11: renamed, each in its own category");
        EngineTagTreeEdits move;
        move.renamedTags = {{{"Genre", "House/Deep"}, {"Genre/House", "House/Deep"}}};
        move.renamedCategories = {{"Genre", "Genre/House/House"}};
        apply(stick, move);
        require(titlesOf(stick, {"Genre/House", "House/Deep"}) == Titles{"My Tags", "Genre/House", "House/Deep"}
                    && hasTag(stick, {"Genre/House/House", "Deep"}),
                "11: moved, and a category renamed to what others spell");
        requireChains(stick, "11");

        // 12. What an edit of the DJ's finds.
        const auto mine = engine::createEnginePlaylist(stick.library, {"My Tags", "Mine"}, true);
        const auto root = engine::enginePlaylistIdsByTitles(stick.library, {"My Tags"});
        require(engine::withoutTagLists(stick.library, stick.library, {mine, root.front()}, "x") == Ids{mine}
                    && engine::withoutTagLists(stick.library, stick.library, {}, "x").empty(),
                "12: theirs alone");
        bool refused = false;
        try {
            engine::withoutTagLists(stick.library, stick.library, root, "My Tags");
        } catch (const std::runtime_error &e) {
            refused = std::string(e.what()).find("Sync after rekordbox Export") != std::string::npos;
        }
        require(refused, "12: ours is refused, saying what to do");
    }

    std::cout << "engine_tag_tree_test: all passed\n";
    return 0;
}
