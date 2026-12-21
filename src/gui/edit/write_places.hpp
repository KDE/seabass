// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <string>

#include "application/path_key.hpp"

namespace seabass::gui
{

// Whether a write at one of `places` (EditSessionRegistry::writePlaces)
// is on the library at `path`, for a reader that keeps the places itself
// (PlaybackController::writePlaces). An empty entry is a write that names
// no stick, and covers every path. Another covers a path at it or inside
// it, and the other way round, so a write on a stick and a read of its
// PIONEER folder meet whichever of the two names the root. An empty path
// is covered only by an empty entry. A header of its own, so the player
// keeps the same rule without the registry built in (a test).
inline bool writePlacesCover(const QStringList &places, const QString &path)
{
    const std::string at = path.toStdString();
    for (const QString &place : places) {
        if (place.isEmpty()) {
            return true;
        }
        if (at.empty()) {
            continue;
        }
        const std::string root = place.toStdString();
        if (application::pathIsAtOrUnder(at, root) || application::pathIsAtOrUnder(root, at)) {
            return true;
        }
    }
    return false;
}

}  // namespace seabass::gui
