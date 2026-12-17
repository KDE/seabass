// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

#include "domain/playlist_tracks_child.hpp"

// Which "<name> tracks" playlist on the Pioneer side holds the own tracks
// of which Engine playlist (#361, domain/playlist_tracks_child.hpp), on
// the stick: <stick>/Seabass/playlist-tracks-children.tsv
// (paths::stickPlaylistTracksChildren). Never in the Engine database or
// the Pioneer files: neither has a place for it, and the players must
// not see it.
//
// Format version 1: plain text, so a person can read it, one line each:
//
//   seabass-playlist-tracks-children<TAB>1
//   format<TAB>folderId<TAB>childId<TAB>engineId<TAB>enginePath
//
// format is rekordbox or onelibrary; the ids are plain decimal, above 0;
// a format and folder id are listed once. The path escapes tab, newline
// and backslash as \t \n \\ (BackupManifest's helpers). Every line ends
// with a newline, the last one too, so a file cut short is seen.
//
// A reader that meets any other version refuses the file.
//
// The file is written only inside a save, under the stick lock, and is
// one of the save's backup targets (absent ones too), so Undo Last Save
// puts it back as it was or removes it.
namespace seabass::infrastructure::local
{

inline constexpr int PlaylistTracksChildrenFormatVersion = 1;

// The stick's pairings. Reads only: never creates or changes a file.
//
// A missing file is no pairings (an empty list), error empty.
// nullopt with `error` SET, naming the file: it exists and cannot be
// read, or is not this format to the letter. The caller must not treat
// that as "no pairings": a child it no longer recognises would be made
// again, or folded into a new Engine playlist.
//
// `error` is required; a null pointer throws std::invalid_argument.
std::optional<domain::PlaylistTracksChildren> readPlaylistTracksChildren(const std::filesystem::path &stickRoot,
                                                                         std::string *error);

std::string serializePlaylistTracksChildren(const domain::PlaylistTracksChildren &pairs);

// Replaces the file with `pairs`. Calls `beforeWrite` with the file's
// path (UTF-8) before anything on the stick changes, so SaveContext can
// back the old one up, creates the Seabass directory if absent, and
// writes with writeFileDurablyAtomic: a reader sees the old file or the
// new one. False with `error` set and the old file untouched when a
// pairing is malformed (an unknown format, an id not above 0, a folder
// listed twice), the stick root is not a directory, or the write fails.
// `beforeWrite` and `error` are required; an empty function or a null
// pointer throws std::invalid_argument.
bool writePlaylistTracksChildren(const std::filesystem::path &stickRoot, const domain::PlaylistTracksChildren &pairs,
                                 const std::function<void(const std::string &)> &beforeWrite, std::string *error);

}  // namespace seabass::infrastructure::local
