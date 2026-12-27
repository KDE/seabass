// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "domain/stick_comparison.hpp"
#include "domain/track.hpp"

namespace seabass::application
{

// A playlist or folder of a library, as its reader lists them.
struct PlaylistNode
{
    std::vector<std::string> titles;  // from the top level down
    bool folder = false;
    std::int64_t id = 0;  // PlaylistMembership::playlistId of its tracks
};

// One library of a stick for domain::compareSticks() (#348): its rows as read,
// not collapsed to one per file, and its playlists. What could not be read or
// placed is marked so, never left empty: empty would read as removed.
//
// Grids and waveforms are not in the rows and stay "not looked at".
domain::ComparedLibrary comparedLibrary(const std::vector<domain::Track> &rows, const std::vector<PlaylistNode> &nodes,
                                        const std::string &stickRoot);

}  // namespace seabass::application
