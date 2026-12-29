// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// domain::adoptAgreed (#457): how a save of Seabass's own moves the record
// of the last rekordbox export on, item by item, to what both libraries
// have. Every case is rekordbox before and after the save, Engine after it,
// and the record as it has to be then.

#include "domain/rekordbox_baseline.hpp"

#include <cassert>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace seabass::domain;

namespace
{

struct List
{
    std::uint32_t id;
    std::uint32_t parent;
    std::string path;
    std::vector<std::string> members;
    bool folder = false;
};

RekordboxBaseline side(const std::vector<std::string> &tracks, const std::vector<List> &lists)
{
    RekordboxBaseline out;
    for (const auto &key : tracks) {
        BaselineTrack track;
        track.pathKey = key;
        out.tracks.push_back(track);
    }
    for (const auto &list : lists) {
        BaselinePlaylist playlist;
        playlist.id = list.id;
        playlist.parentId = list.parent;
        playlist.path = list.path;
        playlist.members = list.members;
        playlist.folder = list.folder;
        out.playlists.push_back(playlist);
    }
    return out;
}

EngineAfterSave engineAs(const RekordboxBaseline &side)
{
    EngineAfterSave out;
    for (const auto &track : side.tracks) {
        out.tracks[track.pathKey] = {track.rating, track.comment, 1};
    }
    for (const auto &playlist : side.playlists) {
        out.playlists[playlist.path] = {playlist.folder, 1, playlist.members, {}};
    }
    return out;
}

// Engine after a save into both that found the two alike as `before`.
EngineAfterSave savedInBoth(const RekordboxBaseline &before, const RekordboxBaseline &after)
{
    EngineAfterSave out = engineAs(after);
    for (auto &[path, node] : out.playlists) {
        const BaselinePlaylist *was = before.findPlaylistByPath(path);
        node.putHereBySave = !was || was->id != after.findPlaylistByPath(path)->id;
    }
    return out;
}

std::string text(const RekordboxBaseline &side)
{
    std::string out;
    for (const auto &track : side.tracks) {
        out += track.pathKey + " ";
    }
    std::map<std::uint32_t, std::string> lists;
    for (const auto &playlist : side.playlists) {
        std::string line = "| " + std::to_string(playlist.id) + "<" + std::to_string(playlist.parentId) + " "
            + playlist.path + (playlist.folder ? "/" : "") + ":";
        for (const auto &key : playlist.members) {
            line += " " + key;
        }
        lists[playlist.id] = line + " ";
    }
    for (const auto &[id, line] : lists) {
        out += line;
    }
    return out;
}

void check(const char *name, RekordboxBaseline record, const RekordboxBaseline &before, const RekordboxBaseline &after,
           const EngineAfterSave &engine, const RekordboxBaseline &want, const std::vector<std::string> &left = {})
{
    const std::string was = text(record);
    const AdoptedChanges result = adoptAgreed(record, before, after, engine);
    // A record that changed says so in the count: a save over a record that is
    // not current writes it only then.
    const bool counted = text(record) == was || result.taken > 0;
    if (text(record) != text(want) || result.left != left || !counted) {
        std::cerr << name << "\n  got  " << text(record) << "\n  want " << text(want) << "\n  left";
        for (const auto &key : result.left) {
            std::cerr << " " << key;
        }
        std::cerr << "\n  taken " << result.taken << "\n";
    }
    assert(text(record) == text(want));
    assert(result.left == left);
    assert(counted);
}

const std::vector<std::string> T = {"a", "b", "c", "d"};

void testBothSides()
{
    const auto base = side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}});
    const auto both = [&](const char *name, const RekordboxBaseline &after) {
        check(name, base, base, after, savedInBoth(base, after), after);
    };
    both("nothing", base);
    both("made", side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}, {4, 2, "F/New", {"b", "a"}}}));
    both("a folder made with a list in it",
         side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}, {4, 5, "G/New", {"a"}}, {5, 0, "G", {}, true}}));
    both("deleted", side(T, {{2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("a folder deleted with what is in it", side(T, {{1, 0, "L", {"a", "b", "c"}}}));
    both("renamed", side(T, {{1, 0, "M", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("a folder renamed", side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "G", {}, true}, {3, 2, "G/In", {"d"}}}));
    both("moved into a folder", side(T, {{1, 2, "F/L", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("a title with a slash", side(T, {{1, 0, "M/N", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("two swapped names", side(T, {{1, 0, "F", {"a", "b", "c"}}, {2, 0, "L", {}, true}, {3, 2, "L/In", {"d"}}}));
    both("added in the middle", side(T, {{1, 0, "L", {"a", "d", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("added first", side(T, {{1, 0, "L", {"d", "a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("removed", side(T, {{1, 0, "L", {"a", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("reordered", side(T, {{1, 0, "L", {"c", "a", "b"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("removed, added and reordered", side(T, {{1, 0, "L", {"c", "d", "a"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    // export.pdb gives a deleted playlist's id to the next one made.
    both("deleted, and its id made anew", side(T, {{1, 0, "New", {"d"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("a track imported into a list",
         side({"a", "b", "c", "d", "e"}, {{1, 0, "L", {"a", "b", "c", "e"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    both("a track gone", side({"a", "b", "d"}, {{1, 0, "L", {"a", "b"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
}

// What reached rekordbox alone is still to be synced.
void testRekordboxOnly()
{
    const auto base = side(T, {{1, 0, "L", {"a", "b"}}});
    const auto only = [&](const char *name, const RekordboxBaseline &after, const std::vector<std::string> &left) {
        check(name, base, base, after, engineAs(base), base, left);
    };
    only("made", side(T, {{1, 0, "L", {"a", "b"}}, {2, 0, "New", {"a"}}}), {"playlist:2"});
    only("deleted", side(T, {}), {"playlist:1"});
    only("renamed", side(T, {{1, 0, "M", {"a", "b"}}}), {"playlist:1"});
    only("added", side(T, {{1, 0, "L", {"a", "b", "c"}}}), {"member:1:c"});
    only("removed", side(T, {{1, 0, "L", {"a"}}}), {"member:1:b"});
    only("reordered", side(T, {{1, 0, "L", {"b", "a"}}}), {"order:1"});
    only("imported", side({"a", "b", "c", "d", "e"}, {{1, 0, "L", {"a", "b", "e"}}}), {"track:e", "member:1:e"});
    only("a track gone", side({"b", "c", "d"}, {{1, 0, "L", {"b"}}}), {"member:1:a", "track:a"});

    // Two of the name in Engine: which one the save meant is not known.
    const auto after = side(T, {{1, 0, "L", {"a", "b"}}, {2, 0, "New", {}}});
    auto twins = engineAs(after);
    twins.playlists["New"].count = 2;
    check("a twin", base, base, after, twins, base, {"playlist:2"});
}

// rekordbox changed the same playlist before the save: that stays open.
void testWaitingRekordboxChange()
{
    const auto record = side(T, {{1, 0, "L", {"a", "b"}}});
    // rekordbox added c; Seabass then adds d in both.
    check("an added track waits", record, side(T, {{1, 0, "L", {"a", "c", "b"}}}),
          side(T, {{1, 0, "L", {"a", "c", "d", "b"}}}), engineAs(side(T, {{1, 0, "L", {"a", "d", "b"}}})),
          side(T, {{1, 0, "L", {"a", "d", "b"}}}), {"member:1:c"});
    // rekordbox renamed L; Seabass then adds d in both, by whatever name.
    check("a rename waits", record, side(T, {{1, 0, "M", {"a", "b"}}}), side(T, {{1, 0, "M", {"a", "b", "d"}}}),
          engineAs(side(T, {{1, 0, "L", {"a", "b", "d"}}})), side(T, {{1, 0, "L", {"a", "b", "d"}}}), {"playlist:1"});
    // rekordbox renamed L; Seabass then renames it once more, in both.
    const auto renamedTwice = side(T, {{1, 0, "N", {"a", "b"}}});
    check("a rename over a rename", record, side(T, {{1, 0, "M", {"a", "b"}}}), side(T, {{1, 0, "N", {"a", "b"}}}),
          engineAs(renamedTwice), renamedTwice);
    // rekordbox reordered; Seabass then moves one more, in both.
    check("an order over an order", side(T, {{1, 0, "L", {"a", "b", "c"}}}), side(T, {{1, 0, "L", {"b", "a", "c"}}}),
          side(T, {{1, 0, "L", {"c", "b", "a"}}}), engineAs(side(T, {{1, 0, "L", {"c", "b", "a"}}})),
          side(T, {{1, 0, "L", {"c", "b", "a"}}}));
    // rekordbox renamed the folder; Seabass then renames the list in it.
    check("the folder's rename waits", side(T, {{1, 0, "F", {}, true}, {2, 1, "F/L", {"a"}}}),
          side(T, {{1, 0, "G", {}, true}, {2, 1, "G/L", {"a"}}}), side(T, {{1, 0, "G", {}, true}, {2, 1, "G/M", {"a"}}}),
          engineAs(side(T, {{1, 0, "F", {}, true}, {2, 1, "F/M", {"a"}}})),
          side(T, {{1, 0, "F", {}, true}, {2, 1, "F/M", {"a"}}}), {"playlist:1"});
    // rekordbox deleted 1; Seabass makes another that gets its id.
    check("a reused id waits", record, side(T, {}), side(T, {{1, 0, "New", {}}}),
          engineAs(side(T, {{1, 0, "L", {"a", "b"}}, {2, 0, "New", {}}})), record, {"playlist:1"});
    // A track rekordbox added earlier, everything else untouched.
    check("an import waits", side({"a"}, {}), side({"a", "b"}, {}), side({"a", "b"}, {{1, 0, "New", {"a", "b"}}}),
          savedInBoth(side({"a"}, {}), side({"a"}, {{1, 0, "New", {"a"}}})), side({"a"}, {{1, 0, "New", {"a"}}}),
          {"track:b", "member:1:b"});
}

// A save that leaves export.pdb alone: rekordbox before is rekordbox after.
void still(const char *name, const RekordboxBaseline &record, const RekordboxBaseline &rekordbox,
           const EngineAfterSave &engine, const RekordboxBaseline &want, const std::vector<std::string> &left = {})
{
    check(name, record, rekordbox, rekordbox, engine, want, left);
}

// One edit in two saves, rekordbox's half first: with Engine's the two are
// alike, and so is the record.
void testInTwoSaves()
{
    const auto base = side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}});
    const auto split = [&](const char *name, const RekordboxBaseline &after) {
        still(name, base, after, engineAs(after), after);
        // Engine's half first: rekordbox's is then the save's own.
        check(name, base, base, after, engineAs(after), after);
        // Engine's half alone is Engine's own.
        still(name, base, base, engineAs(after), base);
    };
    split("removed", side(T, {{1, 0, "L", {"a", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    split("added", side(T, {{1, 0, "L", {"a", "d", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    split("reordered", side(T, {{1, 0, "L", {"c", "a", "b"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    split("renamed", side(T, {{1, 0, "M", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    split("a folder renamed", side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "G", {}, true}, {3, 2, "G/In", {"d"}}}));
    split("deleted", side(T, {{2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    split("made", side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}, {4, 2, "F/New", {"b", "a"}}}));
    split("tracks straight into a folder", side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "F", {"a"}}, {3, 2, "F/In", {"d"}}}));
    split("a track gone", side({"a", "b", "d"}, {{1, 0, "L", {"a", "b"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}}));
    // A folder here, whose tracks only a newer Seabass reads: no word that
    // they are out of it (testNewerRecord).
    const auto straight = side(T, {{2, 0, "F", {"a"}}, {3, 2, "F/In", {"d"}}});
    const auto folder = side(T, {{2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}});
    still("a folder a newer one recorded with tracks", straight, folder, engineAs(folder), straight);
    auto marked = engineAs(straight);
    marked.playlists["F"].folder = true;
    still("a list that reads as a folder in Engine", folder, straight, marked, straight);
}

// What both have does not say enough: it stays open.
void testNotClear()
{
    const auto record = side(T, {{1, 0, "L", {"a", "b"}}});
    // Two of the name in Engine: neither members nor order move on.
    for (const auto &now : {side(T, {{1, 0, "L", {"a", "b", "c"}}}), side(T, {{1, 0, "L", {"b", "a"}}}),
                            side(T, {{1, 0, "L", {"a"}}})}) {
        auto twins = engineAs(now);
        twins.playlists["L"].count = 2;
        const bool added = now.playlists[0].members.size() == 3;
        const bool removed = now.playlists[0].members.size() == 1;
        still("two in Engine", record, now, twins, record,
              {added ? "member:1:c" : removed ? "member:1:b" : "order:1"});
        // One, by another title that reads the same (#324).
        auto other = engineAs(now);
        other.playlists["L"].titles = {"Another"};
        still("another in Engine", record, now, other, record,
              {added ? "member:1:c" : removed ? "member:1:b" : "order:1"});
        other.playlists["L"].titles = {"L"};
        still("by its title", record, now, other, now);
    }
    // Two rows of the file in Engine, to Clean Up first.
    const auto with = side(T, {{1, 0, "L", {"a", "b", "c"}}});
    auto twice = engineAs(with);
    twice.tracks["c"].rows = 2;
    still("two rows of a file", record, with, twice, record, {"member:1:c"});
    const auto e = side({"a", "b", "c", "d", "e"}, {{1, 0, "L", {"a", "b"}}});
    twice = engineAs(e);
    twice.tracks["e"].rows = 2;
    still("a new track of two rows", record, e, twice, record, {"track:e"});
    // Not on the stick yet, so not in Engine.
    still("a track Engine lacks", record, side({"a", "b", "c", "d", "e"}, {{1, 0, "L", {"a", "b", "e"}}}),
          engineAs(record), record, {"track:e", "member:1:e"});

    // Two names swapped in rekordbox alone: Engine has something at both.
    const auto two = side(T, {{1, 0, "L", {"a", "b"}}, {2, 0, "M", {"c"}}});
    const auto swapped = side(T, {{1, 0, "M", {"a", "b"}}, {2, 0, "L", {"c"}}});
    still("names swapped", two, swapped, engineAs(two), two, {"playlist:1", "playlist:2"});
    still("names swapped in both", two, swapped, engineAs(swapped), swapped);
    const auto folders = side(T, {{1, 0, "F", {}, true}, {2, 1, "F/L", {"a"}}, {3, 0, "G", {}, true}, {4, 3, "G/L", {"b"}}});
    still("folders swapped", folders,
          side(T, {{1, 0, "G", {}, true}, {2, 1, "G/L", {"a"}}, {3, 0, "F", {}, true}, {4, 3, "F/L", {"b"}}}),
          engineAs(folders), folders, {"playlist:1", "playlist:3"});
    // Deleted, and another made under its name: Engine still has the old.
    still("made anew under the name", record, side(T, {{5, 0, "L", {"c"}}}), engineAs(record), record,
          {"playlist:5", "playlist:1"});
    // The same two by a save into rekordbox alone: its own changes, and
    // Engine still has the old state.
    check("names swapped by the save", two, two, swapped, engineAs(two), two, {"playlist:1", "playlist:2"});
    const auto three = side(T, {{1, 0, "L", {"a", "b"}}, {2, 0, "M", {"c"}}, {3, 0, "X", {"d"}}});
    const auto turned = side(T, {{1, 0, "X", {"a", "b"}}, {2, 0, "L", {"c"}}, {3, 0, "M", {"d"}}});
    check("three names turned by the save", three, three, turned, engineAs(three), three,
          {"playlist:1", "playlist:2", "playlist:3"});
    const auto anew = side(T, {{5, 0, "L", {"c"}}});
    check("made anew by the save", record, record, anew, engineAs(record), record, {"playlist:5", "playlist:1"});
    check("made where Engine has one", side(T, {}), side(T, {}), anew, engineAs(record), side(T, {}), {"playlist:5"});
    // Into both: Engine's at the path is the save's too, whatever another
    // difference in the list.
    auto put = engineAs(side(T, {{5, 0, "L", {"c", "d"}}}));
    put.playlists["L"].putHereBySave = true;
    check("made anew in both", record, record, anew, put, anew);
    auto turnedBoth = engineAs(turned);
    turnedBoth.playlists["X"].members = {"a", "b", "d"};
    turnedBoth.playlists["L"].members = {"c", "d"};
    turnedBoth.playlists["M"].members = {"d", "a"};
    for (auto &[path, node] : turnedBoth.playlists) {
        node.putHereBySave = true;
    }
    check("three names turned in both", three, three, turned, turnedBoth, turned);
    // Each library's own new one of the name.
    still("two new ones of a name", side(T, {}), side(T, {{1, 0, "New", {"a", "b"}}}),
          engineAs(side(T, {{1, 0, "New", {"a", "c"}}})), side(T, {}), {"playlist:1"});
    // Only the name open: what both have in the list goes in.
    still("a name open", record, side(T, {{1, 0, "New", {"a"}}}), engineAs(side(T, {{1, 0, "L", {"a"}}})),
          side(T, {{1, 0, "L", {"a"}}}), {"playlist:1"});
    // The name open and the lists still sharing a track: the same playlist,
    // so each item both have goes in, with another one open beside it.
    still("in an open one", side(T, {{1, 0, "L", {"a", "b", "c"}}}), side(T, {{1, 0, "New", {"c", "a", "d"}}}),
          engineAs(side(T, {{1, 0, "L", {"c", "a", "d", "b"}}})), side(T, {{1, 0, "L", {"c", "b", "a", "d"}}}),
          {"playlist:1", "member:1:b"});
    still("in an open one, gone from both", side(T, {{1, 0, "L", {"a", "b", "c"}}}), side(T, {{1, 0, "New", {"a", "c"}}}),
          engineAs(side(T, {{1, 0, "L", {"a", "c", "d"}}})), side(T, {{1, 0, "L", {"a", "c"}}}), {"playlist:1"});
    // None shared: another playlist by the planner's own measure, unless
    // Engine's has the very same list.
    still("none shared", side(T, {{1, 0, "L", {"a", "b"}}}), side(T, {{1, 0, "New", {"c", "d"}}}),
          engineAs(side(T, {{1, 0, "L", {"a", "c"}}})), side(T, {{1, 0, "L", {"a", "b"}}}),
          {"playlist:1", "member:1:a", "member:1:b", "member:1:c", "member:1:d"});
    still("none shared, both alike", side(T, {{1, 0, "L", {"a", "b"}}}), side(T, {{1, 0, "New", {"c", "d"}}}),
          engineAs(side(T, {{1, 0, "L", {"c", "d"}}})), side(T, {{1, 0, "L", {"c", "d"}}}), {"playlist:1"});
    // Its old name is another's by now: Engine's one there may be either.
    still("a name passed on", side(T, {{1, 0, "L", {"a", "b"}}}),
          side(T, {{1, 0, "New", {"a"}}, {2, 0, "L", {"a", "d"}}}), engineAs(side(T, {{1, 0, "L", {"a", "c"}}})),
          side(T, {{1, 0, "L", {"a", "b"}}}), {"playlist:1", "playlist:2", "member:1:b"});
}

// Ratings and comments, a track at a time.
void testValues()
{
    const auto with = [](std::optional<int> stars, const std::string &comment) {
        auto out = side({"a"}, {});
        out.tracks[0].rating = stars;
        out.tracks[0].comment = comment;
        return out;
    };
    const auto run = [](RekordboxBaseline record, const RekordboxBaseline &rekordbox, const EngineAfterSave &engine,
                        const std::set<std::string> &held = {}) {
        adoptAgreed(record, rekordbox, rekordbox, engine, held);
        return record;
    };
    const auto old = with(3, "old");
    const auto now = with(5, "new");
    auto got = run(old, now, engineAs(now));
    assert(got.tracks[0].rating == 5 && got.tracks[0].comment == "new" && "alike in both");
    got = run(old, now, engineAs(old));
    assert(got.tracks[0].rating == 3 && got.tracks[0].comment == "old" && "rekordbox's alone");
    got = run(old, old, engineAs(now));
    assert(got.tracks[0].rating == 3 && got.tracks[0].comment == "old" && "Engine's alone");
    // An answer that holds keeps its value; one to an old state goes.
    auto answered = old;
    answered.declined[ratingItemKey("a")] = "x";
    answered.declined[commentItemKey("a")] = "y";
    got = run(answered, now, engineAs(now), {ratingItemKey("a")});
    assert(got.tracks[0].rating == 3 && got.declined.count(ratingItemKey("a")) == 1);
    assert(got.tracks[0].comment == "new" && got.declined.count(commentItemKey("a")) == 0);
    // Alike in all three without anything taken: the answer goes too.
    answered = old;
    answered.declined[ratingItemKey("a")] = "x";
    answered.declined[commentItemKey("a")] = "y";
    assert(run(answered, old, engineAs(old)).declined.empty());
    assert(run(answered, now, engineAs(old)).declined.size() == 2 && "still open");
    assert(run(answered, old, engineAs(now)).declined.size() == 2 && "Engine's own");
    auto listed = side(T, {{1, 0, "L", {"a", "b"}}});
    listed.declined[memberItemKey(1, "c")] = "x";
    const auto withC = side(T, {{1, 0, "L", {"a", "b", "c"}}});
    assert(run(listed, withC, engineAs(listed)).declined.size() == 1);
    assert(run(listed, listed, engineAs(listed)).declined.empty());
    // Two rows of the file in Engine.
    auto twice = engineAs(now);
    twice.tracks["a"].rows = 2;
    got = run(old, now, twice);
    assert(got.tracks[0].rating == 3 && got.tracks[0].comment == "old");
    // New to the record, and the two differ: the next sync asks.
    const auto none = side({}, {});
    assert(run(none, now, engineAs(now)).tracks.size() == 1);
    assert(run(none, now, engineAs(with(3, "new"))).tracks.empty());
    assert(run(none, now, engineAs(with(5, "old"))).tracks.empty());
    // A value only Engine has is its own, and nothing asks about it: the
    // track goes in with rekordbox's none.
    const auto bare = with(std::nullopt, "");
    for (const auto &engine : {with(4, ""), with(std::nullopt, "own"), with(4, "own")}) {
        got = run(none, bare, engineAs(engine));
        assert(got.tracks.size() == 1 && !got.tracks[0].rating && got.tracks[0].comment.empty());
    }
    assert(run(none, with(0, ""), engineAs(with(4, ""))).tracks.size() == 1 && "no stars is none");
    // One settled does not settle the other.
    assert(run(none, with(std::nullopt, "new"), engineAs(with(4, "old"))).tracks.empty());
    assert(run(none, with(5, ""), engineAs(with(4, "own"))).tracks.empty());
    // Only rekordbox has one: still to be synced.
    assert(run(none, with(5, ""), engineAs(bare)).tracks.empty());
    assert(run(none, with(std::nullopt, "new"), engineAs(bare)).tracks.empty());
}

}  // namespace

// A record a newer Seabass wrote, and a save of this one. Its folder with
// tracks of its own is a playlist there (#361) and a folder here; its marks
// of who wrote a value stand beside a value all three have (#108).
void testNewerRecord()
{
    const RekordboxBaseline record = side({}, {{10, 0, "X", {"a", "b"}}, {11, 10, "X/In", {"c"}}});
    const RekordboxBaseline here = side({}, {{10, 0, "X", {}, true}, {11, 10, "X/In", {"c"}}});
    for (const bool engineHasTracks : {true, false}) {
        EngineAfterSave engine = engineAs(here);
        if (engineHasTracks) {
            engine.playlists["X"].members = {"a", "b"};
        }
        check("a folder with tracks of its own", record, here, here, engine, record);
        const RekordboxBaseline beside = side({}, {{10, 0, "X", {}, true}, {11, 10, "X/In", {"c"}}, {12, 0, "L", {"c"}}});
        EngineAfterSave after = engine;
        after.playlists["L"] = {false, 1, {"c"}, {}, true};
        check("and a save beside it", record, here, beside, after,
              side({}, {{10, 0, "X", {"a", "b"}}, {11, 10, "X/In", {"c"}}, {12, 0, "L", {"c"}}}));
        // Renamed in rekordbox and Engine: open, and still not emptied.
        const RekordboxBaseline renamed = side({}, {{10, 0, "Y", {}, true}, {11, 10, "Y/In", {"c"}}});
        RekordboxBaseline got = record;
        const auto left = adoptAgreed(got, renamed, renamed, engineAs(renamed)).left;
        assert(!left.empty() && left.front() == "playlist:10");
        assert((got.findPlaylist(10)->members == std::vector<std::string>{"a", "b"}) && !got.findPlaylist(10)->folder);
    }
    RekordboxBaseline marked = side({"a"}, {});
    marked.tracks[0].rating = 4;
    marked.tracks[0].comment = "ours";
    const RekordboxBaseline same = marked;
    marked.declined = {{ratingItemKey("a"), "kept 4 over rating:2"}, {commentItemKey("a"), "written 0f"}};
    RekordboxBaseline got = marked;
    adoptAgreed(got, same, same, engineAs(same));
    assert(got.declined == marked.declined && "nothing is settled by these");
    // Another value in both: the mark was about the old one.
    RekordboxBaseline other = same;
    other.tracks[0].rating = 1;
    other.tracks[0].comment = "theirs";
    adoptAgreed(got, other, other, engineAs(other));
    assert(got.declined.empty());
}

// The player reordered the list in Engine; Seabass then moves a track in
// both. The record takes Seabass's move alone: rekordbox has nothing left
// to sync, and the player's order stays Engine's own for the next sync.
void testOwnMoveOverEngineOrder()
{
    const auto record = side(T, {{1, 0, "L", {"a", "b", "c", "d"}}});
    // The player made it c a b d; Seabass moves d to after a.
    check("a move over the player's order", record, record, side(T, {{1, 0, "L", {"a", "d", "b", "c"}}}),
          engineAs(side(T, {{1, 0, "L", {"c", "a", "d", "b"}}})), side(T, {{1, 0, "L", {"a", "d", "b", "c"}}}));
    // To the top: before the one after it in both.
    check("a move to the top over the player's order", record, record, side(T, {{1, 0, "L", {"d", "a", "b", "c"}}}),
          engineAs(side(T, {{1, 0, "L", {"c", "d", "a", "b"}}})), side(T, {{1, 0, "L", {"d", "a", "b", "c"}}}));
    // Engine does not have the move where rekordbox has it: nothing moves on.
    check("a move Engine lacks", record, record, side(T, {{1, 0, "L", {"a", "d", "b", "c"}}}),
          engineAs(side(T, {{1, 0, "L", {"c", "a", "b", "d"}}})), record, {"order:1"});
    // rekordbox reordered first; Seabass then moves d in both. The record
    // takes the move into its own order, and rekordbox's still waits.
    check("a move over rekordbox's waiting order", record, side(T, {{1, 0, "L", {"b", "a", "c", "d"}}}),
          side(T, {{1, 0, "L", {"b", "d", "a", "c"}}}), engineAs(side(T, {{1, 0, "L", {"a", "b", "d", "c"}}})),
          side(T, {{1, 0, "L", {"a", "b", "d", "c"}}}), {"order:1"});
    // Two neighbours swapped: a to after b.
    check("a swap over the player's order", record, record, side(T, {{1, 0, "L", {"b", "a", "c", "d"}}}),
          engineAs(side(T, {{1, 0, "L", {"c", "b", "a", "d"}}})), side(T, {{1, 0, "L", {"b", "a", "c", "d"}}}));
    // Two moves in one save: d to the top, b to after c.
    check("two moves over the player's order", record, record, side(T, {{1, 0, "L", {"d", "a", "c", "b"}}}),
          engineAs(side(T, {{1, 0, "L", {"c", "b", "d", "a"}}})), side(T, {{1, 0, "L", {"d", "a", "c", "b"}}}));
    // Two saves in a row: the second one starts where the first one left the record.
    const auto first = side(T, {{1, 0, "L", {"a", "d", "b", "c"}}});
    check("a second move over the player's order", first, first, side(T, {{1, 0, "L", {"b", "a", "d", "c"}}}),
          engineAs(side(T, {{1, 0, "L", {"c", "b", "a", "d"}}})), side(T, {{1, 0, "L", {"b", "a", "d", "c"}}}));
}

// #559: what a save of Seabass's own puts into both libraries the record
// takes as Seabass's; what export.pdb had before the save, from rekordbox
// or from an earlier Seabass, as of no known maker; a track by its rows'
// master ids. What leaves the record takes its mark with it.
void testOrigins()
{
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            ++failed;
            std::cerr << "FAIL #559 adoptAgreed: " << what << "\n";
        }
    };
    const auto base = side(T, {{1, 0, "L", {"a", "b"}}});
    {
        RekordboxBaseline after =
            side({"a", "b", "c", "d", "e", "f", "g"}, {{1, 0, "L", {"a", "c", "b"}}, {2, 0, "New", {"b", "a"}}});
        after.tracks[4].maker = BaselineTrack::Maker::Seabass;    // e: Seabass's master ids
        after.tracks[5].maker = BaselineTrack::Maker::Rekordbox;  // f: rekordbox's
        RekordboxBaseline record = base;
        record.marksOwnAdditions = true;
        adoptAgreed(record, base, after, savedInBoth(base, after));
        expect(itemOrigin(record, "playlist:2") == ItemOrigin::Seabass, "a playlist the save made is Seabass's");
        expect(itemOrigin(record, "member:2:a") == ItemOrigin::Seabass
                   && itemOrigin(record, "member:2:b") == ItemOrigin::Seabass,
               "its entries are Seabass's");
        expect(itemOrigin(record, "member:1:c") == ItemOrigin::Seabass, "an entry the save added is Seabass's");
        expect(itemOrigin(record, "member:1:a") == ItemOrigin::Rekordbox, "an entry the record had keeps none");
        expect(itemOrigin(record, "track:e") == ItemOrigin::Seabass, "a track with Seabass's ids is Seabass's");
        expect(itemOrigin(record, "track:f") == ItemOrigin::Rekordbox, "a track with rekordbox's ids is rekordbox's");
        expect(itemOrigin(record, "track:g") == ItemOrigin::Unknown, "a track whose ids were not read is unknown");
        expect(record.marksOwnAdditions, "the flag stays");

        // The next save takes them out again: their marks go with them.
        const RekordboxBaseline gone = side({"a", "b", "d", "f"}, {{1, 0, "L", {"a"}}});
        adoptAgreed(record, after, gone, savedInBoth(after, gone));
        expect(!record.findPlaylist(2), "precondition: the playlist left the record");
        for (const char *key : {"playlist:2", "member:2:a", "member:2:b", "member:1:c", "member:1:b", "track:e", "track:g"}) {
            expect(itemOrigin(record, key) == ItemOrigin::Rekordbox, std::string(key) + " left with its item");
        }
        expect(record.declined.empty(), "no mark is left behind");
    }
    {
        // rekordbox had it before the save, Engine only after: who made it
        // the record cannot say.
        const RekordboxBaseline after = side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "New", {"a"}}});
        RekordboxBaseline record = base;
        record.marksOwnAdditions = true;
        adoptAgreed(record, after, after, engineAs(after));
        expect(itemOrigin(record, "playlist:2") == ItemOrigin::Unknown, "a playlist export.pdb had before: unknown");
        expect(itemOrigin(record, "member:1:c") == ItemOrigin::Unknown, "an entry export.pdb had before: unknown");
    }
    assert(failed == 0);
    std::cout << "#559: the save's own additions are marked, gone ones unmarked OK\n";
}

// #559, review MUST 3: what an export dropped and a Seabass save then put
// back into export.pdb is Seabass's, though the record still has it as
// rekordbox's (no Sync in between). A track by its rows' master ids:
// Seabass's or mixed ids win over the record's "rekordbox".
void testPutBackBySave()
{
    int failed = 0;
    const auto expect = [&failed](bool ok, const std::string &what) {
        if (!ok) {
            ++failed;
            std::cerr << "FAIL #559 MUST 3: " << what << "\n";
        }
    };
    RekordboxBaseline record = side({"a", "b", "c", "d", "e"}, {{1, 0, "L", {"a", "b", "c"}}, {3, 0, "M", {"a"}}});
    record.marksOwnAdditions = true;
    // The export dropped c from L, the tracks d and e, and M.
    const RekordboxBaseline before = side({"a", "b", "c"}, {{1, 0, "L", {"a", "b"}}});
    // The save put all of them back; d's row is Seabass's, e has two rows
    // of two makers.
    RekordboxBaseline after = side({"a", "b", "c", "d", "e", "e"}, {{1, 0, "L", {"a", "b", "c"}}, {3, 0, "M", {"a"}}});
    after.tracks[3].maker = BaselineTrack::Maker::Seabass;
    after.tracks[4].maker = BaselineTrack::Maker::Rekordbox;
    after.tracks[5].maker = BaselineTrack::Maker::Seabass;
    adoptAgreed(record, before, after, engineAs(after));
    expect(itemOrigin(record, "member:1:c") == ItemOrigin::Seabass, "an entry the save put back is Seabass's");
    expect(itemOrigin(record, "member:1:a") == ItemOrigin::Rekordbox, "an entry export.pdb kept stays rekordbox's");
    expect(itemOrigin(record, "playlist:3") == ItemOrigin::Seabass, "a playlist the save put back is Seabass's");
    expect(itemOrigin(record, "track:d") == ItemOrigin::Seabass, "a recorded track with Seabass's ids is Seabass's");
    expect(itemOrigin(record, "track:e") == ItemOrigin::Unknown, "a recorded track with mixed ids is unknown");
    expect(itemOrigin(record, "track:a") == ItemOrigin::Rekordbox, "a track with unread ids keeps the record's");
    assert(failed == 0);
    std::cout << "#559: what a save put back after an export dropped it is Seabass's OK\n";
}

int main()
{
    // #455: X renamed New in rekordbox alone, a new one at its old name.
    // Engine's X is still the renamed one, whatever is saved: not the new.
    for (const bool folder : {true, false}) {
        const RekordboxBaseline was = side({}, {{10, 0, "X", {}, folder}});
        const RekordboxBaseline now = side({}, {{10, 0, "New", {}, folder}, {30, 0, "X", {}, folder}});
        check("a new one at a renamed one's name", was, now, now, engineAs(was), was, {"playlist:10", "playlist:30"});
        check("made by this save, in rekordbox alone", was, side({}, {{10, 0, "New", {}, folder}}), now, engineAs(was),
              was, {"playlist:10", "playlist:30"});
        // Made so in both, or renamed in both before: as both have it.
        check("both made so by this save", was, was, now, savedInBoth(was, now), now);
        const RekordboxBaseline renamed = side({}, {{10, 0, "New", {}, folder}});
        check("the other one renamed in both", renamed, now, now, engineAs(now), now);
        // The other one gone from rekordbox: X is the new one's.
        const RekordboxBaseline only = side({}, {{30, 0, "X", {}, folder}});
        RekordboxBaseline got = was;
        adoptAgreed(got, only, only, engineAs(was));
        assert(got.findPlaylist(30) && "its place taken over");
    }

    testBothSides();
    testRekordboxOnly();
    testWaitingRekordboxChange();
    testInTwoSaves();
    testNotClear();
    testValues();
    testNewerRecord();
    testOwnMoveOverEngineOrder();
    testOrigins();
    testPutBackBySave();
    std::cout << "adopt_agreed OK\n";
    return 0;
}
