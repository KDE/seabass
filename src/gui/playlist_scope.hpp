// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "domain/playlist_names.hpp"
#include "domain/track_scope.hpp"

#include <QString>
#include <QStringList>
#include <QVariantMap>

namespace seabass::gui
{

// A picker's names and their track counts (domain::PlaylistNames).
inline void listPlaylists(const domain::PlaylistNames &playlists, QStringList &names, QVariantMap &counts)
{
    names.clear();
    counts.clear();
    for (const auto &[name, count] : playlists.counts()) {
        names << QString::fromStdString(name);
        counts.insert(names.last(), count);
    }
}

// Why a page that works on one playlist's tracks does nothing: two
// playlists of the stick read the same, and the one picked is not known
// (domain::TrackScope::ambiguous(), #324).
inline QString ambiguousPlaylistText(const QString &playlist, const domain::TrackScope &scope)
{
    const domain::PlaylistChoice &choice = scope.playlistChoice();
    return QStringLiteral("Two playlists on this stick read \"%1\": %2, and %3. Seabass cannot tell which one is "
                          "meant, so nothing was checked. Pick one of them, or rename one in rekordbox or Engine.")
        .arg(playlist, QString::fromStdString(domain::playlistPlace(choice.one())),
             QString::fromStdString(domain::playlistPlace(choice.another())));
}

}  // namespace seabass::gui
