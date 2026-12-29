// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// createEnginePlaylist, renameEnginePlaylistById, insertIntoEnginePlaylistById
// and removeFromEnginePlaylistById over a copy of the committed anonymized fixture's Engine library: 33
// root playlists "Playlist 000" (id 231, 100 entries) to "Playlist 032",
// no folders, 2074 entries, 8 of them dangling in "Playlist 002".
//
// - create makes a root playlist last among the roots, a missing folder
//   with a list inside it, and a list in an existing folder, each read
//   back by path exactly once; it refuses a path that exists, a prefix
//   two playlists spell, and a missing prefix that a "/" title already
//   spells further down;
// - m.db itself refuses a second playlist of one name under one parent,
//   so the ambiguity is planted the one way it happens: a root title
//   holding a "/";
// - rename in place keeps the id, the entries and their order, and the
//   playlist's place among the roots; rename into a folder moves a
//   playlist from the middle of the roots to the end of the folder with
//   both sibling chains whole; a target that exists, a parent that does
//   not, a move into itself and an ambiguous source are refused;
// - insert after a member lands right after it, the chain walking whole
//   forwards and backwards and libdjinterop's tracks() agreeing; an
//   anchor that is not a member and no anchor both append; a member is
//   left where it is; an unknown track and an ambiguous path are refused;
//   insert at the start goes ahead of the old head, in a full list and in
//   one of three, and leaves a member where it is;
// - remove takes a mid-list member of "Playlist 000" out, whose entry
//   ids (11083 up) are nowhere near its track ids (1574 at most), the
//   other 99 walking whole both ways and libdjinterop's tracks()
//   agreeing; with an entry planted whose own id is another member's
//   track id, removing that member takes its own entry and leaves the
//   planted one (libdjinterop's playlist::remove_track deletes by entry
//   id and fails both); head and tail go too; an unknown track or list
//   is refused;
// - after every call the dangling entries are the fixture's 8, every
//   list's chain is whole, and every playlist and entry the call was not
//   about is as it was;
// - libdjinterop's own playlist::set_parent, on a second copy, leaves a
//   playlist moved out of the middle of its siblings out of the new
//   folder's children: pinned, because the header says why rename does
//   not use it.
// - reorderEnginePlaylistSiblings (#384), on a fresh library: relinks one
//   level in the order asked, every entry and the other level as they
//   were, a reversal too (it needs every link detached first); the same order again writes nothing; an order that is not
//   exactly the level is refused, nothing written; a failure injected at
//   any step of the relink leaves m.db byte for byte as it was, its chain
//   walking; a broken chain is refused before anything is written, and
//   engineChildrenInOrder says it does not walk.

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <sqlite3.h>

#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/local/engine_folder_marks.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure::engine;
namespace local = seabass::infrastructure::local;

namespace
{

std::vector<std::vector<std::int64_t>> rows(const std::string &file, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    const int opened = sqlite3_open_v2(file.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr);
    assert(opened == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    const int prepared = sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr);
    if (prepared != SQLITE_OK) {
        std::cerr << sql << ": " << sqlite3_errmsg(handle) << "\n";
    }
    assert(prepared == SQLITE_OK);
    std::vector<std::vector<std::int64_t>> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        std::vector<std::int64_t> row;
        for (int c = 0; c < sqlite3_column_count(stmt); ++c) {
            row.push_back(sqlite3_column_type(stmt, c) == SQLITE_NULL ? -1 : sqlite3_column_int64(stmt, c));
        }
        out.push_back(std::move(row));
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return out;
}

std::int64_t scalar(const std::string &file, const std::string &sql)
{
    const auto r = rows(file, sql);
    assert(r.size() == 1 && r[0].size() == 1);
    return r[0][0];
}

// One text value read on a copy.
std::string text(const std::string &file, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    const int opened = sqlite3_open_v2(file.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr);
    assert(opened == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    const int prepared = sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr);
    assert(prepared == SQLITE_OK);
    std::string value = "<no row>";
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto *t = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
        value = t ? t : "<null>";
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return value;
}

// Runs one statement on a copy; returns whether SQLite took it.
bool exec(const std::string &file, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    const int opened = sqlite3_open_v2(file.c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr);
    assert(opened == SQLITE_OK);
    char *error = nullptr;
    const bool ok = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &error) == SQLITE_OK;
    if (!ok) {
        std::cout << "  sqlite refused: " << (error ? error : "?") << "\n";
    }
    sqlite3_free(error);
    sqlite3_close(handle);
    return ok;
}

// One linked list (id -> next id, 0 ending it) walked from the head
// forwards and from the tail backwards. Asserts one head, one tail, no
// loop, every row reached both ways and the two orders mirror each other.
std::vector<std::int64_t> walk(const std::map<std::int64_t, std::int64_t> &nextOf, const std::string &what)
{
    if (nextOf.empty()) {
        return {};
    }
    std::set<std::int64_t> pointedAt;
    std::map<std::int64_t, std::int64_t> previousOf;
    std::vector<std::int64_t> tails;
    for (const auto &[id, next] : nextOf) {
        pointedAt.insert(next);
        if (next == 0) {
            tails.push_back(id);
        } else {
            const bool once = previousOf.emplace(next, id).second;
            if (!once) {
                std::cerr << what << ": two rows point at " << next << "\n";
            }
            assert(once);
        }
    }
    std::vector<std::int64_t> heads;
    for (const auto &[id, next] : nextOf) {
        if (!pointedAt.count(id)) {
            heads.push_back(id);
        }
    }
    if (heads.size() != 1 || tails.size() != 1) {
        std::cerr << what << ": " << heads.size() << " heads, " << tails.size() << " tails\n";
    }
    assert(heads.size() == 1 && tails.size() == 1);
    std::vector<std::int64_t> forwards;
    std::set<std::int64_t> seen;
    for (std::int64_t at = heads[0]; at != 0; at = nextOf.at(at)) {
        assert(nextOf.count(at) && "the chain points inside its own list");
        assert(seen.insert(at).second && "the chain does not loop");
        forwards.push_back(at);
    }
    if (forwards.size() != nextOf.size()) {
        std::cerr << what << ": forwards reaches " << forwards.size() << " of " << nextOf.size() << "\n";
    }
    assert(forwards.size() == nextOf.size());
    std::vector<std::int64_t> backwards;
    for (std::int64_t at = tails[0];;) {
        backwards.insert(backwards.begin(), at);
        const auto it = previousOf.find(at);
        if (it == previousOf.end()) {
            break;
        }
        at = it->second;
        assert(backwards.size() <= nextOf.size());
    }
    assert(backwards == forwards && "backwards from the tail reaches the same rows in the same order");
    return forwards;
}

// Every list's track ids in chain order.
std::map<std::int64_t, std::vector<std::int64_t>> entryChains(const std::string &db)
{
    std::map<std::int64_t, std::map<std::int64_t, std::int64_t>> nextOf;
    std::map<std::int64_t, std::int64_t> trackOf;
    for (const auto &r : rows(db, "SELECT listId, id, trackId, nextEntityId FROM PlaylistEntity;")) {
        nextOf[r[0]][r[1]] = r[3];
        trackOf[r[1]] = r[2];
    }
    std::map<std::int64_t, std::vector<std::int64_t>> out;
    for (const auto &[listId, chain] : nextOf) {
        for (const std::int64_t entity : walk(chain, "list " + std::to_string(listId))) {
            out[listId].push_back(trackOf.at(entity));
        }
    }
    return out;
}

// Every parent's children in nextListId order (0: the roots).
std::map<std::int64_t, std::vector<std::int64_t>> playlistChains(const std::string &db)
{
    std::map<std::int64_t, std::map<std::int64_t, std::int64_t>> nextOf;
    for (const auto &r : rows(db, "SELECT parentListId, id, nextListId FROM Playlist;")) {
        nextOf[r[0]][r[1]] = r[2];
    }
    std::map<std::int64_t, std::vector<std::int64_t>> out;
    for (const auto &[parent, chain] : nextOf) {
        out[parent] = walk(chain, "children of " + std::to_string(parent));
    }
    return out;
}

std::int64_t playlistId(const std::string &db, const std::string &title, std::int64_t parent)
{
    const auto r = rows(db, "SELECT id FROM Playlist WHERE title = '" + title + "' AND parentListId = "
                                + std::to_string(parent) + ";");
    assert(r.size() == 1);
    return r[0][0];
}

std::vector<std::int64_t> djinteropTracks(const std::string &library, const std::vector<std::string> &path)
{
    auto db = djinterop::engine::load_database(library);
    auto pl = db.root_playlist_by_name(path.front());
    assert(pl);
    for (size_t i = 1; i < path.size(); ++i) {
        pl = pl->sub_playlist_by_name(path[i]);
        assert(pl);
    }
    std::vector<std::int64_t> ids;
    for (const auto &t : pl->tracks()) {
        ids.push_back(t.id());
    }
    return ids;
}

bool throws(const std::function<void()> &f, const std::string &label)
{
    try {
        f();
    } catch (const std::exception &e) {
        std::cout << "  refused (" << label << "): " << e.what() << "\n";
        return true;
    }
    std::cerr << label << ": not refused\n";
    return false;
}

std::vector<std::pair<std::string, int>> dangling(const std::string &library)
{
    std::vector<std::pair<std::string, int>> out;
    for (const auto &d : danglingPlaylistEntries(library)) {
        out.emplace_back(d.playlist, d.entries);
    }
    return out;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_playlists_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "engine_playlists";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    // A copy, never the fixture itself.
    const fs::path libraryPath = scratch / "Engine Library";
    fs::copy(fixture / "engine", libraryPath, fs::copy_options::recursive);
    const std::string library = pathToUtf8(libraryPath);
    const std::string db = pathToUtf8(libraryPath / "Database2" / "m.db");

    // The fixture as this test reads it.
    assert(scalar(db, "SELECT count(*) FROM Playlist;") == 33);
    assert(scalar(db, "SELECT count(*) FROM Playlist WHERE parentListId <> 0;") == 0);
    assert(scalar(db, "SELECT count(*) FROM PlaylistEntity;") == 2074);
    assert(playlistId(db, "Playlist 000", 0) == 231);
    assert(scalar(db, "SELECT count(*) FROM PlaylistEntity WHERE listId = 231;") == 100);
    const auto fixtureDangling = dangling(library);
    assert(fixtureDangling.size() == 1 && fixtureDangling[0].first == "Playlist 002" && fixtureDangling[0].second == 8);

    auto entries = entryChains(db);
    auto playlists = playlistChains(db);
    assert(playlists.size() == 1 && playlists.at(0).size() == 33);
    assert(entries.at(231).size() == 100);

    // Whatever a step was not about stays as it was; everything walks.
    const auto unchangedApartFrom = [&](const std::set<std::int64_t> &touchedLists,
                                        const std::set<std::int64_t> &touchedParents) {
        const auto e = entryChains(db);
        const auto p = playlistChains(db);
        for (const auto &[listId, order] : entries) {
            if (!touchedLists.count(listId)) {
                assert(e.count(listId) && e.at(listId) == order);
            }
        }
        for (const auto &[listId, order] : e) {
            assert(touchedLists.count(listId) || entries.count(listId));
        }
        for (const auto &[parent, order] : playlists) {
            if (!touchedParents.count(parent)) {
                assert(p.count(parent) && p.at(parent) == order);
            }
        }
        assert(dangling(library) == fixtureDangling);
        entries = e;
        playlists = p;
    };

    // m.db keeps titles unique within a parent: two playlists can spell one
    // path only through a "/" in a title.
    assert(!exec(db, "INSERT INTO Playlist (title, parentListId, isPersisted, nextListId, lastEditTime, "
                     "isExplicitlyExported) VALUES ('Playlist 001', 0, 1, 0, 0, 1);"));
    unchangedApartFrom({}, {});

    // --- create ---------------------------------------------------------
    std::cout << "create\n";
    const std::int64_t top = createEnginePlaylist(library, std::vector<std::string>{"Sync Top"});
    assert(top == playlistId(db, "Sync Top", 0));
    assert((enginePlaylistCountAtPath(library, "Sync Top") > 0) && enginePlaylistCountAtPath(library, "Sync Top") == 1);
    assert(playlistChains(db).at(0).back() == top);
    assert(scalar(db, "SELECT count(*) FROM PlaylistEntity WHERE listId = " + std::to_string(top) + ";") == 0);
    unchangedApartFrom({}, {0});
    assert(playlists.at(0).size() == 34);

    const std::int64_t newList = createEnginePlaylist(library, std::vector<std::string>{"New Folder", "New List"});
    const std::int64_t folder = playlistId(db, "New Folder", 0);
    assert(newList == playlistId(db, "New List", folder));
    assert((enginePlaylistCountAtPath(library, "New Folder") > 0) && (enginePlaylistCountAtPath(library, "New Folder/New List") > 0));
    assert(enginePlaylistCountAtPath(library, "New Folder") == 1);
    assert(enginePlaylistCountAtPath(library, "New Folder/New List") == 1);
    unchangedApartFrom({}, {0, folder});
    assert(playlists.at(0).size() == 35 && playlists.at(0).back() == folder);
    assert(playlists.at(folder) == std::vector<std::int64_t>{newList});

    const std::int64_t second = createEnginePlaylist(library, std::vector<std::string>{"New Folder", "Second List"});
    assert(second == playlistId(db, "Second List", folder));
    assert(enginePlaylistCountAtPath(library, "New Folder/Second List") == 1);
    unchangedApartFrom({}, {folder});
    assert((playlists.at(folder) == std::vector<std::int64_t>{newList, second}));

    // A playlist with entries holds a child the same way (a folder in
    // Engine is any playlist with children).
    const std::int64_t inside = createEnginePlaylist(library, std::vector<std::string>{"Playlist 031", "Inside"});
    assert(inside == playlistId(db, "Inside", playlistId(db, "Playlist 031", 0)));
    unchangedApartFrom({}, {playlistId(db, "Playlist 031", 0)});

    assert(throws([&] { createEnginePlaylist(library, std::vector<std::string>{"Playlist 001"}); }, "exists"));
    assert(throws([&] { createEnginePlaylist(library, std::vector<std::string>{"New Folder", "New List"}); }, "exists in a folder"));
    assert(throws([&] { createEnginePlaylist(library, std::vector<std::string>{"Semi;colon"}); }, "a ';'"));
    unchangedApartFrom({}, {});

    // Plant the ambiguity: a root playlist titled "New Folder/New List".
    {
        auto d = djinterop::engine::load_database(library);
        d.create_root_playlist("New Folder/New List");
        d.create_root_playlist("Ghost/Child");
    }
    const std::int64_t plantedAmbiguous = playlistId(db, "New Folder/New List", 0);
    const std::int64_t plantedGhost = playlistId(db, "Ghost/Child", 0);
    assert(enginePlaylistCountAtPath(library, "New Folder/New List") == 2);
    unchangedApartFrom({}, {0});
    assert(throws([&] { createEnginePlaylist(library, std::vector<std::string>{"New Folder", "New List", "Deeper"}); }, "ambiguous prefix"));
    // "Ghost" is missing, but "Ghost/Child" already reads as one playlist:
    // creating Ghost and Child would make it two.
    assert(throws([&] { createEnginePlaylist(library, std::vector<std::string>{"Ghost", "Child", "Leaf"}); }, "missing prefix spelled below"));
    unchangedApartFrom({}, {});

    // By titles (#327, a stopgap until #324): each title is one node, a
    // "/" in it included, and missing folders are built from them.
    using Titles = std::vector<std::string>;
    const std::int64_t slashTop = createEnginePlaylist(library, Titles{"A / B"});
    assert(slashTop == playlistId(db, "A / B", 0) && "one top-level playlist, no folder \"A \"");
    unchangedApartFrom({}, {0});
    const std::int64_t kid = createEnginePlaylist(library, Titles{"Fold / er", "Kid"});
    const std::int64_t slashFolder = playlistId(db, "Fold / er", 0);
    assert(kid == playlistId(db, "Kid", slashFolder));
    unchangedApartFrom({}, {0, slashFolder});
    // Created first: the operands of == are unsequenced, and MSVC looks the
    // playlist up before it exists.
    const std::int64_t kid2 = createEnginePlaylist(library, Titles{"Fold / er", "Kid 2"});
    assert(kid2 == playlistId(db, "Kid 2", slashFolder));
    unchangedApartFrom({}, {slashFolder});
    assert(throws([&] { createEnginePlaylist(library, Titles{"A / B"}); }, "titles: exists"));

    // Smart playlists filed under a playlist (#331): Engine spells the path
    // of "A / B" as "A / B;" (one title), and "Fold / er" holds "Kid".
    assert(engineSmartlistsFiledUnder(library, resolveEnginePlaylistId(library, std::vector<std::string>{"A / B"})) == 0);
    assert(exec(db, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                    "VALUES ('u-slash', 'Smart', 'A / B;', '', '', ''), "
                    "('u-kid', 'Smart 2', 'Fold / er;Kid;', '', '', '');"));
    assert(engineSmartlistsFiledUnder(library, resolveEnginePlaylistId(library, std::vector<std::string>{"A / B"})) == 1 && "a slash-titled playlist is found by its title");
    assert(engineSmartlistsFiledUnder(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Fold / er", "Kid"})) == 1);
    assert(engineSmartlistsFiledUnder(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Fold / er"})) == 1 && "a folder counts what is filed below it");
    assert(throws([&] { resolveEnginePlaylistId(library, std::vector<std::string>{"Kid"}); }, "a title that is not the top is not it"));
    assert(engineSmartlistsFiledUnder(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 000"})) == 0);
    // The same by the titles, only read.
    assert(engineSmartlistsFiledUnderTitles(library, {"A / B"}) == 1);
    assert(engineSmartlistsFiledUnderTitles(library, {"Fold / er"}) == 1 && engineSmartlistsFiledUnderTitles(library, {"Fold / er", "Kid"}) == 1);
    assert(engineSmartlistsFiledUnderTitles(library, {"Kid"}) == 0 && engineSmartlistsFiledUnderTitles(library, {"Playlist 000"}) == 0);
    assert(exec(db, "DELETE FROM Smartlist;"));

    assert(enginePlaylistCountAtPath(library, "New Folder/New List") == 2);
    // By id, each twin counts only what is filed under itself (#324).
    {
        const std::int64_t slashTwin = playlistId(db, "New Folder/New List", 0);
        const std::int64_t folderTwin = playlistId(db, "New List", playlistId(db, "New Folder", 0));
        assert(slashTwin != folderTwin);
        assert(exec(db, "INSERT INTO Smartlist (listUuid, title, parentPlaylistPath, nextPlaylistPath, nextListUuid, rules) "
                        "VALUES ('u-id-a', 'Id A', 'New Folder/New List;', '', '', ''), "
                        "('u-id-b1', 'Id B1', 'New Folder;New List;', '', '', ''), "
                        "('u-id-b2', 'Id B2', 'New Folder;New List;', 'New Folder;New List;Id B1;', '', '');"));
        assert(engineSmartlistsFiledUnder(library, slashTwin) == 1 && "the slash-titled twin: its own one");
        assert(engineSmartlistsFiledUnder(library, folderTwin) == 2 && "the folder twin: its own two");
        assert(engineSmartlistsFiledUnderTitles(library, {"New Folder/New List"}) == 1);
        assert(engineSmartlistsFiledUnderTitles(library, {"New Folder", "New List"}) == 2);
        assert(engineSmartlistsFiledUnder(library, playlistId(db, "New Folder", 0)) == 2 && "the folder counts what is below it");
        assert(throws([&] { engineSmartlistsFiledUnder(library, std::int64_t{999999}); }, "smartlists: id gone"));
        assert(exec(db, "DELETE FROM Smartlist;"));
    }
    assert(throws([&] { createEnginePlaylist(library, Titles{}); }, "titles: none"));
    assert(throws([&] { createEnginePlaylist(library, Titles{"X", ""}); }, "titles: empty title"));
    assert(throws([&] { createEnginePlaylist(library, Titles{"New Folder/New List", "Deeper"}); }, "titles: two spell it"));
    assert(throws([&] { createEnginePlaylist(library, Titles{"Ghost", "Child", "Leaf"}); }, "titles: spelled below"));
    unchangedApartFrom({}, {});

    // --- rename ---------------------------------------------------------
    std::cout << "rename\n";
    const auto list231 = entries.at(231);
    const auto roots = playlists.at(0);
    assert(!renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 000"}), std::vector<std::string>{"Playlist 000"}));
    assert(renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 000"}), std::vector<std::string>{"Playlist 000 renamed"}));
    assert(playlistId(db, "Playlist 000 renamed", 0) == 231);
    assert(!(enginePlaylistCountAtPath(library, "Playlist 000") > 0));
    assert(enginePlaylistCountAtPath(library, "Playlist 000 renamed") == 1);
    unchangedApartFrom({}, {});
    assert(entries.at(231) == list231);
    assert(playlists.at(0) == roots);
    assert(djinteropTracks(library, {"Playlist 000 renamed"}) == list231);

    // "Playlist 005" sits in the middle of the roots: the case set_parent
    // gets wrong.
    const std::int64_t moved = playlistId(db, "Playlist 005", 0);
    assert(moved == 250 && roots.front() != moved && roots.back() != moved);
    const auto list250 = entries.at(moved);
    assert(list250.size() == 129);
    assert(renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 005"}), std::vector<std::string>{"New Folder", "Moved 005"}));
    assert(playlistId(db, "Moved 005", folder) == moved);
    assert(!(enginePlaylistCountAtPath(library, "Playlist 005") > 0));
    assert(enginePlaylistCountAtPath(library, "New Folder/Moved 005") == 1);
    unchangedApartFrom({}, {0, folder});
    assert(entries.at(moved) == list250);
    std::vector<std::int64_t> rootsWithout = roots;
    rootsWithout.erase(std::find(rootsWithout.begin(), rootsWithout.end(), moved));
    assert(playlists.at(0) == rootsWithout);
    assert((playlists.at(folder) == std::vector<std::int64_t>{newList, second, moved}));
    assert(djinteropTracks(library, {"New Folder", "Moved 005"}) == list250);
    {
        auto d = djinterop::engine::load_database(library);
        assert(d.root_playlist_by_name("New Folder")->children().size() == 3);
        assert(d.root_playlists().size() == rootsWithout.size());
    }

    assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 001"}), std::vector<std::string>{"Playlist 002"}); }, "target exists"));
    assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 001"}), std::vector<std::string>{"No Such", "Playlist 001"}); }, "no new parent"));
    assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"New Folder"}), std::vector<std::string>{"New Folder", "Second List", "Folder"}); }, "into itself"));
    assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 404"}), std::vector<std::string>{"Playlist 405"}); }, "no source"));
    assert(enginePlaylistCountAtPath(library, "New Folder/New List") == 2 && "the joined spelling still names two");
    assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 001"}), std::vector<std::string>{"Ghost", "Child"}); }, "target spelled by a title"));
    // The check a caller makes before writing anything says what the move
    // would throw on while writing: a new parent that is missing, or the
    // playlist itself. A good move and a rename in place say nothing.
    {
        const std::string missing = engineRenameRefusal(library, "Playlist 001", std::vector<std::string>{"No Such", "Playlist 001"});
        assert(missing.find("no playlist or folder \"No Such\"") != std::string::npos && "a missing new parent is said");
        assert(missing.find("create that folder first") != std::string::npos && "and what to do next");
        const std::string itself = engineRenameRefusal(library, "New Folder", std::vector<std::string>{"New Folder", "Second List", "Folder"});
        assert(itself.find("into itself") != std::string::npos && "a move into itself is said");
        assert(engineRenameRefusal(library, "Playlist 001", std::vector<std::string>{"New Folder", "New List", "X"}).find("more than one") != std::string::npos
               && "a parent spelled by two playlists");
        const std::string taken = engineRenameRefusal(library, "Playlist 001", std::vector<std::string>{"Playlist 002"});
        assert(taken.find("already has a playlist named \"Playlist 002\"") != std::string::npos && "a taken name is said");
        assert(taken.find("rename or move that one first") != std::string::npos && "and what to do next");
        const std::string emptyTitle = engineRenameRefusal(library, "Playlist 001", std::vector<std::string>{"New Folder", "", "X"});
        assert(emptyTitle.find("without a name") != std::string::npos && "an empty title is said, not thrown");
        assert(engineRenameRefusal(library, "Playlist 001", std::vector<std::string>{"New Folder", "Moved 001"}).empty() && "a good move");
        assert(engineRenameRefusal(library, "Playlist 001", std::vector<std::string>{"Playlist 001 renamed"}).empty() && "a rename in place");
    }
    // Renaming "New Folder" to "Ghost" would respell its "Child"-less
    // children only, so make one that collides: "Ghost/Child" is taken.
    createEnginePlaylist(library, std::vector<std::string>{"New Folder", "Child"});
    const std::int64_t child = playlistId(db, "Child", folder);
    unchangedApartFrom({}, {folder});
    assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"New Folder"}), std::vector<std::string>{"Ghost"}); }, "a child would become ambiguous"));
    unchangedApartFrom({}, {});

    // By titles: a "/" in the new name, or in a title on the way, is part of
    // that title. The joined path used to be cut at every "/".
    {
        const std::int64_t id011 = playlistId(db, "Playlist 011", 0);
        assert(engineRenameRefusal(library, "Playlist 011", Titles{"Iranian Chillout / Isfahan"}).empty());
        assert(renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 011"}), Titles{"Iranian Chillout / Isfahan"}));
        assert(playlistId(db, "Iranian Chillout / Isfahan", 0) == id011 && "renamed in place, same id");
        assert(!(enginePlaylistCountAtPath(library, "Playlist 011") > 0));
        assert(!renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Iranian Chillout / Isfahan"}), Titles{"Iranian Chillout / Isfahan"}));
        unchangedApartFrom({}, {});

        const std::int64_t slashKid = createEnginePlaylist(library, Titles{"F", "A / B"});
        const std::int64_t f = playlistId(db, "F", 0);
        unchangedApartFrom({}, {0, f});
        createEnginePlaylist(library, Titles{"G"});
        const std::int64_t g = playlistId(db, "G", 0);
        unchangedApartFrom({}, {0});
        assert(engineRenameRefusal(library, "F/A / B", Titles{"G", "A / B"}).empty());
        assert(renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"F", "A / B"}), Titles{"G", "A / B"}));
        assert(playlistId(db, "A / B", g) == slashKid && "moved into G, same id");
        assert(enginePlaylistCountAtPath(library, "F/A / B") == 0);
        assert(playlistId(db, "A / B", 0) == slashTop && "the top-level \"A / B\" untouched");
        unchangedApartFrom({}, {f, g});

        const std::int64_t id012 = playlistId(db, "Playlist 012", 0);
        assert(renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 012"}), Titles{"Fold / er", "Moved 012"}));
        assert(playlistId(db, "Moved 012", slashFolder) == id012 && "moved into a folder with a \"/\" in its title");
        unchangedApartFrom({}, {0, slashFolder});

        assert(renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Fold / er", "Kid"}), Titles{"Fold / er", "Kid / Two"}));
        assert(playlistId(db, "Kid / Two", slashFolder) == kid && "renamed in place inside \"Fold / er\"");
        unchangedApartFrom({}, {});

        const std::string missing = engineRenameRefusal(library, "Playlist 013", Titles{"No Such", "X"});
        assert(missing.find("no playlist or folder \"No Such\"") != std::string::npos);
        assert(engineRenameRefusal(library, "Playlist 013", Titles{"New Folder/New List", "X"}).find("more than one")
                   != std::string::npos
               && "a parent spelled by two playlists, by titles too");
        assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 013"}), Titles{"No Such", "X"}); }, "titles: no new parent"));
        assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 013"}), Titles{}); }, "titles: none"));
        assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 013"}), Titles{"G", ""}); }, "titles: empty title"));
        unchangedApartFrom({}, {});

        // A library made before #327: Engine has the folder chain Chain,
        // Link where rekordbox has one folder "Chain/Link". The one folder
        // spelled so is the one meant, as before titles.
        createEnginePlaylist(library, std::vector<std::string>{"Chain", "Link"});
        const std::int64_t chain = playlistId(db, "Chain", 0);
        const std::int64_t link = playlistId(db, "Link", chain);
        unchangedApartFrom({}, {0, chain});
        const std::int64_t id013 = playlistId(db, "Playlist 013", 0);
        assert(engineRenameRefusal(library, "Playlist 013", Titles{"Chain/Link", "Moved 013"}).empty()
               && "the preflight agrees with the write");
        assert(renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 013"}), Titles{"Chain/Link", "Moved 013"}));
        assert(playlistId(db, "Moved 013", link) == id013 && "moved into the folder its spelling names");
        unchangedApartFrom({}, {0, link});
        // Titles that name nothing and a spelling two playlists have: still refused.
        createEnginePlaylist(library, std::vector<std::string>{"Tri", "Two", "One"});
        const std::int64_t tri = playlistId(db, "Tri", 0);
        const std::int64_t two = playlistId(db, "Two", tri);
        {
            auto d = djinterop::engine::load_database(library);
            d.create_root_playlist("Tri/Two/One");
        }
        assert(enginePlaylistCountAtPath(library, "Tri/Two/One") == 2);
        unchangedApartFrom({}, {0, tri, two});
        assert(engineRenameRefusal(library, "Playlist 014", Titles{"Tri/Two", "One", "X"}).find("more than one")
               != std::string::npos);
        assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 014"}), Titles{"Tri/Two", "One", "X"}); },
                      "titles: spelling names two"));
        unchangedApartFrom({}, {});
        // Titles that find one parent (the chain) and a spelling two
        // playlists have: refused as ambiguous too.
        assert(engineRenameRefusal(library, "Playlist 014", Titles{"Tri", "Two", "One", "X"}).find("more than one")
               != std::string::npos);
        assert(throws([&] { renameEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 014"}), Titles{"Tri", "Two", "One", "X"}); },
                      "titles: one by titles, two by spelling"));
        unchangedApartFrom({}, {});
    }
    (void)child;
    (void)plantedAmbiguous;
    (void)plantedGhost;

    // --- insert ---------------------------------------------------------
    std::cout << "insert\n";
    const std::string renamed = "Playlist 000 renamed";
    const std::int64_t renamedId = resolveEnginePlaylistId(library, std::vector<std::string>{renamed});
    const auto before = entries.at(231);
    std::set<std::int64_t> members(before.begin(), before.end());
    std::vector<std::int64_t> outsiders;
    for (const auto &r : rows(db, "SELECT id FROM Track ORDER BY id;")) {
        if (!members.count(r[0])) {
            outsiders.push_back(r[0]);
        }
    }
    assert(outsiders.size() >= 4);
    const std::int64_t anchor = before.at(9);

    assert(insertIntoEnginePlaylistById(library, renamedId, outsiders[0], anchor));
    std::vector<std::int64_t> expected = before;
    expected.insert(expected.begin() + 10, outsiders[0]);
    unchangedApartFrom({231}, {});
    assert(entries.at(231) == expected);
    assert(entries.at(231).at(9) == anchor && entries.at(231).at(10) == outsiders[0]);
    assert(djinteropTracks(library, {renamed}) == expected);

    // An anchor that is not a member: appended.
    assert(!members.count(outsiders[3]));
    assert(insertIntoEnginePlaylistById(library, renamedId, outsiders[1], outsiders[3]));
    expected.push_back(outsiders[1]);
    unchangedApartFrom({231}, {});
    assert(entries.at(231) == expected);
    assert(djinteropTracks(library, {renamed}) == expected);

    // No anchor: appended.
    assert(insertIntoEnginePlaylistById(library, renamedId, outsiders[2], std::nullopt));
    expected.push_back(outsiders[2]);
    unchangedApartFrom({231}, {});
    assert(entries.at(231) == expected);
    assert(djinteropTracks(library, {renamed}) == expected);
    assert(expected.size() == 103);

    // At the start: ahead of the old head, which keeps every entry after
    // it; a member stays where it is.
    assert(outsiders.size() >= 5 && !members.count(outsiders[4]));
    assert(insertAtStartOfEnginePlaylistById(library, renamedId, outsiders[4]));
    expected.insert(expected.begin(), outsiders[4]);
    unchangedApartFrom({231}, {});
    assert(entries.at(231) == expected);
    assert(entries.at(231).at(0) == outsiders[4] && entries.at(231).at(1) == before.at(0));
    assert(djinteropTracks(library, {renamed}) == expected);
    assert(!insertAtStartOfEnginePlaylistById(library, renamedId, before.at(50)));
    assert(!insertAtStartOfEnginePlaylistById(library, renamedId, outsiders[4]));
    unchangedApartFrom({}, {});
    assert(expected.size() == 104);

    // A member stays where it is, whatever the anchor.
    assert(!insertIntoEnginePlaylistById(library, renamedId, outsiders[0], before.at(50)));
    assert(!insertIntoEnginePlaylistById(library, renamedId, before.at(0), std::nullopt));
    unchangedApartFrom({}, {});

    // An empty list; an anchor at the tail; an anchor with an entry
    // after it.
    assert(insertIntoEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"New Folder", "Second List"}), outsiders[0], std::nullopt));
    assert(insertIntoEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"New Folder", "Second List"}), outsiders[1], outsiders[0]));
    assert(insertIntoEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"New Folder", "Second List"}), outsiders[2], outsiders[0]));
    // And at its start, ahead of the first.
    assert(insertAtStartOfEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"New Folder", "Second List"}), outsiders[3]));
    unchangedApartFrom({second}, {});
    assert((entries.at(second) == std::vector<std::int64_t>{outsiders[3], outsiders[0], outsiders[2], outsiders[1]}));
    assert(djinteropTracks(library, {"New Folder", "Second List"}) == entries.at(second));

    assert(throws([&] { insertIntoEnginePlaylistById(library, renamedId, 999999, std::nullopt); }, "no track"));
    assert(throws([&] { insertIntoEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 404"}), outsiders[0], std::nullopt); }, "no list"));
    assert(throws([&] { insertAtStartOfEnginePlaylistById(library, renamedId, 999999); }, "no track at the start"));
    unchangedApartFrom({}, {});

    // A list whose chain is already broken is refused: unlink the head of
    // "Playlist 001" from the rest by hand.
    const std::int64_t list246 = playlistId(db, "Playlist 001", 0);
    const auto broken = rows(db, "SELECT id, nextEntityId FROM PlaylistEntity WHERE listId = " + std::to_string(list246)
                                     + " AND id NOT IN (SELECT nextEntityId FROM PlaylistEntity WHERE listId = "
                                     + std::to_string(list246) + ");");
    assert(broken.size() == 1);
    assert(exec(db, "UPDATE PlaylistEntity SET nextEntityId = 0 WHERE id = " + std::to_string(broken[0][0]) + ";"));
    assert(throws([&] { insertIntoEnginePlaylistById(library, resolveEnginePlaylistId(library, std::vector<std::string>{"Playlist 001"}), outsiders[0], std::nullopt); },
                  "broken chain"));
    assert(exec(db, "UPDATE PlaylistEntity SET nextEntityId = " + std::to_string(broken[0][1])
                        + " WHERE id = " + std::to_string(broken[0][0]) + ";"));
    unchangedApartFrom({}, {});

    // Every row written carries what libdjinterop's own rows carry: a
    // "%F %T" UTC time, persisted, explicitly exported. The fraction has
    // as many digits as the system clock counts: nine on Linux's
    // nanosecond clock, six on macOS's microsecond one, seven on
    // Windows, whose system_clock (MSVC) ticks in 100 ns; libdjinterop's
    // own rows have six. Any of them is a time Engine reads, so any
    // fraction of one to nine digits is accepted here.
    std::string editTimeIsAClockTime;
    std::string digits;
    for (int n = 1; n <= 9; ++n) {
        digits += "[0-9]";
        editTimeIsAClockTime += std::string(n == 1 ? "" : " OR ")
            + "lastEditTime GLOB '[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9] [0-9][0-9]:[0-9][0-9]:[0-9][0-9]."
            + digits + "'";
    }
    assert(scalar(db, "SELECT count(*) FROM Playlist WHERE (" + editTimeIsAClockTime
                          + ") AND isPersisted = 1 AND isExplicitlyExported = 1;")
           == scalar(db, "SELECT count(*) FROM Playlist;"));
    assert(scalar(db, "SELECT count(DISTINCT databaseUuid) FROM PlaylistEntity;") == 1);
    assert(scalar(db, "SELECT count(*) FROM PlaylistEntity WHERE membershipReference <> 0;") == 0);

    // --- libdjinterop's set_parent, pinned ------------------------------
    {
        const fs::path otherPath = scratch / "set_parent" / "Engine Library";
        fs::create_directories(otherPath.parent_path());
        fs::copy(fixture / "engine", otherPath, fs::copy_options::recursive);
        auto d = djinterop::engine::load_database(pathToUtf8(otherPath));
        auto target = *d.root_playlist_by_name("Playlist 008");
        // A child already there, so the new folder's chain has a tail to
        // walk from (an empty one would trip libdjinterop's assert).
        target.create_sub_playlist("Already There");
        auto subject = *d.root_playlist_by_name("Playlist 010");
        subject.set_parent(target);
        const std::string otherDb = pathToUtf8(otherPath / "Database2" / "m.db");
        const auto children = d.root_playlist_by_name("Playlist 008")->children();
        const std::int64_t rowsUnder = scalar(otherDb, "SELECT count(*) FROM Playlist WHERE parentListId = 253;");
        std::cout << "set_parent: Playlist 008 holds " << rowsUnder << " rows, children() lists " << children.size()
                  << "\n";
        assert(rowsUnder == 2);
        assert(children.size() == 1 && children[0].name() == "Already There"
               && "set_parent left the moved playlist out of its new parent's children");
    }

    // --- remove ---------------------------------------------------------
    // On a fresh copy: the fixture's entry ids (11083 up) are far from its
    // track ids (1574 at most), the arrangement libdjinterop's
    // playlist::remove_track gets wrong (it deletes by the entry's id).
    std::cout << "remove\n";
    {
        const fs::path removePath = scratch / "remove" / "Engine Library";
        fs::create_directories(removePath.parent_path());
        fs::copy(fixture / "engine", removePath, fs::copy_options::recursive);
        const std::string lib = pathToUtf8(removePath);
        const std::string rdb = pathToUtf8(removePath / "Database2" / "m.db");
        const auto entriesBefore = entryChains(rdb);
        const auto playlistsBefore = playlistChains(rdb);
        const auto danglingBefore = dangling(lib);
        assert(danglingBefore == fixtureDangling);
        const std::vector<std::int64_t> members = entriesBefore.at(231);
        assert(members.size() == 100);
        assert(scalar(rdb, "SELECT min(id) FROM PlaylistEntity WHERE listId = 231;")
               > scalar(rdb, "SELECT max(id) FROM Track;"));

        // Lists other than `touched` as they were, every chain whole,
        // the dangling entries the fixture's.
        const auto othersUnchanged = [&](std::int64_t touched) {
            const auto e = entryChains(rdb);
            for (const auto &[listId, order] : entriesBefore) {
                if (listId != touched) {
                    assert(e.count(listId) && e.at(listId) == order);
                }
            }
            assert(e.size() == entriesBefore.size() || (e.size() + 1 == entriesBefore.size() && !e.count(touched)));
            assert(playlistChains(rdb) == playlistsBefore);
            assert(dangling(lib) == danglingBefore);
            return e;
        };

        // A mid-list member goes; the other 99 keep their order.
        const std::int64_t victim = members.at(42);
        std::vector<std::int64_t> expected = members;
        expected.erase(expected.begin() + 42);
        bool removed = false;
        try {
            removed = removeFromEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Playlist 000"}), victim);
        } catch (const std::exception &e) {
            std::cerr << "remove mid-list member " << victim << " threw: " << e.what() << "\n";
        }
        assert(removed && "the mid-list member is removed");
        {
            const auto e = othersUnchanged(231);
            assert(e.at(231) == expected && "the other 99 remain, in order (walked both ways)");
            assert(djinteropTracks(lib, {"Playlist 000"}) == expected);
        }
        assert(!removeFromEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Playlist 000"}), victim));
        othersUnchanged(231);

        // An entry whose own id is another member's track id. Planted:
        // track `outsider` appended to Playlist 000 as an entry with id
        // `coincidence`, a track id already in the list. Removing track
        // `coincidence` must take its own entry, not the planted one.
        const std::int64_t coincidence = expected.at(10);
        std::int64_t outsider = 0;
        for (const auto &r : rows(rdb, "SELECT id FROM Track ORDER BY id;")) {
            if (std::find(expected.begin(), expected.end(), r[0]) == expected.end()) {
                outsider = r[0];
                break;
            }
        }
        assert(outsider > 0);
        assert(scalar(rdb, "SELECT count(*) FROM PlaylistEntity WHERE id = " + std::to_string(coincidence) + ";") == 0);
        assert(exec(rdb, "INSERT INTO PlaylistEntity (id, listId, trackId, databaseUuid, nextEntityId, "
                         "membershipReference) SELECT "
                             + std::to_string(coincidence) + ", 231, " + std::to_string(outsider)
                             + ", databaseUuid, 0, 0 FROM PlaylistEntity WHERE listId = 231 LIMIT 1;"));
        assert(exec(rdb, "UPDATE PlaylistEntity SET nextEntityId = " + std::to_string(coincidence)
                             + " WHERE listId = 231 AND nextEntityId = 0 AND id <> " + std::to_string(coincidence)
                             + ";"));
        expected.push_back(outsider);
        assert(entryChains(rdb).at(231) == expected);

        removed = false;
        try {
            removed = removeFromEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Playlist 000"}), coincidence);
        } catch (const std::exception &e) {
            std::cerr << "remove member " << coincidence << " threw: " << e.what() << "\n";
        }
        const auto after = entryChains(rdb).at(231);
        const bool plantedStays = std::find(after.begin(), after.end(), outsider) != after.end();
        std::cout << "  planted entry id=" << coincidence << " (track " << outsider << ") "
                  << (plantedStays ? "stays" : "was deleted") << "\n";
        assert(plantedStays && "the entry whose id coincides with the track id stays");
        assert(removed && "the member is removed");
        expected.erase(std::find(expected.begin(), expected.end(), coincidence));
        {
            const auto e = othersUnchanged(231);
            assert(e.at(231) == expected);
            assert(djinteropTracks(lib, {"Playlist 000"}) == expected);
        }
        assert(scalar(rdb, "SELECT trackId FROM PlaylistEntity WHERE id = " + std::to_string(coincidence) + ";")
               == outsider);

        // Head and tail too.
        assert(removeFromEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Playlist 000"}), expected.front()));
        expected.erase(expected.begin());
        assert(removeFromEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Playlist 000"}), expected.back()));
        expected.pop_back();
        assert(othersUnchanged(231).at(231) == expected);
        assert(djinteropTracks(lib, {"Playlist 000"}) == expected);

        // Refusals change nothing.
        assert(throws([&] { removeFromEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Playlist 000"}), 999999); }, "no track"));
        assert(throws([&] { removeFromEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Playlist 404"}), expected.front()); }, "no list"));
        assert(othersUnchanged(231).at(231) == expected);
    }

    // --- the entries' databaseUuid -----------------------------------------
    // The player resolves an entry by (databaseUuid, trackId) against the
    // tracks' (originDatabaseUuid, originTrackId). On WHALESHARK3 the
    // tracks carry their first library's uuid and Information.uuid is
    // another: every entry Seabass writes takes the track's origin uuid,
    // the library's own only for a track without one, and a relink keeps
    // the entry's as it is.
    std::cout << "entity uuid\n";
    {
        const fs::path uuidPath = scratch / "uuid" / "Engine Library";
        fs::create_directories(uuidPath.parent_path());
        fs::copy(fixture / "engine", uuidPath, fs::copy_options::recursive);
        const std::string lib = pathToUtf8(uuidPath);
        const std::string udb = pathToUtf8(uuidPath / "Database2" / "m.db");
        const std::string own = text(udb, "SELECT uuid FROM Information;");
        assert(own.size() == 36);
        // Four tracks in no playlist: three from other libraries, one
        // naming none.
        const auto free = rows(udb, "SELECT id FROM Track WHERE id NOT IN (SELECT trackId FROM PlaylistEntity) "
                                    "ORDER BY id LIMIT 5;");
        assert(free.size() == 5);
        assert(unresolvedPlaylistEntries(lib).empty() && "every entry of the fixture resolves (the dangling ones "
                                                         "name no track, and are another check)");
        const std::int64_t a = free[0][0], b = free[1][0], none = free[2][0], c = free[3][0];
        assert(exec(udb, "UPDATE Track SET originDatabaseUuid = 'fb65ee77-0000-4000-8000-00000000000a' WHERE id = "
                             + std::to_string(a) + ";"));
        assert(exec(udb, "UPDATE Track SET originDatabaseUuid = 'fb65ee77-0000-4000-8000-00000000000b' WHERE id = "
                             + std::to_string(b) + ";"));
        // Engine's own trigger puts the library's uuid into an empty
        // origin (trigger_after_update_Track_fix_origin); a library
        // without it can have one, which is what the fallback is for.
        assert(exec(udb, "DROP TRIGGER trigger_after_update_Track_fix_origin;"));
        assert(exec(udb, "UPDATE Track SET originDatabaseUuid = NULL WHERE id = " + std::to_string(none) + ";"));
        assert(text(udb, "SELECT originDatabaseUuid FROM Track WHERE id = " + std::to_string(none) + ";") == "<null>");
        assert(exec(udb, "UPDATE Track SET originDatabaseUuid = 'fb65ee77-0000-4000-8000-00000000000c' WHERE id = "
                             + std::to_string(c) + ";"));
        const auto uuidOf = [&](const std::string &list, std::int64_t track) {
            return text(udb, "SELECT e.databaseUuid FROM PlaylistEntity e JOIN Playlist p ON p.id = e.listId "
                             "WHERE p.title = '" + list + "' AND e.trackId = " + std::to_string(track) + ";");
        };

        createEnginePlaylist(lib, std::vector<std::string>{"Uuid List"});
        assert(insertIntoEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Uuid List"}), a, std::nullopt));
        assert(uuidOf("Uuid List", a) == "fb65ee77-0000-4000-8000-00000000000a" && "insert: the track's origin uuid");
        assert(insertAtStartOfEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Uuid List"}), b));
        assert(uuidOf("Uuid List", b) == "fb65ee77-0000-4000-8000-00000000000b" && "first: the track's origin uuid");
        assert(addToEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Uuid List"}), none));
        assert(uuidOf("Uuid List", none) == own && "a track naming no origin: the library's own");
        createEnginePlaylist(lib, std::vector<std::string>{"Add List"});
        assert(addToEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Add List"}), b));
        assert(uuidOf("Add List", b) == "fb65ee77-0000-4000-8000-00000000000b" && "add: the track's origin uuid too");
        assert((engineTrackIdsInPlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Uuid List"})) == std::vector<std::int64_t>{b, a, none}));
        assert((djinteropTracks(lib, {"Uuid List"}) == std::vector<std::int64_t>{b, a, none})
               && "the reader lists entries whatever their uuid");
        assert(moveInEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Uuid List"}), a, std::nullopt));
        assert(uuidOf("Uuid List", a) == "fb65ee77-0000-4000-8000-00000000000a" && "a move keeps the entry's uuid");
        assert((engineTrackIdsInPlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Uuid List"})) == std::vector<std::int64_t>{a, b, none}));

        // Clean Up's merge: a's entry handed to c where it stands, with
        // c's uuid; the others untouched, uuid and all. In a list that
        // holds both, a's entry goes.
        createEnginePlaylist(lib, std::vector<std::string>{"Both"});
        assert(insertIntoEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Both"}), c, std::nullopt));
        assert(insertIntoEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Both"}), a, std::nullopt));
        assert(reassignEnginePlaylistEntries(lib, a, c) == 2);
        assert((engineTrackIdsInPlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Uuid List"})) == std::vector<std::int64_t>{c, b, none}));
        assert(uuidOf("Uuid List", c) == "fb65ee77-0000-4000-8000-00000000000c" && "repointed with the survivor's uuid");
        assert(uuidOf("Uuid List", b) == "fb65ee77-0000-4000-8000-00000000000b" && "the others keep theirs");
        assert(uuidOf("Uuid List", none) == own);
        assert((engineTrackIdsInPlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Both"})) == std::vector<std::int64_t>{c}));
        assert(dangling(lib).size() == 1 && "nothing new left dangling");

        // Entries the player cannot see, as WHALESHARK3 had 120 of: b's in
        // "Uuid List" written with the library's uuid; a second copy of c
        // in "Both" with the library's uuid beside the one with c's; and d,
        // whose originTrackId is not its id, which no uuid would make
        // resolve.
        const std::int64_t d = free[4][0];
        assert(exec(udb, "UPDATE PlaylistEntity SET databaseUuid = '" + own + "' WHERE trackId = " + std::to_string(b)
                             + " AND listId = (SELECT id FROM Playlist WHERE title = 'Uuid List');"));
        assert(exec(udb, "UPDATE Track SET originDatabaseUuid = 'fb65ee77-0000-4000-8000-00000000000d', originTrackId = "
                             "999999 WHERE id = " + std::to_string(d) + ";"));
        createEnginePlaylist(lib, std::vector<std::string>{"Odd"});
        assert(insertIntoEnginePlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Odd"}), d, std::nullopt));
        assert(exec(udb, "UPDATE PlaylistEntity SET databaseUuid = '" + own + "' WHERE trackId = " + std::to_string(d) + ";"));
        const std::string both = "(SELECT id FROM Playlist WHERE title = 'Both')";
        assert(exec(udb, "INSERT INTO PlaylistEntity (listId, trackId, databaseUuid, nextEntityId, membershipReference) "
                         "VALUES (" + both + ", " + std::to_string(c) + ", '" + own + "', 0, 0);"));
        assert(exec(udb, "UPDATE PlaylistEntity SET nextEntityId = (SELECT max(id) FROM PlaylistEntity) WHERE listId = "
                             + both + " AND nextEntityId = 0 AND id <> (SELECT max(id) FROM PlaylistEntity);"));
        assert((engineTrackIdsInPlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Both"})) == std::vector<std::int64_t>{c, c}));
        std::map<std::string, int> found;
        for (const auto &u : unresolvedPlaylistEntries(lib)) {
            found[u.playlist] = u.entries;
        }
        assert((found == std::map<std::string, int>{{"Uuid List", 1}, {"Both", 1}, {"Odd", 1}}));
        assert(scalar(udb, "SELECT count(*) FROM PlaylistEntity e JOIN Track t ON t.id = e.trackId "
                           "WHERE NOT EXISTS (SELECT 1 FROM Track o WHERE o.originDatabaseUuid = e.databaseUuid "
                           "AND o.originTrackId = e.trackId) AND t.originDatabaseUuid IS NOT NULL;") == 3);

        const RepointedPlaylistEntries repointed = repointUnresolvedPlaylistEntries(lib);
        assert(repointed.repointed == 1 && repointed.removed == 1 && repointed.leftAlone == 1);
        assert(uuidOf("Uuid List", b) == "fb65ee77-0000-4000-8000-00000000000b" && "repointed to the track's origin");
        assert((engineTrackIdsInPlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Uuid List"})) == std::vector<std::int64_t>{c, b, none}) && "in its order");
        assert((engineTrackIdsInPlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"Both"})) == std::vector<std::int64_t>{c}) && "the copy nobody saw goes");
        assert(uuidOf("Both", c) == "fb65ee77-0000-4000-8000-00000000000c" && "the one that showed stays");
        assert(uuidOf("Odd", d) == own && "left alone");
        found.clear();
        for (const auto &u : unresolvedPlaylistEntries(lib)) {
            found[u.playlist] = u.entries;
        }
        assert((found == std::map<std::string, int>{{"Odd", 1}}) && "only the one left alone");
        assert(dangling(lib).size() == 1);
    }

    // Writing by id (#324): two playlists that spell one path, or a title
    // holding a "/", are told apart by the titles the resolver is given and
    // written by the id it returns.
    {
        const fs::path idPath = scratch / "byid" / "Engine Library";
        fs::create_directories(idPath.parent_path());
        fs::copy(fixture / "engine", idPath, fs::copy_options::recursive);
        const std::string lib = pathToUtf8(idPath);
        const std::string idb = pathToUtf8(idPath / "Database2" / "m.db");
        const auto free = rows(idb, "SELECT id FROM Track WHERE id NOT IN (SELECT trackId FROM PlaylistEntity) "
                                    "ORDER BY id LIMIT 3;");
        assert(free.size() == 3);
        const std::int64_t t1 = free[0][0], t2 = free[1][0], t3 = free[2][0];

        // The same title in two folders: different paths, different ids.
        const std::int64_t xInA = createEnginePlaylist(lib, Titles{"IdFolder A", "Same"});
        const std::int64_t xInB = createEnginePlaylist(lib, Titles{"IdFolder B", "Same"});
        assert(xInA != xInB);
        assert(resolveEnginePlaylistId(lib, Titles{"IdFolder A", "Same"}) == xInA);
        assert(resolveEnginePlaylistId(lib, Titles{"IdFolder B", "Same"}) == xInB);
        assert((enginePlaylistIdsAtPath(lib, "IdFolder B/Same") == std::vector<std::int64_t>{xInB}));
        assert(addToEnginePlaylistById(lib, xInA, t1));
        assert(addToEnginePlaylistById(lib, xInB, t2));
        assert(insertIntoEnginePlaylistById(lib, xInB, t1, std::nullopt));
        assert(insertAtStartOfEnginePlaylistById(lib, xInB, t3));
        assert((engineTrackIdsInPlaylistById(lib, xInA) == std::vector<std::int64_t>{t1}));
        assert((engineTrackIdsInPlaylistById(lib, xInB) == std::vector<std::int64_t>{t3, t2, t1}));
        assert(moveInEnginePlaylistById(lib, xInB, t1, std::nullopt));
        assert((engineTrackIdsInPlaylistById(lib, xInB) == std::vector<std::int64_t>{t1, t3, t2}));
        assert(removeFromEnginePlaylistById(lib, xInB, t3));
        assert((engineTrackIdsInPlaylistById(lib, resolveEnginePlaylistId(lib, std::vector<std::string>{"IdFolder B", "Same"})) == std::vector<std::int64_t>{t1, t2}));
        assert((engineTrackIdsInPlaylistById(lib, xInA) == std::vector<std::int64_t>{t1}) && "the other is untouched");

        // A title holding a "/" at the top level, and a folder chain that
        // spells the same path: the spelling is ambiguous, the titles are not.
        const std::int64_t slashed = createEnginePlaylist(lib, Titles{"Id/Slash"});
        assert(resolveEnginePlaylistId(lib, Titles{"Id/Slash"}) == slashed);
        assert((enginePlaylistIdsAtPath(lib, "Id/Slash") == std::vector<std::int64_t>{slashed}));
        assert(addToEnginePlaylistById(lib, slashed, t2));
        std::vector<std::string> notes;
        assert(renameEnginePlaylistById(lib, slashed, Titles{"Id/Renamed"}, &notes));
        assert(playlistId(idb, "Id/Renamed", 0) == slashed && "renamed in place, one playlist, no folder \"Id\"");
        assert((engineTrackIdsInPlaylistById(lib, slashed) == std::vector<std::int64_t>{t2}));
        // Rename by id moves it into a folder by titles, keeping a "/" title.
        assert(renameEnginePlaylistById(lib, slashed, Titles{"IdFolder A", "Id/Moved"}, &notes));
        assert(playlistId(idb, "Id/Moved", playlistId(idb, "IdFolder A", 0)) == slashed);
        assert(!renameEnginePlaylistById(lib, slashed, Titles{"IdFolder A", "Id/Moved"}, &notes) && "same place");
        assert(deleteEnginePlaylistById(lib, slashed) == 1);
        assert(scalar(idb, "SELECT count(*) FROM Playlist WHERE title = 'Id/Moved';") == 0);
        assert(scalar(idb, "SELECT count(*) FROM PlaylistEntity WHERE listId = " + std::to_string(slashed) + ";") == 0);
        assert(deleteEnginePlaylistById(lib, slashed) == 0 && "by id: already gone, nothing left to delete");
        assert(throws([&] { addToEnginePlaylistById(lib, slashed, t1); }, "by id: write to a gone playlist"));

        // Delete by id takes the folder's children and leaves a namesake.
        const std::int64_t folderA = playlistId(idb, "IdFolder A", 0);
        assert(deleteEnginePlaylistById(lib, folderA) == 2);
        assert(scalar(idb, "SELECT count(*) FROM Playlist WHERE id = " + std::to_string(xInA) + ";") == 0);
        assert((engineTrackIdsInPlaylistById(lib, xInB) == std::vector<std::int64_t>{t1, t2}) && "namesake stays");

        // The resolver refuses none and two.
        assert(throws([&] { resolveEnginePlaylistId(lib, Titles{"IdFolder B", "No Such"}); }, "resolver: none (titles)"));
        assert(throws([&] { resolveEnginePlaylistId(lib, Titles{}); }, "resolver: no titles"));
        createEnginePlaylist(lib, Titles{"Twin", "Part"});
        {
            // The planted one the guard in createEnginePlaylist would refuse.
            auto d = djinterop::engine::load_database(lib);
            d.create_root_playlist("Twin/Part");
        }
        assert(enginePlaylistIdsAtPath(lib, "Twin/Part").size() == 2);
        // The titles tell the two apart.
        assert(resolveEnginePlaylistId(lib, Titles{"Twin/Part"}) != resolveEnginePlaylistId(lib, Titles{"Twin", "Part"}));
        const std::int64_t twinFlat = resolveEnginePlaylistId(lib, Titles{"Twin/Part"});
        assert(addToEnginePlaylistById(lib, twinFlat, t1) && "by id, the ambiguous spelling is written");
        // Rename one twin by id: the other twin spelling the new path or
        // the old one changes nothing about it.
        const std::int64_t twinKid = resolveEnginePlaylistId(lib, Titles{"Twin", "Part"});
        assert(renameEnginePlaylistById(lib, twinFlat, Titles{"Twin/Renamed"}, &notes));
        assert(playlistId(idb, "Twin/Renamed", 0) == twinFlat);
        assert(playlistId(idb, "Part", playlistId(idb, "Twin", 0)) == twinKid && "the namesake stays");
        assert(throws([&] { renameEnginePlaylistById(lib, twinFlat, Titles{"Twin/Part"}, &notes); },
                      "rename by id: back onto a spelling the folder chain holds"));
        assert(!renameEnginePlaylistById(lib, twinFlat, Titles{"Twin/Renamed"}, &notes) && "same titles: nothing to do");
        // A title that ends in "/" is one playlist: written and read by
        // id, never refused for an empty piece (#324).
        const std::int64_t warmup = createEnginePlaylist(lib, Titles{"Warmup/"});
        assert(resolveEnginePlaylistId(lib, Titles{"Warmup/"}) == warmup);
        assert((enginePlaylistIdsAtPath(lib, "Warmup/") == std::vector<std::int64_t>{warmup}));
        assert(insertIntoEnginePlaylistById(lib, warmup, t1, std::nullopt));
        assert(insertAtStartOfEnginePlaylistById(lib, warmup, t2));
        assert((engineTrackIdsInPlaylistById(lib, warmup) == std::vector<std::int64_t>{t2, t1}));
        assert(moveInEnginePlaylistById(lib, warmup, t2, t1));
        assert((engineTrackIdsInPlaylistById(lib, warmup) == std::vector<std::int64_t>{t1, t2}));
        assert(removeFromEnginePlaylistById(lib, warmup, t1));
        assert((engineTrackIdsInPlaylistById(lib, warmup) == std::vector<std::int64_t>{t2}));
        // A root "Id/Slash" moved into the folder "Twin" as "Slash": a
        // different place though the spelling "Id/Slash" is what a path says.
        createEnginePlaylist(lib, Titles{"Twin", "Id"});
        const std::int64_t idSlash = createEnginePlaylist(lib, Titles{"Id/Slash"});
        assert(renameEnginePlaylistById(lib, idSlash, Titles{"Twin", "Id", "Slash"}, &notes) && "a move, not a no-op");
        assert(playlistId(idb, "Slash", playlistId(idb, "Id", playlistId(idb, "Twin", 0))) == idSlash);
        // A sibling of the same title under the new parent is refused.
        assert(throws([&] { renameEnginePlaylistById(lib, twinFlat, Titles{"Twin", "Part"}, &notes); },
                      "rename by id: sibling has the title"));
        assert(deleteEnginePlaylistById(lib, twinFlat) == 1);
        assert(enginePlaylistIdsAtPath(lib, "Twin/Part").size() == 1);

        // The default guard stays (#347): without spellingMayRepeat a
        // playlist whose spelling another node already reads as is
        // refused ("Pin / Twin" at the top beside a folder "Pin " holding
        // " Twin"); with it, it is made, yet ';' and the same title twice
        // in one folder are still refused.
        const std::int64_t pinFlat = createEnginePlaylist(lib, Titles{"Pin / Twin"});
        assert(throws([&] { createEnginePlaylist(lib, Titles{"Pin ", " Twin"}); }, "default: a spelling twice"));
        assert(rows(idb, "SELECT id FROM Playlist WHERE title = 'Pin ';").empty() && "the refusal made nothing");
        const std::int64_t pinKid = createEnginePlaylist(lib, Titles{"Pin ", " Twin"}, /*spellingMayRepeat=*/true);
        assert(pinKid != pinFlat && pinKid == playlistId(idb, " Twin", playlistId(idb, "Pin ", 0)));
        assert(enginePlaylistIdsAtPath(lib, "Pin / Twin").size() == 2);
        assert(throws([&] { createEnginePlaylist(lib, Titles{"Pin ", " Twin"}, true); }, "flag: same title twice"));
        assert(throws([&] { createEnginePlaylist(lib, Titles{"Semi;colon"}, true); }, "flag: a ';'"));
        assert(throws([&] { createEnginePlaylist(lib, Titles{"Pin ", "Semi;colon"}, true); }, "flag: a ';' inside"));

        // "AC/DC" at the top and inside the folder "AC", beside "DC" there
        // (#324 slice 23a): made and renamed by titles and id, only the one
        // addressed changes; a ';' is still refused.
        const std::int64_t acDc = createEnginePlaylist(lib, Titles{"AC", "DC"});
        const std::int64_t ac = playlistId(idb, "AC", 0);
        const std::int64_t acDcTop = createEnginePlaylist(lib, Titles{"AC/DC"}, /*spellingMayRepeat=*/true);
        const std::int64_t acDcIn = createEnginePlaylist(lib, Titles{"AC", "AC/DC"}, /*spellingMayRepeat=*/true);
        assert(acDcTop == playlistId(idb, "AC/DC", 0) && acDcIn == playlistId(idb, "AC/DC", ac));
        assert(acDc == playlistId(idb, "DC", ac));
        assert(resolveEnginePlaylistId(lib, Titles{"AC/DC"}) == acDcTop);
        assert(resolveEnginePlaylistId(lib, Titles{"AC", "AC/DC"}) == acDcIn);
        assert(renameEnginePlaylistById(lib, acDcTop, Titles{"Back/In Black"}, &notes));
        assert(playlistId(idb, "Back/In Black", 0) == acDcTop);
        assert(playlistId(idb, "AC/DC", ac) == acDcIn && playlistId(idb, "DC", ac) == acDc);
        assert(renameEnginePlaylistById(lib, acDcIn, Titles{"AC", "Inside"}, &notes));
        assert(playlistId(idb, "Inside", ac) == acDcIn && playlistId(idb, "DC", ac) == acDc);
        assert(playlistId(idb, "Back/In Black", 0) == acDcTop);
        assert(renameEnginePlaylistById(lib, acDcIn, Titles{"AC", "AC/DC"}, &notes) && "renamed to it");
        assert(playlistId(idb, "AC/DC", ac) == acDcIn);
        assert(throws([&] { renameEnginePlaylistById(lib, acDcTop, Titles{"AC;DC"}, &notes); }, "rename: a ';'"));
        assert(throws([&] { createEnginePlaylist(lib, Titles{"AC", "AC;DC"}, true); }, "create: a ';'"));
        assert(playlistId(idb, "Back/In Black", 0) == acDcTop);
    }

    // #360, reworked: a folder Seabass made in an Engine library reads back
    // as a folder through the mark in Seabass's own side store on the stick
    // (never the Engine database), keyed by the playlist entity UUID and
    // carrying the row's title and parentListId, so a row that later takes
    // the id over does not match it. Reading never writes to the stick.
    {
        const fs::path marksStick = scratch / "marks360";
        fs::remove_all(marksStick);
        fs::create_directories(marksStick);
        const fs::path lib360Path = marksStick / "Engine Library";
        fs::copy(fixture / "engine", lib360Path, fs::copy_options::recursive);
        const std::string lib360 = pathToUtf8(lib360Path);
        const std::string db360 = pathToUtf8(lib360Path / "Database2" / "m.db");
        const std::string uuid = engineLibraryUuid(lib360);
        assert(!uuid.empty());
        // m.db as it was before any of this block wrote to it, to put back
        // the way an Undo Last Save or a restored backup puts it back
        // whole, sqlite_sequence included.
        const fs::path mdbBefore = scratch / "marks360-mdb-before";
        fs::remove_all(mdbBefore);
        fs::create_directories(mdbBefore);
        fs::copy(lib360Path / "Database2" / "m.db", mdbBefore / "m.db");
        // No mark: an empty playlist reads as a playlist, as the player
        // sees it too.
        const std::int64_t freshId = createEnginePlaylist(lib360, std::vector<std::string>{"Fresh"});
        std::int64_t reused = 0;
        assert(engineMarkedFolderIds(lib360).empty());
        assert(local::readEngineFolderMarks(marksStick, uuid).empty());
        {
            const auto infos = listEnginePlaylists(lib360);
            const auto found = std::find_if(infos.begin(), infos.end(),
                                           [](const auto &i) { return i.path == "Fresh"; });
            assert(found != infos.end() && !found->folder && !found->hasChildren && found->id == freshId);
            const auto ordered = listEnginePlaylistsInPlayerOrder(lib360);
            const auto foundO = std::find_if(ordered.begin(), ordered.end(),
                                             [](const auto &i) { return i.path == "Fresh"; });
            assert(foundO != ordered.end() && !foundO->folder && !foundO->hasChildren);
        }
        // The store writes a header line with the format version, then one
        // mark per line: <uuid>:<id>:<parentListId>:<title>. A title holding
        // ":" or a newline round-trips.
        const local::EngineFolderMark mark{uuid, freshId, 0, "Fresh"};
        assert(local::writeEngineFolderMarks(marksStick, uuid, {mark}));
        const fs::path marksFile = local::engineFolderMarksFile(marksStick, uuid);
        {
            std::ifstream in(marksFile, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            assert(text.rfind("seabass-engine-folder-marks\t1\n", 0) == 0);
            assert(text.find("\n" + uuid + ":" + std::to_string(freshId) + ":0:Fresh\n") != std::string::npos);
        }
        assert(local::readEngineFolderMarks(marksStick, uuid) == std::set<local::EngineFolderMark>{mark});
        assert(local::writeEngineFolderMarks(marksStick, uuid, {local::EngineFolderMark{uuid, freshId, 0, "Odd:\nName"}}));
        assert((local::readEngineFolderMarks(marksStick, uuid)
                == std::set<local::EngineFolderMark>{local::EngineFolderMark{uuid, freshId, 0, "Odd:\nName"}}));
        assert(local::writeEngineFolderMarks(marksStick, uuid, {mark}));
        assert(local::readEngineFolderMarks(marksStick, uuid) == std::set<local::EngineFolderMark>{mark});
        // The mark applies: both listings read the empty row as a folder.
        assert(engineMarkedFolderIds(lib360) == std::set<std::int64_t>{freshId});
        {
            const auto infos = listEnginePlaylists(lib360);
            const auto found = std::find_if(infos.begin(), infos.end(),
                                           [](const auto &i) { return i.path == "Fresh"; });
            assert(found != infos.end() && found->folder && !found->hasChildren && "marked: a folder, no child needed");
            const auto ordered = listEnginePlaylistsInPlayerOrder(lib360);
            const auto foundO = std::find_if(ordered.begin(), ordered.end(),
                                             [](const auto &i) { return i.path == "Fresh"; });
            assert(foundO != ordered.end() && foundO->folder && !foundO->hasChildren);
        }
        // Reading never writes: the store file is left byte for byte and
        // with its mtime, whatever the rows hold. A marked row that gained
        // tracks is a playlist again on the read, and its mark is NOT dropped
        // from the file -- only a save drops it.
        {
            using namespace std::chrono;
            const fs::path file = local::engineFolderMarksFile(marksStick, uuid);
            std::ifstream in(file, std::ios::binary);
            const std::string before((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            infrastructure::setLastWriteTime(file, infrastructure::toFileClock(sys_seconds{seconds{1700000000}}));
            const auto stamp = infrastructure::lastWriteTime(file);
            const std::int64_t trackId = static_cast<std::int64_t>(scalar(db360, "SELECT id FROM Track LIMIT 1;"));
            insertIntoEnginePlaylistById(lib360, resolveEnginePlaylistId(lib360, std::vector<std::string>{"Fresh"}), trackId, std::nullopt);
            for (int round = 0; round < 3; ++round) {  // a red check of times repeats
                (void)listEnginePlaylists(lib360);
                (void)listEnginePlaylistsInPlayerOrder(lib360);
                (void)engineMarkedFolderIds(lib360);
                std::ifstream in2(file, std::ios::binary);
                const std::string after((std::istreambuf_iterator<char>(in2)), std::istreambuf_iterator<char>());
                assert(after == before && "listing wrote nothing: the file is byte for byte the same");
                assert(infrastructure::lastWriteTime(file) == stamp && "listing wrote nothing: the mtime is the same");
            }
            {
                const auto infos = listEnginePlaylists(lib360);
                const auto found = std::find_if(infos.begin(), infos.end(),
                                               [](const auto &i) { return i.path == "Fresh"; });
                assert(found != infos.end() && !found->folder && "a row with tracks is not a folder when read");
                assert(engineMarkedFolderIds(lib360).empty());
                assert(local::readEngineFolderMarks(marksStick, uuid) == std::set<local::EngineFolderMark>{mark}
                       && "the mark is still in the store: only a save drops it");
            }
            (void)removeFromEnginePlaylistById(lib360, freshId, trackId);
            // The row is empty again: the mark matches and it is a folder
            // again, still without any write.
            assert(engineMarkedFolderIds(lib360) == std::set<std::int64_t>{freshId});
        }
        // A reused id is not a folder: the mark names the row's title and
        // parent, and a new row that took the id over does not match.
        {
            assert(renameEnginePlaylistById(lib360, resolveEnginePlaylistId(lib360, std::vector<std::string>{"Fresh"}), std::vector<std::string>{"Taken Over"}));
            assert(engineMarkedFolderIds(lib360).empty() && "the row's title moved on: the mark no longer matches");
            {
                const auto infos = listEnginePlaylists(lib360);
                const auto found = std::find_if(infos.begin(), infos.end(),
                                               [](const auto &i) { return i.path == "Taken Over"; });
                assert(found != infos.end() && !found->folder && "a renamed row is not read as a folder through a stale mark");
            }
            // m.db goes back whole, the way an Undo Last Save or a Manage
            // Backups restore of an older m.db puts it back (the marks file
            // is not in that record when it predates the folder's save): the
            // row is gone, the sequence with it, and the mark is still in the
            // file.
            for (const char *side : {"m.db", "m.db-wal", "m.db-shm", "m.db-journal"}) {
                std::error_code ec;
                fs::remove(lib360Path / "Database2" / side, ec);
            }
            fs::copy(mdbBefore / "m.db", lib360Path / "Database2" / "m.db");
            assert(scalar(db360, "SELECT count(*) FROM Playlist WHERE id = " + std::to_string(freshId) + ";") == 0);
            assert(engineMarkedFolderIds(lib360).empty());
            assert(local::readEngineFolderMarks(marksStick, uuid) == std::set<local::EngineFolderMark>{mark});
            // The next playlist made takes the id over (sqlite_sequence went
            // back with the restore): not a folder.
            reused = createEnginePlaylist(lib360, std::vector<std::string>{"Reused"});
            assert(reused == freshId && "the id was reused, the case the mark must survive");
            assert(engineMarkedFolderIds(lib360).empty() && "a reused id is not a folder");
            {
                const auto infos = listEnginePlaylists(lib360);
                const auto found = std::find_if(infos.begin(), infos.end(),
                                               [](const auto &i) { return i.path == "Reused"; });
                assert(found != infos.end() && !found->folder && found->id == reused
                       && "the new playlist with the reused id reads as a playlist, not a folder");
            }
        }
        // "Cannot read" is an error, different from "no file": garbage, an
        // empty file, and a newer version all throw, and the read paths
        // (listings) take them as no marks without writing anything.
        {
            const fs::path file = local::engineFolderMarksFile(marksStick, uuid);
            auto writeText = [&](const std::string &text) {
                std::ofstream out(file, std::ios::binary | std::ios::trunc);
                out << text;
            };
            writeText("garbage, no header\n" + uuid + ":" + std::to_string(reused) + ":0:Reused\n");
            bool threw = false;
            try {
                (void)local::readEngineFolderMarks(marksStick, uuid);
            } catch (const local::EngineFolderMarksError &e) {
                threw = true;
                assert(std::string(e.what()).find("not a folder-marks file") != std::string::npos);
            }
            assert(threw && "garbage is an error, not an empty set");
            assert(local::readEngineFolderMarksOrEmpty(marksStick, uuid).empty());
            // The listings go on and write nothing.
            using namespace std::chrono;
            infrastructure::setLastWriteTime(file, infrastructure::toFileClock(sys_seconds{seconds{1700000100}}));
            const auto stamp = infrastructure::lastWriteTime(file);
            std::ifstream in(file, std::ios::binary);
            const std::string before((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();  // Windows will not delete a file that is still open (the remove below)
            (void)listEnginePlaylists(lib360);
            (void)listEnginePlaylistsInPlayerOrder(lib360);
            std::ifstream in2(file, std::ios::binary);
            const std::string after((std::istreambuf_iterator<char>(in2)), std::istreambuf_iterator<char>());
            in2.close();
            assert(after == before && infrastructure::lastWriteTime(file) == stamp
                   && "a store that cannot be read is left alone by the read paths");
            assert(engineMarkedFolderIds(lib360).empty());
            // A newer version: refused with a message that says so.
            writeText("seabass-engine-folder-marks\t99\n");
            threw = false;
            try {
                (void)local::readEngineFolderMarks(marksStick, uuid);
            } catch (const local::EngineFolderMarksError &e) {
                threw = true;
                assert(std::string(e.what()).find("newer than this build reads") != std::string::npos);
            }
            assert(threw && "a newer version is refused with a clear message");
            // An empty file is not a store this build wrote either.
            writeText("");
            threw = false;
            try {
                (void)local::readEngineFolderMarks(marksStick, uuid);
            } catch (const local::EngineFolderMarksError &) {
                threw = true;
            }
            assert(threw && "an empty file is garbage, not an empty set");
            // A bad mark line under a good header is garbage too.
            writeText("seabass-engine-folder-marks\t1\nnot a mark\n");
            threw = false;
            try {
                (void)local::readEngineFolderMarks(marksStick, uuid);
            } catch (const local::EngineFolderMarksError &) {
                threw = true;
            }
            assert(threw && "a line that is not a mark is garbage");
            // No file again: an empty set, no error.
            fs::remove(file);
            assert(local::readEngineFolderMarks(marksStick, uuid).empty());
            assert(local::readEngineFolderMarksOrEmpty(marksStick, uuid).empty());
        }
        // Writing no marks removes the file.
        {
            const local::EngineFolderMark m{uuid, reused, 0, "Reused"};
            assert(local::writeEngineFolderMarks(marksStick, uuid, {m}));
            assert(fs::exists(local::engineFolderMarksFile(marksStick, uuid)));
            assert(local::writeEngineFolderMarks(marksStick, uuid, {}));
            assert(!fs::exists(local::engineFolderMarksFile(marksStick, uuid)) && "the file goes with the last mark");
        }
    }

    // --- an Engine 1.x library: m.db at the top of its folder, no Database2
    // The layout the reader finds as well: the listings must open that
    // top-level m.db, so the playlists are listed with their ids, and a
    // folder mark in the side store applies there too. Built here with
    // libdjinterop's own 1.x schema.
    {
        const fs::path v1stick = scratch / "v1stick";
        fs::remove_all(v1stick);
        const fs::path v1lib = v1stick / "Engine Library";
        fs::create_directories(v1lib);
        {
            auto db = djinterop::engine::create_database(pathToUtf8(v1lib),
                                                        djinterop::engine::engine_schema::schema_1_18_0_os);
            db.create_root_playlist("One");
            db.create_root_playlist("Two");
            djinterop::track_snapshot s;
            s.relative_path = "../Contents/a.mp3";
            const auto t = db.create_track(s);
            db.root_playlist_by_name("One")->add_track_back(t);
        }
        const std::string lib1 = pathToUtf8(v1lib);
        const std::string v1db = pathToUtf8(v1lib / "m.db");
        assert(fs::exists(v1lib / "m.db") && !fs::exists(v1lib / "Database2" / "m.db"));
        // The player-order listing lists both playlists, with the ids m.db
        // holds for them.
        const auto ordered = listEnginePlaylistsInPlayerOrder(lib1);
        std::map<std::string, domain::EnginePlaylistInfo> byPath;
        for (const auto &info : ordered) {
            byPath[info.path] = info;
        }
        const std::int64_t oneId = scalar(v1db, "SELECT id FROM Playlist WHERE title = 'One';");
        const std::int64_t twoId = scalar(v1db, "SELECT id FROM Playlist WHERE title = 'Two';");
        assert(oneId > 0 && twoId > 0 && oneId != twoId);
        assert(byPath.size() == 2 && "both playlists of the 1.x library are listed");
        assert(byPath.count("One") == 1 && byPath.at("One").id == oneId && !byPath.at("One").folder);
        assert(byPath.count("Two") == 1 && byPath.at("Two").id == twoId && !byPath.at("Two").folder);
        // The library's uuid reads from the top-level m.db, so the side
        // store is keyed as on any other stick.
        const std::string uuid1 = engineLibraryUuid(lib1);
        assert(!uuid1.empty());
        // A mark applies there too: "Two" reads as a folder through it.
        assert(local::writeEngineFolderMarks(v1stick, uuid1, {local::EngineFolderMark{uuid1, twoId, 0, "Two"}}));
        assert(engineMarkedFolderIds(lib1) == std::set<std::int64_t>{twoId});
        const auto marked = listEnginePlaylistsInPlayerOrder(lib1);
        const auto two = std::find_if(marked.begin(), marked.end(), [](const auto &i) { return i.path == "Two"; });
        assert(two != marked.end() && two->id == twoId && two->folder && !two->hasChildren
               && "a marked empty row of a 1.x library reads as a folder");
        const auto one = std::find_if(marked.begin(), marked.end(), [](const auto &i) { return i.path == "One"; });
        assert(one != marked.end() && !one->folder);
        // A 1.x row that holds tracks is a playlist even when marked (the
        // read never writes: the mark stays in the file, it just stops
        // applying).
        {
            auto db = djinterop::engine::load_database(lib1);
            djinterop::track_snapshot s;
            s.relative_path = "../Contents/b.mp3";
            const auto t = db.create_track(s);
            db.root_playlist_by_name("Two")->add_track_back(t);
        }
        assert(engineMarkedFolderIds(lib1).empty() && "a 1.x row with tracks is not a folder");
        assert((local::readEngineFolderMarks(v1stick, uuid1)
                == std::set<local::EngineFolderMark>{local::EngineFolderMark{uuid1, twoId, 0, "Two"}})
               && "the read did not write the store");
    }

    // #384: one level's chain relinked in one transaction.
    {
        const fs::path freshPath = scratch / "reorder" / "Engine Library";
        fs::create_directories(freshPath.parent_path());
        const std::string fresh = pathToUtf8(freshPath);
        const std::string fdb = pathToUtf8(freshPath / "Database2" / "m.db");
        {
            auto made = djinterop::engine::create_database(fresh);
            auto f = made.create_root_playlist("F");
            auto a = f.create_sub_playlist("A");
            auto b = f.create_sub_playlist("B/slash");
            auto c = f.create_sub_playlist("C");
            made.create_root_playlist("Top");
            djinterop::track_snapshot s;
            s.relative_path = "../Contents/x.mp3";
            const auto x = made.create_track(s);
            s.relative_path = "../Contents/y.mp3";
            const auto y = made.create_track(s);
            a.add_track_back(x);
            a.add_track_back(y);
            c.add_track_back(y);
        }
        const auto idOf = [&](const std::vector<std::string> &titles) {
            const auto ids = enginePlaylistIdsByTitles(fresh, titles);
            assert(ids.size() == 1);
            return ids.front();
        };
        const std::int64_t fId = idOf({"F"});
        const std::int64_t aId = idOf({"F", "A"});
        const std::int64_t bId = idOf({"F", "B/slash"});
        const std::int64_t cId = idOf({"F", "C"});
        const std::int64_t topId = idOf({"Top"});
        const auto order = [&](std::int64_t parent) {
            std::vector<std::int64_t> ids;
            const auto children = engineChildrenInOrder(fresh, parent);
            assert(children && "the chain walks");
            for (const auto &child : *children) {
                ids.push_back(child.id);
            }
            return ids;
        };
        const auto bytes = [&] {
            std::ifstream in(freshPath / "Database2" / "m.db", std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        };
        assert((order(fId) == std::vector<std::int64_t>{aId, bId, cId}));
        assert((order(0) == std::vector<std::int64_t>{fId, topId}));
        const auto entriesBefore = entryChains(fdb);

        assert(reorderEnginePlaylistSiblings(fresh, fId, {cId, aId, bId}) && "a new order is written");
        assert((order(fId) == std::vector<std::int64_t>{cId, aId, bId}) && "the level reads back in the new order");
        assert((order(0) == std::vector<std::int64_t>{fId, topId}) && "the other level is as it was");
        assert(entryChains(fdb) == entriesBefore && "no entry moved");
        assert(text(fdb, "PRAGMA integrity_check;") == "ok");
        assert(scalar(fdb, "SELECT count(*) FROM Playlist WHERE nextListId < 0;") == 0);
        const auto titlesOfB = enginePlaylistTitlesOfId(fresh, bId);
        assert((titlesOfB == std::vector<std::string>{"F", "B/slash"}) && "titles and parent stay");

        // The same order again: nothing written.
        const std::string written = bytes();
        assert(!reorderEnginePlaylistSiblings(fresh, fId, {cId, aId, bId}) && "already that order");
        assert(bytes() == written && "nothing written for an order that is that already");

        // Anything but exactly the level: refused, nothing written.
        for (const std::vector<std::int64_t> &wrong : {std::vector<std::int64_t>{cId, aId},
                                                       std::vector<std::int64_t>{cId, aId, bId, topId},
                                                       std::vector<std::int64_t>{cId, aId, aId}}) {
            bool refused = false;
            try {
                reorderEnginePlaylistSiblings(fresh, fId, wrong);
            } catch (const std::invalid_argument &) {
                refused = true;
            }
            assert(refused && "an order that is not exactly the level is refused");
            assert(bytes() == written && "a refused order writes nothing");
        }

        // A failure at each step of the relink (1: every link detached, 2
        // to 4: each link set): the whole relink goes back, m.db is byte
        // for byte as it was and its chain walks.
        for (int failAt = 1; failAt <= 4; ++failAt) {
            int reached = 0;
            engineRelinkStepForTesting() = [&](int step) {
                reached = step;
                if (step == failAt) {
                    throw std::runtime_error("injected failure");
                }
            };
            bool failed = false;
            try {
                reorderEnginePlaylistSiblings(fresh, fId, {bId, cId, aId});
            } catch (const std::runtime_error &e) {
                failed = std::string(e.what()) == "injected failure";
            }
            engineRelinkStepForTesting() = nullptr;
            assert(failed && reached == failAt && "the injected failure stops the relink at its step");
            assert(bytes() == written && "a relink that fails halfway leaves m.db as it was");
            assert((order(fId) == std::vector<std::int64_t>{cId, aId, bId}) && "the chain still walks, in its old order");
        }

        // Reversed (C,A,B to B,A,C): B's new link to A is set while C's
        // old one still points there, so without every link detached first
        // UNIQUE (parentListId, nextListId) refuses the relink.
        assert(reorderEnginePlaylistSiblings(fresh, fId, {bId, aId, cId}) && "a reversed order is written");
        assert((order(fId) == std::vector<std::int64_t>{bId, aId, cId}) && "the reversed level reads back");
        assert(entryChains(fdb) == entriesBefore && "no entry moved in the reversal");
        assert(scalar(fdb, "SELECT count(*) FROM Playlist WHERE nextListId < 0;") == 0);

        // A broken chain: B points at itself, so A heads a chain that
        // never reaches B.
        assert(exec(fdb, "UPDATE Playlist SET nextListId = " + std::to_string(bId) + " WHERE id = "
                             + std::to_string(bId) + ";"));
        assert(!engineChildrenInOrder(fresh, fId) && "a chain with a loop does not walk");
        const std::string broken = bytes();
        bool threw = false;
        try {
            reorderEnginePlaylistSiblings(fresh, fId, {aId, bId, cId});
        } catch (const std::runtime_error &) {
            threw = true;
        }
        assert(threw && "a broken chain is refused");
        assert(bytes() == broken && "nothing is written over a broken chain");
        std::cout << "reorderEnginePlaylistSiblings: relinked, refused, rolled back" << std::endl;
    }

    std::cout << "engine_playlists_test: all passed\n";
    return 0;
}
