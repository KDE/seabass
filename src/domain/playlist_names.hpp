// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "domain/playlist_choice.hpp"
#include "domain/track.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace seabass::domain
{

// The playlists a picker lists, each once and by a name of its own: the
// path, and where the playlist is too only when another one has that path
// (B in the folder A and a top-level "A/B", #324). Count every membership
// of a library, merge the libraries, then ask.
// A third playlist whose own title is "A/B (top level)" would be listed as
// the top-level "A/B" is; what is written goes by the titles.
class PlaylistNames
{
public:
    void count(const PlaylistMembership &membership) { ++m_counts[membership.name][membership.titles]; }
    void count(const std::vector<Track> &tracks)
    {
        for (const Track &track : tracks) {
            for (const PlaylistMembership &membership : track.playlists) {
                count(membership);
            }
        }
    }

    // Another library's: a playlist in both has the higher count, not the
    // sum, since the same tracks are in both.
    void merge(const PlaylistNames &other)
    {
        for (const auto &[path, playlists] : other.m_counts) {
            for (const auto &[titles, count] : playlists) {
                int &here = m_counts[path][titles];
                here = std::max(here, count);
            }
        }
    }

    // The name a picker has for the playlist of this membership. PlaylistChoice
    // and TrackScope take it.
    std::string of(const PlaylistMembership &membership) const
    {
        return shared(membership.name) ? playlistPathAndPlace(membership) : membership.name;
    }

    // The names the playlists of these memberships have in the picker. One
    // whose titles are not known is under none of several that read the
    // same: its path alone would stand for all of them.
    std::set<std::string> named(const std::vector<PlaylistMembership> &memberships) const
    {
        std::set<std::string> names;
        for (const PlaylistMembership &membership : memberships) {
            if (!membership.titles.empty() || !shared(membership.name)) {
                names.insert(of(membership));
            }
        }
        return names;
    }

    // Whether more than one playlist has this path.
    bool shared(const std::string &path) const
    {
        const auto at = m_counts.find(path);
        return at != m_counts.end() && at->second.size() - at->second.count({}) > 1;
    }

    // Every name, sorted, with how many tracks. A membership whose titles
    // are not known is of the one playlist of its path; where there are two
    // it is not known of which, and it is not counted.
    std::map<std::string, int> counts() const
    {
        std::map<std::string, int> named;
        for (const auto &[path, playlists] : m_counts) {
            const bool clash = shared(path);
            for (const auto &[titles, count] : playlists) {
                if (clash && titles.empty()) {
                    continue;
                }
                int &best = named[clash ? playlistPathAndPlace({path, -1, 0, titles}) : path];
                best = std::max(best, count);
            }
        }
        return named;
    }

private:
    std::map<std::string, std::map<std::vector<std::string>, int>> m_counts;
};

}  // namespace seabass::domain
