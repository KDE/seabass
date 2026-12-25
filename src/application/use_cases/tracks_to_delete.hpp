// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/playlist_sync.hpp"
#include "domain/playlist_tracks_deletion.hpp"
#include "domain/tracks_in_no_playlist.hpp"

namespace seabass::application
{

// domain::findTracksInNoPlaylist() over the files on the stick: its rows
// are grouped by normalizedPathKey, and where the stick has two files under
// one key by file (tellFilesApart()), so that deleting one track never takes
// the other's rows. Where it cannot be told which file a spelling of the key
// means, all its rows are one entry with fileUnsure set, to be left alone:
// also where the stick has a second file of the key that no library names.
// The stick is asked only about keys spelled in more than one way. `stop`
// may throw to end it.
domain::NoPlaylistScan tracksInNoPlaylist(const std::vector<domain::PlaylistCatalog> &catalogs, const SameFile &same = {},
                                          const std::function<void()> &stop = {});

// domain::planPlaylistTracksDeletion() over the files on the stick, by the
// same rule: tracks whose file is unsure are in `unsure`, not in `going`.
domain::PlaylistTracksDeletion playlistTracksDeletion(const std::vector<domain::PlaylistCatalog> &catalogs,
                                                      const std::string &playlist,
                                                      const std::vector<std::string> &leftAlone = {},
                                                      const SameFile &same = {});

// The same for one file: which of `spellings`, the paths the libraries have
// under `path`'s normalizedPathKey, are other files than `path`'s. nullopt
// where it cannot be told what one of them means, also beside a file of the
// key that no library names; `twoFiles` is then set where every spelling
// opens a file (TrackInNoPlaylist::twoFiles). The stick is asked only when
// one is spelled another way than `path`.
std::optional<std::vector<std::string>> spellingsOfOtherFiles(const std::string &path, const std::vector<std::string> &spellings,
                                                              const SameFile &same = {}, bool *twoFiles = nullptr);

}  // namespace seabass::application
