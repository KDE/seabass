// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <set>
#include <string>

#include "gui/edit/changes/delete_tracks_change.hpp"

namespace seabass::gui
{

// What deleting one track from the stick comes to (Browse's "Delete from
// Stick..."), read from every library on it.
struct TrackDeletePlan
{
    // The file's rows, and a stand-in for each library on the stick that
    // has none, so Save asks those too.
    DeleteTracksChange::Entry entry;
    QStringList having;  // "rekordbox", "onelibrary", "engine"
    // The playlists holding it in any of them, by their full paths.
    std::set<std::string> playlists;
    std::uint64_t bytes = 0;  // 0: no library knows the size
    bool streaming = false;
    QStringList unreadable;
    // The stick gave read errors in the last months (readErrorsNoted()).
    bool readErrors = false;
};

// From the catalogs as Browse has them. Not for the GUI thread.
TrackDeletePlan planTrackDelete(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                const QString &mountPoint, const QString &stickLabel);

// Why the track is not deleted, or "".
QString trackDeleteRefusal(const TrackDeletePlan &plan, const QString &title);

}  // namespace seabass::gui
