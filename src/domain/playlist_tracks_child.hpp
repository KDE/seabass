// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "domain/track.hpp"

namespace seabass::domain
{

// An Engine playlist that holds tracks and child playlists at once (#361)
// has no counterpart in export.pdb or OneLibrary: there a node is a folder
// or a playlist. Seabass gives it one: the folder, and in it a playlist
// "<name> tracks", first among its children, that holds the Engine
// playlist's own tracks. This pairs the two, so the next save puts tracks
// into the same child and Sync after Rekordbox Export folds the child back
// into the ONE Engine playlist instead of making "<name>/<name> tracks".
//
// Keyed by ids, never by names: a child renamed on the Pioneer side keeps
// its pairing, and one deleted there is seen as gone.
struct PlaylistTracksChild
{
    // "rekordbox" (export.pdb) or "onelibrary" (exportLibrary.db).
    std::string format;
    // The folder's and the child's playlist ids in that library.
    std::int64_t folderId = 0;
    std::int64_t childId = 0;
    // The Engine playlist's Playlist.id.
    std::int64_t engineId = 0;
    // Its path when paired, for a person reading the file and for the
    // messages that name it; never matched on alone (a reused id is told
    // by it in foldTracksChildMemberships()).
    std::string enginePath;

    bool operator==(const PlaylistTracksChild &) const = default;
};

using PlaylistTracksChildren = std::vector<PlaylistTracksChild>;

// The pairing of `format`'s folder `folderId`, or none.
inline const PlaylistTracksChild *pairedChildOf(const PlaylistTracksChildren &pairs, const std::string &format,
                                                std::int64_t folderId)
{
    for (const auto &pair : pairs) {
        if (pair.format == format && pair.folderId == folderId) {
            return &pair;
        }
    }
    return nullptr;
}

// The name Seabass gives the child of a folder named `folderName`.
inline std::string playlistTracksChildName(const std::string &folderName)
{
    return folderName + " tracks";
}

// Whether a pair's ids still name the folder and child Seabass made: the
// folder is still at Engine's playlist path, or the child still has the
// name Seabass gave it under the folder. Ids alone are not enough:
// export.pdb reuses the ids of deleted playlists, and a re-export may
// number them anew, so "child id directly inside folder id" can be some
// other folder's playlist. A pair that does not fit is stale.
inline bool tracksChildFits(const PlaylistTracksChild &pair, const std::string &folderPath,
                            const std::string &folderLeaf, const std::string &childLeaf)
{
    return folderPath == pair.enginePath || childLeaf == playlistTracksChildName(folderLeaf);
}

// A node of a Pioneer library's playlist tree, as
// foldTracksChildMemberships() reads it: its id, its spelled path, and
// its titles from the top level down (a title may hold a "/", so the
// path is never cut back into them).
struct TracksChildNode
{
    std::int64_t id = 0;
    std::string path;
    std::vector<std::string> titles;
};

// #361, for a check that compares playlists by path (Library Health's
// playlists that differ): every membership of `tracks` (rows of `format`)
// in a child paired in `pairs` moved to its folder's path, so the child
// is compared with the ONE Engine playlist it stands for and never seen
// as a playlist of its own that Engine would have to make. Matched by the
// child's id in `tree` (that library's playlists); since ids are reused
// on the Pioneer side, only where the child still sits directly in the
// pair's folder and is still Seabass's own: named "<folder> tracks", or,
// renamed, in a folder still at Engine's playlist path and holding only
// tracks `inEngine` finds in that Engine playlist (#392). The writers
// test the same (pairedChildIn()), so what is folded here is what a save
// writes. Ids and the path alone cannot tell a renamed child from a
// playlist of the user's that took its id after a re-export: its tracks
// can. Returns how many memberships moved.
inline int foldTracksChildMemberships(std::vector<Track> &tracks, const std::string &format,
                                      const PlaylistTracksChildren &pairs, const std::vector<TracksChildNode> &tree,
                                      const std::function<bool(const PlaylistTracksChild &, const Track &)> &inEngine)
{
    const auto nodeOf = [&tree](std::int64_t id) -> const TracksChildNode * {
        const auto at = std::find_if(tree.begin(), tree.end(), [id](const TracksChildNode &n) { return n.id == id; });
        return at == tree.end() ? nullptr : &*at;
    };
    int moved = 0;
    for (const auto &pair : pairs) {
        const TracksChildNode *folder = pair.format == format ? nodeOf(pair.folderId) : nullptr;
        const TracksChildNode *child = folder ? nodeOf(pair.childId) : nullptr;
        if (!child || folder->titles.empty() || child->titles.size() != folder->titles.size() + 1
            || !std::equal(folder->titles.begin(), folder->titles.end(), child->titles.begin())) {
            continue;
        }
        const auto inChild = [&](const PlaylistMembership &membership) {
            return membership.playlistId != 0 && membership.playlistId == static_cast<std::uint32_t>(pair.childId)
                   && membership.name == child->path;  // path-ok: beside the id
        };
        if (child->titles.back() != playlistTracksChildName(folder->titles.back())) {
            if (folder->path != pair.enginePath) {
                continue;
            }
            bool any = false;
            bool onlyEngine = true;
            for (const auto &track : tracks) {
                if (std::any_of(track.playlists.begin(), track.playlists.end(), inChild)) {
                    any = true;
                    onlyEngine = onlyEngine && inEngine && inEngine(pair, track);
                }
            }
            if (!any || !onlyEngine) {
                continue;
            }
        }
        for (auto &track : tracks) {
            for (auto &membership : track.playlists) {
                if (inChild(membership)) {
                    membership.name = folder->path;
                    membership.playlistId = static_cast<std::uint32_t>(pair.folderId);
                    membership.titles = folder->titles;
                    ++moved;
                }
            }
        }
    }
    return moved;
}

}  // namespace seabass::domain
