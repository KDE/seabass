// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "domain/recorded_my_tags.hpp"

// rekordbox's My Tags in Engine (#369). Engine has no tags, so Sync keeps
// them as playlists: My Tags > the category > the tag. Which playlists those
// are is told by Seabass's marks on the stick alone
// (infrastructure/local/engine_tag_marks.hpp), never by a name: a folder "My
// Tags" the DJ made is the DJ's, and so is one of these they renamed or moved
// on the player.
namespace seabass::domain
{

// One playlist of the tree, as the save that made it left its row.
struct EngineTagList
{
    enum class Role { Root, Category, Tag };
    Role role = Role::Root;
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    std::string title;  // Engine's, which may differ from the tag's name
    MyTagName tag;      // a category's has no name; the root's is empty

    bool operator==(const EngineTagList &) const = default;
};

struct EngineTagMarks
{
    // The library's Information.uuid when the marks were written. A player
    // can give a library a new one, so it is not what decides alone.
    std::string libraryUuid;
    std::vector<EngineTagList> lists;

    bool operator==(const EngineTagMarks &) const = default;
};

// A row of Engine's Playlist table.
struct EngineListRow
{
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    std::string title;
};

// The marked playlists that are still what the marks say: the row has the id,
// the title and the parent it was left with, and so has every marked one
// above it, up to the root. In a library of another uuid than the marks' they
// count only when every one of them holds: that is the same library with a
// new uuid, and not another one whose rows happen to have such ids.
std::vector<EngineTagList> tagListsThatCount(const EngineTagMarks &marks, const std::string &libraryUuid,
                                             const std::vector<EngineListRow> &rows);

// Those of `lists` a page listing the DJ's playlists leaves out: all but the
// ones with a playlist of the DJ's own somewhere below, which are the way to it.
std::set<std::int64_t> tagListsToHide(const std::vector<EngineTagList> &lists, const std::vector<EngineListRow> &rows);

// What each is for, by its id: the categories' folders and the tags' playlists.
std::map<std::int64_t, MyTagName> engineTagNames(const std::vector<EngineTagList> &lists);

// The title Engine can hold for a name rekordbox has: it takes no ";" and no
// empty one.
std::string engineTitleForTag(const std::string &name);

// The tracks of a tag's playlist after an edit. Those that stay keep their
// order. A new one goes by its place in rekordbox's collection (`placeOf`;
// rekordbox keeps no order in a tag): after the last track there with a lower
// place, else before the first with a higher one, else last.
std::vector<std::int64_t> tagListOrder(const std::vector<std::int64_t> &now, const std::set<std::int64_t> &remove,
                                       const std::set<std::int64_t> &add,
                                       const std::map<std::int64_t, std::int64_t> &placeOf);

// What to do to the tree, by the names of the tags. Done in this order,
// whatever the order here: deletes, renames and moves, creates.
struct EngineTagTreeEdits
{
    // The titles at the top of rekordbox's own playlist tree. A playlist "My
    // Tags" among them keeps that name in Engine, and the tree takes another.
    std::vector<std::string> rekordboxTopTitles;
    // Every category and tag to be there, in rekordbox's order; one missing is
    // made, last among its siblings, as is one that moves. The order of those
    // there already is not changed.
    std::vector<std::string> categories;
    std::vector<MyTagName> tags;
    // From the name it has in the tree now to its new one. A tag's may name
    // another category: it moves there. The tags of a renamed category go
    // along and need not be named.
    std::vector<std::pair<std::string, std::string>> renamedCategories;
    std::vector<std::pair<MyTagName, MyTagName>> renamedTags;
    // By the name in the tree now. A tag's playlist goes with every track in
    // it, those put in on the player too: whoever fills this in asks the DJ
    // first where there are any. One with something of the DJ's own in it
    // (a playlist, a smart playlist) stays, and is the DJ's from then on.
    std::vector<std::string> deletedCategories;
    std::vector<MyTagName> deletedTags;
    // The tracks (Track.id) the DJ was told are in a playlist to delete. One
    // that holds another by now stays, and is asked about again.
    std::map<MyTagName, std::set<std::int64_t>> tracksOfDeleted;
};

}  // namespace seabass::domain
