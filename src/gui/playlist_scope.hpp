// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

namespace seabass::gui
{

// Why a page that works on one playlist's tracks does nothing: two
// playlists of the stick read the same, and the one picked is not known
// (domain::TrackScope::ambiguous(), #324).
inline QString ambiguousPlaylistText(const QString &playlist)
{
    return QStringLiteral("This stick has different playlists that read \"%1\", and Seabass cannot tell which one is "
                          "meant, so nothing was checked. Rename one of them, or pick All tracks.")
        .arg(playlist);
}

}  // namespace seabass::gui
