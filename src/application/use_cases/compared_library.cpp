// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/compared_library.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <utility>

#include "application/path_key.hpp"
#include "domain/stick_track_matching.hpp"

namespace seabass::application
{

namespace
{

// The row's cues are not what the track has, or not where it has them.
bool cuesNotKnown(const domain::Track &row)
{
    return row.cuesDamaged || row.cueFileMissing || row.cueLists == domain::Track::CueListsCheck::Unreadable
        || (row.cueRateUnverified && !row.cues.empty()) || domain::anyCueAtAGuess(row.cues);
}

}  // namespace

domain::ComparedLibrary comparedLibrary(const std::vector<domain::Track> &rows, const std::vector<PlaylistNode> &nodes,
                                        const std::string &stickRoot,
                                        const std::function<RowAnalysis(const domain::Track &)> &analysisOf)
{
    domain::ComparedLibrary library;
    std::map<std::int64_t, std::size_t> byId;
    std::map<std::vector<std::string>, std::vector<std::size_t>> byTitles;
    for (const PlaylistNode &node : nodes) {
        const std::size_t at = library.playlists.size();
        if (node.id != 0) {
            byId.emplace(node.id, at);
        }
        byTitles[node.titles].push_back(at);
        domain::ComparedPlaylist playlist;
        playlist.titles = node.titles;
        playlist.folder = node.folder;
        library.playlists.push_back(std::move(playlist));
    }

    std::vector<std::vector<std::pair<int, std::string>>> members(nodes.size());
    const auto pathKey = [](const std::string &path) { return normalizedPathKey(path); };
    for (const domain::Track &row : rows) {
        const bool streaming = !row.streamingSource.empty();
        const std::string place = streaming ? std::string() : domain::stickPlaceKey(row.filePath, stickRoot, pathKey);
        library.someRowsUnplaced = library.someRowsUnplaced || (place.empty() && !streaming);
        for (const domain::PlaylistMembership &membership : row.playlists) {
            std::vector<std::size_t> in;
            if (membership.playlistId != 0) {
                if (const auto found = byId.find(membership.playlistId); found != byId.end()) {
                    in.push_back(found->second);
                }
            } else if (const auto found = byTitles.find(membership.titles.empty() ? std::vector<std::string>{membership.name}
                                                                                 : membership.titles);
                       found != byTitles.end()) {
                in = found->second;
            }
            if (in.empty()) {
                // In a playlist the library does not list: which, is not known.
                library.playlistsUnread = true;
            }
            for (const std::size_t at : in) {
                if (streaming) {
                    library.playlists[at].someStreaming = true;
                } else if (in.size() > 1 || place.empty() || membership.position < 0) {
                    library.playlists[at].membersUnread = true;
                } else {
                    members[at].emplace_back(membership.position, place);
                }
            }
        }
        if (place.empty()) {
            continue;
        }
        domain::ComparedRow compared;
        compared.place = place;
        compared.rating = row.rating;
        compared.comment = row.comment;
        compared.genre = row.genre;
        compared.genreUnread = row.genreUnread;
        compared.title = row.title;
        compared.artist = row.artist;
        compared.album = row.album;
        compared.key = row.key;
        compared.namesUnread = row.namesUnread || row.keyUnread;
        compared.cues = row.cues;
        compared.cuesUnread = cuesNotKnown(row);
        if (analysisOf) {
            RowAnalysis analysis = analysisOf(row);
            compared.grid = std::move(analysis.grid);
            compared.waveforms = std::move(analysis.waveforms);
            compared.gridUnread = analysis.gridUnread;
            compared.waveformsUnread = analysis.waveformsUnread;
        }
        library.rows.push_back(std::move(compared));
    }
    for (std::size_t at = 0; at < members.size(); ++at) {
        std::stable_sort(members[at].begin(), members[at].end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        for (auto &[position, place] : members[at]) {
            library.playlists[at].members.push_back(std::move(place));
        }
    }
    return library;
}

}  // namespace seabass::application
