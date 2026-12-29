// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "gui/edit/changes/delete_tracks_change.hpp"

namespace seabass::gui
{

// What deleting one track from the stick comes to (Browse's "Delete from
// Stick..."), read from every library on it.
struct TrackDeletePlan
{
    // The file's rows, and a stand-in for each library on the stick that
    // has none, so Save asks those too. Rows of another file under the same
    // path key are left out, their paths being entry.otherFiles.
    DeleteTracksChange::Entry entry;
    QStringList having;  // "rekordbox", "onelibrary", "engine"
    // The playlists holding it in any of them, by their full paths.
    std::set<std::string> playlists;
    std::uint64_t bytes = 0;  // 0: no library knows the size
    bool streaming = false;
    // The stick cannot tell which file a row of the key means: every such
    // row is in `entry`, and nothing goes (trackDeleteRefusal()).
    bool fileUnsure = false;
    bool twoFiles = false;  // and every spelling opens a file: no missing one to settle
    bool cannotOpen = false;  // instead: this Mac cannot open the file (#477)
    QStringList unreadable;
    // Why the songs in Engine's playlists did not read, or empty (#647):
    // `playlists` lacks Engine's then.
    std::string enginePlaylistsUnread;
};

// From the catalogs as Browse has them. Not for the GUI thread.
TrackDeletePlan planTrackDelete(const QString &rekordboxPath, const QString &enginePath, const QString &filePath);
// The same for several, one for each file in their order, with one look at
// the stick.
std::vector<TrackDeletePlan> planTrackDeletes(const QString &rekordboxPath, const QString &enginePath,
                                              const QStringList &filePaths);

// Why the track is not deleted, or "".
QString trackDeleteRefusal(const TrackDeletePlan &plan, const QString &title);
// The same in a few words, for a track left out of several: "" where it goes.
QString trackDeleteReason(const TrackDeletePlan &plan);
// That refusal is for want of knowing which file is meant, and every library
// was read: a decision to leave the track, not something that went wrong.
bool trackDeleteUnsure(const TrackDeletePlan &plan);

}  // namespace seabass::gui
