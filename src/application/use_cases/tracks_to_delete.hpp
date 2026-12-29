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
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::infrastructure
{
struct NameListings;  // infrastructure/paths/twin_names.hpp
}

namespace seabass::application
{

// domain::findTracksInNoPlaylist() over the files on the stick: its rows
// are grouped by normalizedPathKey, and where the stick has two files under
// one key by file (tellFilesApart()), so that deleting one track never takes
// the other's rows. Where it cannot be told which file a spelling of the key
// means, all its rows are one entry with fileUnsure set, to be left alone:
// also where the stick has a second file of the key that no library names,
// and where one library lists two tracks of the key and a file is missing
// (mayBeTwoFiles()).
// The stick is asked only about keys spelled in more than one way, and on a
// Mac about each accented name (infrastructure::nameTroubleAt()). `stop`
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
// opens a file (TrackInNoPlaylist::twoFiles). `spellings` holds each
// library's own, for mayBeTwoFiles(). The stick is asked only when one is
// spelled another way than `path`. nullopt also where a Mac cannot tell a
// file from another by its name (`twoFiles`) or cannot open it (`cannotOpen`,
// #477). Asked for several files at once, `listed` and `folders` list each
// folder once for all of them; not to be kept past a write.
std::optional<std::vector<std::string>> spellingsOfOtherFiles(const std::string &path,
                                                              const std::vector<std::vector<std::string>> &spellings,
                                                              const SameFile &same = {}, bool *twoFiles = nullptr,
                                                              bool *cannotOpen = nullptr,
                                                              infrastructure::NameListings *listed = nullptr,
                                                              infrastructure::paths::FolderNames *folders = nullptr);

// Whether `paths`, rows of ONE library under one normalizedPathKey, may name
// two files although at most one is there: two of them write an accent in
// another way (domain::accentsWrittenOtherwise()), and the stick does not
// say they are one. A program lists a file once, so these are two tracks, of
// which one or both have lost their file; deleting the one would take the
// other's rows. Different libraries may well spell one file differently.
// `same` answers for the stick, or infrastructure::paths::sameFileOnStick().
bool mayBeTwoFiles(const std::vector<std::string> &paths, const SameFile &same, infrastructure::paths::FolderNames &folders);

}  // namespace seabass::application
