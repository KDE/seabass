// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "domain/engine_tag_tree.hpp"
#include "domain/recorded_my_tags.hpp"
#include "domain/track.hpp"

namespace seabass::domain
{
struct TagPlanInput;
}

namespace seabass::application
{

struct EngineUpdateStickFacts;

// What the stick says of rekordbox's My Tags besides the two catalogs'
// tracks (#369), for EngineUpdateStickFacts::tags.
struct EngineTagFacts
{
    domain::RecordedMyTags recorded;
    // Engine's marked playlists that count, and the tracks in each.
    std::vector<domain::EngineTagList> lists;
    std::map<std::int64_t, std::set<std::int64_t>> members;
    // Why they could not be read, in words for the DJ.
    std::string cannot;
    // OneLibrary's tracks, for their tags: a track's count only where both
    // files say the same. Unset: the stick has none. Throws when it cannot be
    // read. Asked only on a stick that has a tag on any track, or had.
    std::function<std::vector<domain::Track>()> readOneLibrary;
};

// The tags of both sides, each file once, by the plan's own pairs
// (engineUpdatePairs). Null on a stick no track of which has or had a tag. A
// file that cannot be told from another (StickTrackKeys::unsure(),
// EngineUpdateStickFacts::twoTracksKeys) is left out, on both sides. After the
// facts' keys and twin rows are settled.
std::shared_ptr<const domain::TagPlanInput> engineTagInput(const std::vector<domain::Track> &rekordbox,
                                                           const std::vector<domain::Track> &engine,
                                                           const EngineUpdateStickFacts &facts);

}  // namespace seabass::application
