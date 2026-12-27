// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "gui/edit/playlist_import_section.hpp"
#include "gui/edit/track_import_prepare.hpp"

namespace seabass::gui
{

// What the look before an import found (#461): the playlist files in the
// offered folders, each read and resolved, the plan asked about their
// tracks and the stick's playlists of the same names read. Reads only.
struct PlaylistImportLook
{
    // Why there is no section although playlist files were found (the
    // plan refused the stick, a playlist tree could not be read).
    std::string refusal;
    // Every playlist file found, in the walk's order.
    std::vector<std::string> playlistFiles;
    // Empty when no playlist file was found or with a refusal.
    std::optional<PlaylistImportSection> section;
    // What was looked at, and on which stick (its library paths).
    ImportRequest request;
};

// Walks each offered folder for playlist files (and takes an offered
// playlist file as one), reads and resolves them against the folders'
// audio, asks the import plan (planTrackImportFor) about the folders and
// every track the playlists name outside them, and reads the stick's
// top-level playlists and their tracks. Writes nothing. Not for the GUI
// thread; throws application::OperationCancelled on a cancel.
PlaylistImportLook lookForPlaylists(const ImportRequest &request, const application::CancellationToken &cancel,
                                    const ImportProgressSink &progress = {});

// The request "Import with Playlists" makes of the look (#461): what
// was looked at, the ticked members from outside the folders offered
// beside it, and each playlist the section writes
// (playlistsToWrite()) at the top level by its one title: a new one only
// while the stick still has no node of its name (mustBeNew), the
// stick's own made where a library lacks it.
ImportRequest importRequestWithPlaylists(const ImportRequest &looked, const PlaylistImportSection &section);

}  // namespace seabass::gui
