// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The order the players show playlists in: siblings by the library's own
// order number, folders before what is in them, and a damaged tree losing
// nothing.

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "domain/playlist_tree_order.hpp"

using namespace seabass::domain;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

// "id:depth" per slot, in order.
std::string shown(const std::vector<PlaylistOrderRow> &rows)
{
    std::string out;
    for (const PlaylistOrderSlot &slot : flattenPlaylistTree(rows)) {
        out += (out.empty() ? "" : " ") + std::to_string(rows[slot.index].id) + ":" + std::to_string(slot.depth);
    }
    return out;
}

std::string chain(const std::vector<EngineChainRow> &rows)
{
    const auto order = engineSiblingOrder(rows);
    std::vector<std::int64_t> byPosition(order.size(), -1);
    for (const auto &[id, position] : order) {
        byPosition.at(static_cast<std::size_t>(position)) = id;
    }
    std::string out;
    for (const std::int64_t id : byPosition) {
        out += (out.empty() ? "" : " ") + std::to_string(id);
    }
    return out;
}

}  // namespace

int main()
{
    // Order numbers, not ids, decide; folders come before their contents.
    check(shown({{1, 0, 2}, {2, 0, 0}, {3, 2, 1}, {4, 2, 0}, {5, 0, 1}}) == "2:0 4:1 3:1 5:0 1:0",
          "siblings by order number, children right after their folder");
    // Ties fall back to the id.
    check(shown({{9, 0, 0}, {4, 0, 0}, {7, 0, 0}}) == "4:0 7:0 9:0", "equal order numbers: by id");
    // Nested three deep.
    check(shown({{1, 0, 0}, {2, 1, 0}, {3, 2, 0}, {4, 0, 1}}) == "1:0 2:1 3:2 4:0", "depth follows the parents");
    check(shown({}).empty(), "no rows, no slots");

    // A parent that is not there: shown at the top level, after the rest.
    check(shown({{1, 0, 0}, {2, 99, 0}, {3, 2, 0}}) == "1:0 2:0 3:1", "missing parent: top level, its child still below it");
    // A loop: both rows shown once.
    check(shown({{1, 0, 0}, {2, 3, 0}, {3, 2, 0}}) == "1:0 2:0 3:1", "parent loop: each shown once");
    // A row that is its own parent.
    check(shown({{1, 1, 0}, {2, 0, 0}}) == "2:0 1:0", "own parent: shown once, after the placed rows");

    // Engine chain: nextListId is the sibling after, 0 for the last.
    check(chain({{1, 0, 2}, {2, 0, 3}, {3, 0, 0}}) == "1 2 3", "chain walked back from next=0, then turned");
    check(chain({{10, 0, 0}, {11, 0, 10}, {12, 0, 11}}) == "12 11 10", "the last row has next 0");
    // Parents keep their own chains.
    {
        const auto order = engineSiblingOrder({{1, 0, 0}, {2, 5, 0}, {3, 5, 2}});
        check(order.at(1) == 0 && order.at(3) == 0 && order.at(2) == 1, "each parent counts from 0");
    }
    // Broken chains lose and duplicate nothing.
    check(chain({{1, 0, 0}, {2, 0, 99}, {3, 0, 1}}) == "3 1 2", "orphan (next points nowhere): after the chain, by id");
    check(chain({{1, 0, 2}, {2, 0, 1}}) == "1 2", "pure loop, no head: all by id");
    check(chain({{1, 0, 0}, {2, 0, 1}, {3, 0, 2}, {4, 0, 5}, {5, 0, 4}}) == "3 2 1 4 5", "chain, then a loop apart");
    check(chain({{1, 0, 0}, {2, 0, 1}, {3, 0, 1}}) == "2 1 3", "fork: lower id followed, the other appended");
    check(chain({{1, 0, 0}, {2, 0, 0}}) == "1 2", "two heads: lower id first, the other appended");
    check(engineSiblingOrder({{4, 0, 0}, {4, 0, 0}}).size() == 1, "a repeated id is one entry");

    if (failures != 0) {
        return 1;
    }
    std::cout << "playlist_tree_order_test: ok\n";
    return 0;
}
