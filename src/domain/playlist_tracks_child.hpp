// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>
#include <vector>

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
    // messages that name it; never matched on.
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

}  // namespace seabass::domain
