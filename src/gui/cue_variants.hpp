// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <vector>

#include "domain/track.hpp"

namespace seabass::gui
{

// A track's cues as QML reads them (WaveformView, the player): one shape
// for the list's rows, for Matching's candidates and for what the player
// reads from the stick itself.
inline QVariantList cuesToVariant(const std::vector<domain::CuePoint> &points)
{
    QVariantList cues;
    for (const domain::CuePoint &c : points) {
        QVariantMap m;
        m["kind"] = c.kind == domain::CuePoint::Kind::Hot ? QStringLiteral("hot") : QStringLiteral("memory");
        m["hotCueNumber"] = c.hotCueNumber;
        m["positionMs"] = c.positionMs;
        m["isLoop"] = c.isLoop;
        m["loopEndMs"] = c.loopEndMs;
        m["color"] = QString::fromStdString(c.color);
        m["comment"] = QString::fromStdString(c.comment);
        cues << m;
    }
    return cues;
}

}  // namespace seabass::gui
