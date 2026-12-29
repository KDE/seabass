// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/engine_tag_tree.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <tuple>

namespace seabass::domain
{

std::vector<EngineTagList> tagListsThatCount(const EngineTagMarks &marks, const std::string &libraryUuid,
                                             const std::vector<EngineListRow> &rows)
{
    std::map<std::int64_t, const EngineListRow *> rowOf;
    for (const EngineListRow &row : rows) {
        rowOf.emplace(row.id, &row);
    }
    // From the root down, so a playlist counts only below one that does.
    using Role = EngineTagList::Role;
    std::map<std::int64_t, Role> counts;
    std::vector<EngineTagList> found;
    for (const Role role : {Role::Root, Role::Category, Role::Tag}) {
        for (const EngineTagList &list : marks.lists) {
            const auto row = rowOf.find(list.id);
            if (list.role != role || counts.contains(list.id) || row == rowOf.end() || row->second->title != list.title
                || row->second->parentId != list.parentId) {
                continue;
            }
            if (role != Role::Root) {
                const auto above = counts.find(list.parentId);
                if (above == counts.end() || above->second != (role == Role::Tag ? Role::Category : Role::Root)) {
                    continue;
                }
            }
            counts.emplace(list.id, role);
            found.push_back(list);
        }
    }
    if (marks.libraryUuid != libraryUuid && found.size() != marks.lists.size()) {
        return {};
    }
    return found;
}

std::set<std::int64_t> tagListsToHide(const std::vector<EngineTagList> &lists, const std::vector<EngineListRow> &rows)
{
    std::set<std::int64_t> hidden;
    for (const EngineTagList &list : lists) {
        hidden.insert(list.id);
    }
    const std::set<std::int64_t> ours = hidden;
    std::map<std::int64_t, std::int64_t> parentOf;
    for (const EngineListRow &row : rows) {
        parentOf.emplace(row.id, row.parentId);
    }
    for (const EngineListRow &row : rows) {
        if (ours.contains(row.id)) {
            continue;
        }
        std::int64_t at = row.parentId;
        for (std::size_t steps = 0; at != 0 && steps <= rows.size(); ++steps) {
            hidden.erase(at);
            const auto above = parentOf.find(at);
            at = above == parentOf.end() ? 0 : above->second;
        }
    }
    return hidden;
}

std::map<std::int64_t, MyTagName> engineTagNames(const std::vector<EngineTagList> &lists)
{
    std::map<std::int64_t, MyTagName> out;
    for (const EngineTagList &list : lists) {
        if (list.role != EngineTagList::Role::Root) {
            out.emplace(list.id, list.tag);
        }
    }
    return out;
}

std::string engineTitleForTag(const std::string &name)
{
    if (name.empty()) {
        return "(no name)";
    }
    std::string title = name;
    std::replace(title.begin(), title.end(), ';', ',');
    return title;
}

std::vector<std::int64_t> tagListOrder(const std::vector<std::int64_t> &now, const std::set<std::int64_t> &remove,
                                       const std::set<std::int64_t> &add,
                                       const std::map<std::int64_t, std::int64_t> &placeOf)
{
    const auto place = [&](std::int64_t track) -> std::optional<std::int64_t> {
        const auto found = placeOf.find(track);
        return found == placeOf.end() ? std::nullopt : std::optional(found->second);
    };
    std::vector<std::int64_t> order;
    std::set<std::int64_t> held;
    for (const std::int64_t track : now) {
        if (!remove.contains(track) && held.insert(track).second) {
            order.push_back(track);
        }
    }
    std::vector<std::int64_t> added;
    for (const std::int64_t track : add) {
        if (!held.contains(track)) {
            added.push_back(track);
        }
    }
    std::sort(added.begin(), added.end(), [&](std::int64_t a, std::int64_t b) {
        const auto ofA = place(a);
        const auto ofB = place(b);
        // One rekordbox does not list goes last.
        return std::tuple(!ofA.has_value(), ofA.value_or(0), a) < std::tuple(!ofB.has_value(), ofB.value_or(0), b);
    });
    for (const std::int64_t track : added) {
        auto at = order.end();
        if (const auto mine = place(track)) {
            auto higher = order.end();
            bool afterOne = false;
            for (auto it = order.begin(); it != order.end(); ++it) {
                const auto theirs = place(*it);
                if (!theirs) {
                    continue;
                }
                if (*theirs < *mine) {
                    at = it + 1;
                    afterOne = true;
                } else if (higher == order.end()) {
                    higher = it;
                }
            }
            if (!afterOne) {
                at = higher;
            }
        }
        order.insert(at, track);
    }
    return order;
}

}  // namespace seabass::domain
