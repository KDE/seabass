// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace seabass::application
{

// When a new playlist or folder name is one the stick has already (#512).
// Every place that makes a name or brings one in asks this, so New
// Playlist, Rename, the track import and Playlist Export never disagree on
// what "the same name" is.
//
// Same: the two read the same on screen, letter for letter, and differ at
// most in how an accent is stored ("é" as one code point, or "e" and a
// combining accent, as a Mac often writes it). Taken as the name the stick
// has, a clash exactly as an identical spelling is.
//
// SameButCapitals: they differ in capitals too ("House", "house"), and in
// nothing else. Two playlists a person can tell apart, so never merged;
// the place that made the name says there is one like it already.
//
// The comparison composes combining marks and folds case as foldedText
// does (application/path_key.hpp): over Latin-1, Latin Extended-A, Greek
// and Cyrillic. Two names that differ in the case of a letter outside those
// are Different, so the note is missed there, never a merge made.
//
// Nothing here changes a name: a writer keeps the spelling it was given,
// and existing playlists stay as they are, whatever they are like.
enum class PlaylistNameMatch {
    Different,
    SameButCapitals,
    Same,
};

PlaylistNameMatch comparePlaylistNames(std::string_view a, std::string_view b);

// The same for two playlists named by their titles from the top level down:
// Different unless there are as many and each pair is at least
// SameButCapitals; SameButCapitals when any pair is, else Same.
PlaylistNameMatch comparePlaylistTitles(const std::vector<std::string> &a, const std::vector<std::string> &b);

// The key two Same names share and no Different or SameButCapitals pair
// does: for a set or map of names (playlistNameKey(a) == playlistNameKey(b)
// exactly when comparePlaylistNames(a, b) is Same).
std::string playlistNameKey(std::string_view name);

}  // namespace seabass::application
