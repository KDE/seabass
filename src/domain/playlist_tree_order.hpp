// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace seabass::domain
{

// The order the players show playlists in, as one flat list: every
// folder, then what is in it, level by level, in the library's own
// sibling order. The three libraries keep that order differently
// (rekordbox's sort_order, OneLibrary's sequenceNo, Engine's nextListId
// chain); the readers turn each into a number per row and this puts the
// rows in order.

struct PlaylistOrderRow
{
    std::int64_t id = 0;
    // 0: the top level.
    std::int64_t parentId = 0;
    // Position among the siblings: smaller first, ties by id.
    std::int64_t order = 0;
};

struct PlaylistOrderSlot
{
    // The row's index in the input.
    std::size_t index = 0;
    // 0 at the top level.
    int depth = 0;
};

// Every input row exactly once, parents before their children, siblings by
// (order, id). A row whose parent is not in the input, or that sits in a
// parent loop, is shown at the top level after the rows that are placed,
// by id, with whatever hangs below it: a damaged tree loses nothing.
std::vector<PlaylistOrderSlot> flattenPlaylistTree(const std::vector<PlaylistOrderRow> &rows);

struct EngineChainRow
{
    std::int64_t id = 0;
    std::int64_t parentId = 0;
    // Playlist.nextListId: the sibling after this one, 0 for the last.
    std::int64_t nextId = 0;
};

// Engine keeps siblings as a linked list: the order number of each row id,
// counting from the first sibling. Walks from the row whose nextListId
// is 0 (the last one) back along "who points at me", then reverses. A
// chain that breaks, loops or forks leaves rows unreached: they follow
// the walked ones, by id, so none is lost or counted twice.
std::map<std::int64_t, std::int64_t> engineSiblingOrder(const std::vector<EngineChainRow> &rows);

}  // namespace seabass::domain
