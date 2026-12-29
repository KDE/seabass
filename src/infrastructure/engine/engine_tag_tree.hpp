// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "domain/engine_tag_tree.hpp"
#include "domain/recorded_my_tags.hpp"

// rekordbox's My Tags in an Engine library, as playlists (#369,
// domain/engine_tag_tree.hpp): which they are, and writing them.
namespace seabass::infrastructure::engine
{

struct EngineTagLists
{
    std::vector<domain::EngineTagList> lists;
    // Of these, the ones to leave out of a listing (domain::tagListsToHide()).
    std::set<std::int64_t> hidden;

    std::set<std::int64_t> ids() const;
};

// The tags' playlists in the library of the stick at `engineLibraryPath`, by
// the stick's marks, the rows read from the library at `databaseRoot`: that
// same folder, a read copy of it or a save's scratch copy. For reading: marks
// or rows that do not read are none, and then the playlists are the DJ's like
// any other, and `error`, when given, says why. Never throws. Opens nothing on
// a stick without marks.
EngineTagLists engineTagLists(const std::string &engineLibraryPath, const std::string &databaseRoot,
                              std::string *error = nullptr);

// The same by an m.db already read: its Information.uuid and its Playlist
// rows, so that these and what they are held against are of one moment.
EngineTagLists engineTagListsAmong(const std::string &engineLibraryPath, const std::string &libraryUuid,
                                   const std::vector<domain::EngineListRow> &rows, std::string *error = nullptr);

// For an edit that found playlists by a path or by titles: `ids` without the
// tags' ones. Where only those were found it throws LeadsToTagLists, in words
// for the DJ: `named` leads to a playlist Seabass keeps, and nothing of theirs goes there.
// None found is none. Throws also when it cannot be told which are the tags'.
std::vector<std::int64_t> withoutTagLists(const std::string &engineLibraryPath, const std::string &databaseRoot,
                                          std::vector<std::int64_t> ids, const std::string &named);

// The same for a save, which must not take marks it cannot read for none:
// from `marks`, read by the caller. Throws when the rows do not read.
// `libraryUuid`: set to the library's own.
std::vector<domain::EngineTagList> engineTagListsNow(const domain::EngineTagMarks &marks, const std::string &databaseRoot,
                                                     std::string *libraryUuid);

// The tracks (Track.id) in each of `lists`, in no order. `databaseRoot` as in
// engineTagLists(). Throws when they do not read.
std::map<std::int64_t, std::set<std::int64_t>> engineTagMembers(const std::vector<domain::EngineTagList> &lists,
                                                                const std::string &databaseRoot);

struct EngineTagTreeWritten
{
    // Every playlist of the tree after the edits, for the marks.
    std::vector<domain::EngineTagList> lists;
    // How many playlists were made, renamed, moved or deleted.
    int changed = 0;
    // What was done otherwise than asked, and why, for the save log.
    std::vector<std::string> notes;
    // The top's title when rekordbox has a playlist of that name and the top
    // could not give it up: a smart playlist is filed under it.
    std::string topInTheWay;
    // Of the tags to delete: the playlists that hold a track the DJ was not
    // told of (EngineTagTreeEdits::tracksOfDeleted), which stay.
    std::vector<std::string> keptWithNewTracks;
};

// An edit by a path or titles that lead only to a playlist of the tags.
class LeadsToTagLists : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// Does `edits` to the tree `lists` (engineTagListsNow()) in the library at
// `databaseRoot`, a save's write root. No other playlist is written, whatever
// its name: where one has the title the tree wants, the tree's takes another
// ("My Tags (rekordbox tags)", "House (rekordbox tag)"). A playlist a smart
// playlist is filed under keeps its title and its place (Engine files those by
// the path), and is the renamed tag's all the same. Throws as the writers in
// engine_playlists.hpp do; the save then goes back whole.
EngineTagTreeWritten writeEngineTagTree(const std::string &databaseRoot, std::vector<domain::EngineTagList> lists,
                                        const domain::EngineTagTreeEdits &edits);

using EngineTagMember = std::pair<domain::MyTagName, std::int64_t>;  // the tag, and Track.id

// Puts tracks into tags' playlists and takes them out, in one transaction.
// The other tracks in them, the player's own too, stay in their order;
// `placeOf` as in domain::tagListOrder(). Returns the tags whose playlist
// changed. An add to a tag without a playlist throws; a remove from one is
// nothing to do.
std::set<domain::MyTagName> writeEngineTagMembers(const std::string &databaseRoot,
                                                  const std::vector<domain::EngineTagList> &lists,
                                                  const std::vector<EngineTagMember> &add,
                                                  const std::vector<EngineTagMember> &remove,
                                                  const std::map<std::int64_t, std::int64_t> &placeOf);

}  // namespace seabass::infrastructure::engine
