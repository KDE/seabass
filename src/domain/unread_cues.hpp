// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <vector>

#include "domain/sync_planning.hpp"
#include "domain/track.hpp"

namespace seabass::domain
{

// The tracks of a pair or a group that no cues may be copied to or from
// (#263): the one whose cues could not be read, or whose cue file is gone
// while another of them has cues to copy. Null when there is none.
inline const Track *unreadAmong(const std::vector<const Track *> &tracks)
{
    bool anyCues = false;
    for (const Track *track : tracks) {
        if (track->cuesDamaged) {
            return track;
        }
        anyCues = anyCues || !track->cues.empty();
    }
    for (const Track *track : tracks) {
        if (track->cueFileMissing && anyCues) {
            return track;
        }
    }
    return nullptr;
}

inline const Track *trackWithUnreadCues(const std::vector<Track> &tracks)
{
    std::vector<const Track *> all;
    for (const Track &track : tracks) {
        all.push_back(&track);
    }
    return unreadAmong(all);
}

inline const Track *trackWithUnreadCues(const SyncMatch &match)
{
    return unreadAmong({&match.trackA, &match.trackB});
}

}  // namespace seabass::domain
