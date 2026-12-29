// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "domain/engine_tag_tree.hpp"
#include "infrastructure/database_read_copy.hpp"

struct sqlite3;

// Every playlist of an Engine library, read in one transaction (#643).
//
// libdjinterop hands out the playlists' ids first and reads each name, its
// tracks and its children with a statement of their own. A playlist deleted
// in between (by a save on Linux and macOS, where a read does not keep a
// save waiting) has no row then, and libdjinterop's name() and parent() use
// the row without looking whether there is one: the program crashed. Here
// everything comes from one moment, and the order is the one libdjinterop
// gives.
namespace seabass::infrastructure::engine
{

struct EnginePlaylistNode
{
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    std::string title;  // empty for NULL
    // In Engine's order. `trackIds` only where the members were asked for;
    // a track is in it as often as the playlist holds it, and may have no
    // Track row.
    std::vector<std::int64_t> children;
    std::vector<std::int64_t> trackIds;
};

struct EnginePlaylistTree
{
    // An Engine 1.x library: m.db at the top of its folder, no folders in it.
    bool flat = false;
    std::string libraryUuid;  // Information.uuid, empty when there is none
    std::vector<std::int64_t> top;
    // Every row, those no chain leads to as well.
    std::map<std::int64_t, EnginePlaylistNode> nodes;

    // Depth first from the top, a playlist before what is in it, with the
    // titles from the top level down to its own.
    void walk(const std::function<void(const EnginePlaylistNode &node, const std::vector<std::string> &titles)> &visit) const;

    // The rows as engineTagListsAmong() takes them.
    std::vector<domain::EngineListRow> listRows() const;
};

// The library was being written for as long as the read waited. what() is
// the sentence every page shows for that.
class EnginePlaylistsBusy : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

enum class PlaylistMembers {
    Read,
    LeaveOut,
};

// `alongside`, when given, reads what else has to be of the same moment, on
// the same connection. It is called again when the read starts over.
//
// A library that is locked, or has a write's journal beside it, is read
// again from the start for about as long as one lock is waited for
// elsewhere, then EnginePlaylistsBusy. Anything else that keeps the rows
// from being read throws a runtime_error. Never returns a part of them.
EnginePlaylistTree readEnginePlaylistTree(
    const StickDatabaseRead &read, PlaylistMembers members,
    const std::function<void(sqlite3 *db, const EnginePlaylistTree &tree)> &alongside = {});

}  // namespace seabass::infrastructure::engine
