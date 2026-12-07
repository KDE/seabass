// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/put_back_cues_change.hpp"

#include <utility>

#include "domain/cue_origins.hpp"
#include "gui/edit/changes/change_helpers.hpp"

namespace seabass::gui
{

PutBackCuesChange::PutBackCuesChange(QString path, domain::Track track, std::vector<domain::CuePoint> restored,
                                     double gridShiftMs, int count)
    : AlignCuesChange(std::move(path), std::move(track), std::move(restored), gridShiftMs, count, "put-back",
                      domain::CueOriginLines::ContinueOnly)
{
}

QString PutBackCuesChange::idFor(const domain::Track &track)
{
    return "put-back-cues:" + junkKeyFor(track);
}

QString PutBackCuesChange::id() const
{
    return idFor(track());
}

QString PutBackCuesChange::owner() const
{
    return QStringLiteral("cue-origins");
}

QString PutBackCuesChange::description() const
{
    const QString title = QString::fromStdString(track().title.empty() ? track().filename : track().title);
    return moved() == 1 ? QStringLiteral("Put 1 cue point of \"%1\" back where it was first").arg(title)
                        : QStringLiteral("Put %1 cue points of \"%2\" back where they were first").arg(moved()).arg(title);
}

QString PutBackCuesChange::verb() const
{
    return QStringLiteral("put back");
}

}  // namespace seabass::gui
