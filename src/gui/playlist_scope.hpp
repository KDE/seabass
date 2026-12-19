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

// Why a page that works on one playlist's tracks does nothing: several
// playlists of the stick read the same, and the one picked is not known
// (domain::TrackScope::ambiguous(), #324).
inline QString ambiguousPlaylistText(const QString &playlist, const domain::TrackScope &scope)
{
    QStringList places;
    for (const auto &titles : scope.playlistChoice().each()) {
        places << QString::fromStdString(domain::playlistPlace(titles));
    }
    const int count = static_cast<int>(places.size());
    const QString last = places.takeLast();
    return QStringLiteral("%1 playlists on this stick read \"%2\": %3, and %4. Seabass cannot tell which one is "
                          "meant, so nothing was checked. Pick one of them, or rename %5 in rekordbox or Engine.")
        .arg(count == 2 ? QStringLiteral("Two") : QString::number(count), playlist, places.join(QStringLiteral(", ")),
             last, count == 2 ? QStringLiteral("one") : QStringLiteral("all but one"));
}

}  // namespace seabass::gui
