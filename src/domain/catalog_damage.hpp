// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <utility>

namespace seabass::domain
{

// What a catalog read had to leave out because the catalog itself is
// damaged (#508): export.pdb's track entries whose file path does not read,
// and its playlists when a playlist entry does not. The tracks that did
// read are whole lists of what is there; what is counted here is missing
// from them. A track that is left out is not a track the DJ removed.
struct CatalogDamage
{
    // Track entries left out of the list: their file path could not be
    // read, so nothing could say which file they are.
    std::size_t tracksLeftOut = 0;
    // More track entries are missing than tracksLeftOut says, and nobody
    // knows how many (#568): a whole part of the track list did not read.
    bool tracksUncounted = false;
    // Why the playlists could not be read, empty when they could. Every
    // track then comes back in no playlist.
    std::string playlistsUnread;

    bool tracksMissing() const { return tracksLeftOut > 0 || tracksUncounted; }
    bool any() const { return tracksMissing() || !playlistsUnread.empty(); }
};

// The error a read that may not go on without what was left out stops
// with: what happened, why, and what to do.
inline std::string catalogDamageText(const CatalogDamage &damage)
{
    std::string text;
    if (damage.tracksUncounted) {
        text = "Some tracks in export.pdb could not be read, because part of its track list is damaged.";
    } else if (damage.tracksLeftOut > 0) {
        text = damage.tracksLeftOut == 1
            ? std::string("1 track in export.pdb could not be read, because its entry is damaged.")
            : std::to_string(damage.tracksLeftOut) + " tracks in export.pdb could not be read, because their entries "
                                                     "are damaged.";
    }
    if (!damage.playlistsUnread.empty()) {
        if (!text.empty()) {
            text += ' ';
        }
        // playlistsUnread holds the parser's words: for the log, not the DJ.
        text += "The playlists in export.pdb could not be read, because an entry is damaged.";
    }
    return text + " Export your library from rekordbox again.";
}

// Thrown where a catalog read is used whole: what was left out would be
// taken for something the DJ did.
class CatalogDamaged : public std::runtime_error
{
public:
    explicit CatalogDamaged(CatalogDamage damage)
        : std::runtime_error(catalogDamageText(damage)), m_damage(std::move(damage))
    {
    }
    const CatalogDamage &damage() const { return m_damage; }

private:
    CatalogDamage m_damage;
};

}  // namespace seabass::domain
