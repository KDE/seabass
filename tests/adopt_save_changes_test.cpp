// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// domain::adoptSaveChanges (#457): what a save of Seabass's own takes into
// the record of the last rekordbox export, item by item. Every case is
// rekordbox before and after the save, Engine after it, and the record as
// it has to be then.

#include "domain/rekordbox_baseline.hpp"

#include <cassert>
#include <iostream>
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
        out.tracks.insert(track.pathKey);
    }
    for (const auto &playlist : side.playlists) {
        out.playlists[playlist.path] = {playlist.folder, 1, playlist.members};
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
    const AdoptedChanges result = adoptSaveChanges(record, before, after, engine);
    if (text(record) != text(want) || result.left != left) {
        std::cerr << name << "\n  got  " << text(record) << "\n  want " << text(want) << "\n  left";
        for (const auto &key : result.left) {
            std::cerr << " " << key;
        }
        std::cerr << "\n";
    }
    assert(text(record) == text(want));
    assert(result.left == left);
}

const std::vector<std::string> T = {"a", "b", "c", "d"};

void testBothSides()
{
    const auto base = side(T, {{1, 0, "L", {"a", "b", "c"}}, {2, 0, "F", {}, true}, {3, 2, "F/In", {"d"}}});
    const auto both = [&](const char *name, const RekordboxBaseline &after) {
        check(name, base, base, after, engineAs(after), after);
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
          side(T, {{1, 0, "L", {"a", "d", "b"}}}));
    // rekordbox renamed L; Seabass then adds d in both, by whatever name.
    check("a rename waits", record, side(T, {{1, 0, "M", {"a", "b"}}}), side(T, {{1, 0, "M", {"a", "b", "d"}}}),
          engineAs(side(T, {{1, 0, "L", {"a", "b", "d"}}})), side(T, {{1, 0, "L", {"a", "b", "d"}}}));
    // rekordbox renamed L; Seabass then renames it once more, in both.
    check("a rename over a rename waits", record, side(T, {{1, 0, "M", {"a", "b"}}}), side(T, {{1, 0, "N", {"a", "b"}}}),
          engineAs(side(T, {{1, 0, "N", {"a", "b"}}})), record, {"playlist:1"});
    // rekordbox reordered; Seabass then moves one more: not the save's alone.
    check("an order waits", side(T, {{1, 0, "L", {"a", "b", "c"}}}), side(T, {{1, 0, "L", {"b", "a", "c"}}}),
          side(T, {{1, 0, "L", {"c", "b", "a"}}}), engineAs(side(T, {{1, 0, "L", {"c", "b", "a"}}})),
          side(T, {{1, 0, "L", {"a", "b", "c"}}}), {"order:1"});
    // rekordbox renamed the folder; Seabass then renames the list in it.
    check("the folder's rename waits", side(T, {{1, 0, "F", {}, true}, {2, 1, "F/L", {"a"}}}),
          side(T, {{1, 0, "G", {}, true}, {2, 1, "G/L", {"a"}}}), side(T, {{1, 0, "G", {}, true}, {2, 1, "G/M", {"a"}}}),
          engineAs(side(T, {{1, 0, "F", {}, true}, {2, 1, "F/M", {"a"}}})),
          side(T, {{1, 0, "F", {}, true}, {2, 1, "F/M", {"a"}}}));
    // rekordbox deleted 1; Seabass makes another that gets its id.
    check("a reused id waits", record, side(T, {}), side(T, {{1, 0, "New", {}}}),
          engineAs(side(T, {{1, 0, "L", {"a", "b"}}, {2, 0, "New", {}}})), record, {"playlist:1"});
    // A track rekordbox added earlier, everything else untouched.
    check("an import waits", side({"a"}, {}), side({"a", "b"}, {}), side({"a", "b"}, {{1, 0, "New", {"a", "b"}}}),
          engineAs(side({"a"}, {{1, 0, "New", {"a"}}})), side({"a"}, {{1, 0, "New", {"a"}}}), {"member:1:b"});
}

}  // namespace

int main()
{
    testBothSides();
    testRekordboxOnly();
    testWaitingRekordboxChange();
    std::cout << "adopt_save_changes OK\n";
    return 0;
}
