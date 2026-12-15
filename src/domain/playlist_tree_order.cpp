// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlist_tree_order.hpp"

#include <algorithm>
#include <set>

namespace seabass::domain
{

std::vector<PlaylistOrderSlot> flattenPlaylistTree(const std::vector<PlaylistOrderRow> &rows)
{
    std::map<std::int64_t, std::vector<std::size_t>> children;
    std::set<std::int64_t> known;
    for (const PlaylistOrderRow &row : rows) {
        known.insert(row.id);
    }
    const auto before = [&rows](std::size_t a, std::size_t b) {
        if (rows[a].order != rows[b].order) {
            return rows[a].order < rows[b].order;
        }
        if (rows[a].id != rows[b].id) {
            return rows[a].id < rows[b].id;
        }
        return a < b;
    };
    for (std::size_t i = 0; i < rows.size(); ++i) {
        children[rows[i].parentId].push_back(i);
    }
    for (auto &[parent, list] : children) {
        std::sort(list.begin(), list.end(), before);
    }
    std::vector<PlaylistOrderSlot> out;
    out.reserve(rows.size());
    std::vector<bool> placed(rows.size(), false);
    // An explicit stack: a corrupt tree may be deep.
    const auto place = [&](std::size_t root, int rootDepth) {
        struct Frame
        {
            std::size_t index;
            int depth;
        };
        std::vector<Frame> stack{{root, rootDepth}};
        while (!stack.empty()) {
            const Frame f = stack.back();
            stack.pop_back();
            if (placed[f.index]) {
                continue;
            }
            placed[f.index] = true;
            out.push_back({f.index, f.depth});
            const auto kids = children.find(rows[f.index].id);
            if (kids == children.end()) {
                continue;
            }
            for (auto it = kids->second.rbegin(); it != kids->second.rend(); ++it) {
                if (!placed[*it]) {
                    stack.push_back({*it, f.depth + 1});
                }
            }
        }
    };
    if (const auto top = children.find(0); top != children.end()) {
        for (const std::size_t i : top->second) {
            place(i, 0);
        }
    }
    // What the walk from the top did not reach: parent missing or a loop.
    // A row whose parent is unknown comes first, then loops, by id.
    std::vector<std::size_t> left;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!placed[i]) {
            left.push_back(i);
        }
    }
    std::sort(left.begin(), left.end(), [&](std::size_t a, std::size_t b) {
        const bool aOrphan = known.count(rows[a].parentId) == 0;
        const bool bOrphan = known.count(rows[b].parentId) == 0;
        if (aOrphan != bOrphan) {
            return aOrphan;
        }
        if (rows[a].id != rows[b].id) {
            return rows[a].id < rows[b].id;
        }
        return a < b;
    });
    for (const std::size_t i : left) {
        place(i, 0);
    }
    return out;
}

std::map<std::int64_t, std::int64_t> engineSiblingOrder(const std::vector<EngineChainRow> &rows)
{
    std::map<std::int64_t, std::vector<const EngineChainRow *>> byParent;
    for (const EngineChainRow &row : rows) {
        byParent[row.parentId].push_back(&row);
    }
    std::map<std::int64_t, std::int64_t> order;
    for (auto &[parent, siblings] : byParent) {
        std::sort(siblings.begin(), siblings.end(), [](const auto *a, const auto *b) { return a->id < b->id; });
        // Who points at whom: nextListId -> the row holding it. Two rows
        // naming the same next is a fork; the lower id is followed.
        std::map<std::int64_t, const EngineChainRow *> pointingAt;
        for (const EngineChainRow *row : siblings) {
            pointingAt.emplace(row->nextId, row);
        }
        std::set<std::int64_t> reached;
        std::int64_t position = 0;
        // The row whose nextListId is 0 is the last one; walking back along
        // "who points at me" reaches the first. djinterop reads it the same way.
        std::vector<const EngineChainRow *> walked;
        const auto tail = pointingAt.find(0);
        const EngineChainRow *at = tail == pointingAt.end() ? nullptr : tail->second;
        while (at != nullptr && reached.insert(at->id).second) {
            walked.push_back(at);
            const auto previous = pointingAt.find(at->id);
            at = previous == pointingAt.end() ? nullptr : previous->second;
        }
        for (auto it = walked.rbegin(); it != walked.rend(); ++it) {
            order[(*it)->id] = position++;
        }
        for (const EngineChainRow *row : siblings) {
            if (reached.insert(row->id).second) {
                order[row->id] = position++;
            }
        }
    }
    return order;
}

}  // namespace seabass::domain
