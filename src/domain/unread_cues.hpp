// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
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

// Whether some cues of the track could not be read, in any of its libraries:
// what was read says nothing of how the others are now.
inline bool someCuesUnread(const Track &track)
{
    return track.cuesDamaged || track.cueFileMissing
        || std::any_of(track.catalogRows.begin(), track.catalogRows.end(), [](const CatalogRowRef &row) { return row.cuesDamaged; });
}

// Whether cues that could not be read are in rekordbox's libraries, not
// (only) in Engine.
inline bool rekordboxCuesUnread(const Track &track)
{
    if (track.catalogRows.empty()) {
        return track.cuesDamaged && track.format != "engine";
    }
    return std::any_of(track.catalogRows.begin(), track.catalogRows.end(),
                       [](const CatalogRowRef &row) { return row.cuesDamaged && row.format != "engine"; });
}

// For a backup, which outlives the stick: takes the cues of every row of
// `rows` (one per track and library) that were read at a guessed sample rate
// (#433) for cues that could not be read, the whole list of a row: a part of
// one would go over a full one. Returns those rows, but not the ones whose
// cues are damaged too. A streaming row is left: no backup takes it.
inline std::vector<Track> takeGuessedCuesAsUnread(std::vector<Track> &rows)
{
    std::vector<Track> taken;
    for (Track &row : rows) {
        if (!row.streamingSource.empty() || !anyCueAtAGuess(row.cues)) {
            continue;
        }
        row.cues.clear();
        if (!row.cuesDamaged) {
            row.cuesDamaged = true;
            taken.push_back(row);
        }
    }
    return taken;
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
