// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/my_tags.hpp"

#include <algorithm>
#include <cstddef>
#include <tuple>
#include <utility>

namespace seabass::domain
{

namespace
{

bool holds(const MyTags &tags, std::uint32_t id)
{
    return tags.vocabulary && tags.vocabulary->find(id) != nullptr;
}

// Without the spaces and NULs at its end: export.pdb's strings may be padded
// with them, and the two catalogs are compared by name.
std::string trimmed(std::string name)
{
    while (!name.empty() && (name.back() == ' ' || name.back() == '\0')) {
        name.pop_back();
    }
    return name;
}

// "7, 9, 12, 15, 16 and 4 more"
std::string idList(const std::set<std::uint32_t> &ids)
{
    constexpr std::size_t Named = 5;
    std::string text;
    std::size_t n = 0;
    for (const std::uint32_t id : ids) {
        if (n == Named) {
            return text + " and " + std::to_string(ids.size() - Named) + " more";
        }
        text += (n++ ? ", " : "") + std::to_string(id);
    }
    return text;
}

}  // namespace

const MyTag *MyTagVocabulary::find(std::uint32_t id) const
{
    const auto it = std::find_if(tags.begin(), tags.end(), [id](const MyTag &tag) { return tag.id == id; });
    return it == tags.end() ? nullptr : &*it;
}

bool sameMyTag(const MyTags &in, const MyTag &a, const MyTags &other, const MyTag &b)
{
    if (holds(other, a.id) || holds(in, b.id)) {
        return a.id == b.id;
    }
    return a.category == b.category && a.name == b.name;
}

bool sameMyTags(const MyTags &a, const MyTags &b)
{
    if (!a.read() || !b.read() || a.tags.size() != b.tags.size()) {
        return false;
    }
    std::vector<bool> taken(b.tags.size(), false);
    return std::all_of(a.tags.begin(), a.tags.end(), [&](const MyTag &tag) {
        for (std::size_t i = 0; i < b.tags.size(); ++i) {
            if (!taken[i] && sameMyTag(a, tag, b, b.tags[i])) {
                taken[i] = true;
                return true;
            }
        }
        return false;
    });
}

void foldMyTags(MyTags &into, const MyTags &from)
{
    if (from.state == MyTags::State::NotCarried) {
        return;
    }
    if (into.state == MyTags::State::NotCarried) {
        into = from;
        return;
    }
    if (sameMyTags(into, from)) {
        return;
    }
    const std::size_t own = into.tags.size();
    for (const MyTag &tag : from.tags) {
        const auto end = into.tags.begin() + static_cast<std::ptrdiff_t>(own);
        if (std::none_of(into.tags.begin(), end, [&](const MyTag &have) { return sameMyTag(into, have, from, tag); })) {
            into.tags.push_back(tag);
        }
    }
    into.state = MyTags::State::Unread;
    if (!into.vocabulary) {
        into.vocabulary = from.vocabulary;
    }
}

MyTagCatalog MyTagCatalog::unreadable(std::string why)
{
    MyTagCatalog catalog;
    catalog.m_state = MyTags::State::Unread;
    catalog.m_notes.push_back("the My Tags were not read: " + std::move(why));
    return catalog;
}

MyTagCatalog::MyTagCatalog(const std::vector<Row> &rows, std::size_t rowsLost, const std::vector<Link> &links,
                           const std::function<bool(std::uint32_t)> &isTrack)
    : m_state(MyTags::State::Read)
{
    // An id two rows give differently names neither, and a row without a name
    // is no tag anybody could be shown.
    std::map<std::uint32_t, Row> byId;
    std::set<std::uint32_t> unusable;
    for (Row row : rows) {
        row.name = trimmed(std::move(row.name));
        if (row.name.empty()) {
            unusable.insert(row.id);
            continue;
        }
        const auto [it, added] = byId.emplace(row.id, row);
        const Row &had = it->second;
        if (!added
            && std::tie(had.isCategory, had.categoryId, had.name) != std::tie(row.isCategory, row.categoryId, row.name)) {
            unusable.insert(row.id);
        }
    }
    const auto categoryOf = [&](const Row &tag) -> const Row * {
        const auto it = byId.find(tag.categoryId);
        return it != byId.end() && it->second.isCategory && !unusable.count(it->first) ? &it->second : nullptr;
    };
    std::vector<const Row *> categories;
    std::vector<std::pair<const Row *, const Row *>> tags;  // its category, the tag
    for (const auto &[id, row] : byId) {
        if (unusable.count(id)) {
            continue;
        }
        if (row.isCategory) {
            categories.push_back(&row);
        } else if (const Row *category = categoryOf(row)) {
            tags.emplace_back(category, &row);
        } else {
            unusable.insert(id);
        }
    }
    std::sort(categories.begin(), categories.end(), [](const Row *a, const Row *b) {
        return std::tie(a->position, a->id) < std::tie(b->position, b->id);
    });
    std::sort(tags.begin(), tags.end(), [](const auto &a, const auto &b) {
        return std::tie(a.first->position, a.first->id, a.second->position, a.second->id)
            < std::tie(b.first->position, b.first->id, b.second->position, b.second->id);
    });

    auto vocabulary = std::make_shared<MyTagVocabulary>();
    for (const Row *category : categories) {
        vocabulary->categories.push_back({category->id, category->name});
    }
    std::map<std::uint32_t, std::size_t> place;  // tag id -> index into vocabulary->tags
    for (const auto &[category, tag] : tags) {
        place.emplace(tag->id, vocabulary->tags.size());
        vocabulary->tags.push_back({tag->id, category->id, category->name, tag->name});
    }
    vocabulary->complete = rowsLost == 0 && unusable.empty();
    if (!vocabulary->complete) {
        m_notes.push_back(std::to_string(rowsLost + unusable.size()) + " rows of the list of My Tags did not read");
    }

    std::map<std::uint32_t, std::set<std::size_t>> placesByTrack;
    std::set<std::uint32_t> unknownTracks;
    for (const Link &link : links) {
        if (!isTrack(link.trackId)) {
            unknownTracks.insert(link.trackId);
            continue;
        }
        if (const auto it = place.find(link.tagId); it != place.end()) {
            placesByTrack[link.trackId].insert(it->second);
        } else {
            m_unreadTracks.insert(link.trackId);
        }
    }
    for (const auto &[track, places] : placesByTrack) {
        std::vector<MyTag> &of = m_tagsByTrack[track];
        for (const std::size_t at : places) {
            of.push_back(vocabulary->tags[at]);
        }
    }
    if (!m_unreadTracks.empty()) {
        m_notes.push_back("My Tags not all read, the track has a tag that is not in the list of tags: track id "
                          + idList(m_unreadTracks));
    }
    if (!unknownTracks.empty()) {
        m_notes.push_back("My Tags passed over, the library does not list the track: track id " + idList(unknownTracks));
    }
    m_vocabulary = std::move(vocabulary);
}

MyTags MyTagCatalog::of(std::uint32_t trackId) const
{
    MyTags tags;
    tags.state = m_unreadTracks.count(trackId) ? MyTags::State::Unread : m_state;
    tags.vocabulary = m_vocabulary;
    if (const auto it = m_tagsByTrack.find(trackId); it != m_tagsByTrack.end()) {
        tags.tags = it->second;
    }
    return tags;
}

}  // namespace seabass::domain
