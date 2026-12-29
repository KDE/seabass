// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/stick_events.hpp"

#include "application/prefetch_registry.hpp"

namespace seabass::gui
{

StickEvents &StickEvents::instance()
{
    static StickEvents events;
    return events;
}

void StickEvents::announceStickGone(const QString &mountPoint)
{
    application::PrefetchRegistry::instance().stickGone(mountPoint.toStdString());
    emit stickGone(mountPoint);
}

void StickEvents::announceStickBack(const QString &mountPoint, const QString &identityStrength, const QString &strongId,
                                    const QString &serial)
{
    const bool returning = identityStrength == QLatin1String("hardware")
                           || identityStrength == QLatin1String("filesystem")
                           || identityStrength == QLatin1String("folder");
    application::PrefetchRegistry::instance().stickBack(mountPoint.toStdString(), strongId.toStdString(), returning,
                                                        serial.toStdString());
    emit stickBack(mountPoint, identityStrength, strongId);
}

void StickEvents::announceLibraryClosed(const QString &mountPoint)
{
    application::PrefetchRegistry::instance().libraryClosed(mountPoint.toStdString());
}

}  // namespace seabass::gui
