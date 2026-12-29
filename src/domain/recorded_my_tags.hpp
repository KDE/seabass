// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <compare>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

// rekordbox's My Tags as the last finished Sync left them on both sides
// (#369): what tells a tag changed in rekordbox from one changed on the
// player. Kept on the stick by infrastructure/local/recorded_my_tags.hpp.
namespace seabass::domain
{

// A tag by the names it is known by in both libraries. Engine has no tags:
// there it is a playlist of the tag's name in a folder of the category's.
struct MyTagName
{
    std::string category;
    std::string name;

    auto operator<=>(const MyTagName &) const = default;
};

// A category of the vocabulary, or a tag in it. The ids tell a rename from a
// delete and an add, and say nothing alone (MyTag::id). nullopt: that file
// did not have the row, or was not there.
struct RecordedMyTag
{
    bool isCategory = false;
    std::uint32_t categoryId = 0;
    MyTagName tag;  // a category's has no name
    std::optional<std::uint32_t> exportExtId;
    std::optional<std::uint32_t> oneLibraryId;

    bool operator==(const RecordedMyTag &) const = default;
};

struct RecordedMyTags
{
    // A Sync recorded tags on this stick, and its record could be read.
    bool recorded = false;
    // A save began to change the tags in Engine and did not get to record
    // them: a side that differs from the record may do so by Seabass's own
    // hand. Nothing may be ticked on the strength of this record then.
    bool interrupted = false;
    // By the file's exact path from the stick root, byte for byte: the tags
    // both sides had. Empty: both had none. A file not in it is not recorded.
    std::map<std::string, std::set<MyTagName>> tagsOf;
    // rekordbox's categories and tags then, in its order.
    std::vector<RecordedMyTag> vocabulary;
    // Of a save cut off: the name each of Engine's playlists of the tags had
    // in this record when it began, by its id there; a category's folder has
    // a name without a tag. nullopt: not said.
    std::optional<std::map<std::int64_t, MyTagName>> playlists;
};

}  // namespace seabass::domain
