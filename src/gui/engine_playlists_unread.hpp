// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <string>

namespace seabass::gui
{

// Engine's tracks were read and its playlists were not (#643): the tracks
// then look as if the DJ had taken them out of them. `consequence` finishes
// "..., so ": what was not done for that reason.
inline QString enginePlaylistsUnreadMessage(const std::string &why, const QString &consequence)
{
    return QStringLiteral("The songs in the playlists of this stick's Engine Library could not be read (%1), so %2. "
                          "Nothing was changed. Try again; if it says the same, that library is damaged: restore the "
                          "stick from a backup, or export your playlists to it again from Engine DJ.")
        .arg(QString::fromStdString(why), consequence);
}

}  // namespace seabass::gui
