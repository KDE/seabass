// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <vector>

#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/playlist_sync.hpp"
#include "domain/tracks_in_no_playlist.hpp"

namespace seabass::application
{

// domain::findTracksInNoPlaylist() over the files on the stick: its rows
// are grouped by normalizedPathKey, and where the stick has two files under
// one key by file (tellFilesApart()), so that deleting one track never takes
// the other's rows. Where it cannot be told which file a spelling of the key
// means, all its rows are one entry with fileUnsure set, to be left alone.
// The stick is asked only about keys spelled in more than one way. `stop`
// may throw to end it.
domain::NoPlaylistScan tracksInNoPlaylist(const std::vector<domain::PlaylistCatalog> &catalogs, const SameFile &same = {},
                                          const std::function<void()> &stop = {});

}  // namespace seabass::application
