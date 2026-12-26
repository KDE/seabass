// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::gui
{

// A backup's status for the pages: the manifest's own names, or
// "update-unfinished" with "libraryFrom" for BackupManifest::wholeLibraryFrom(),
// and "libraries" for BackupManifest::librariesHeld().
inline void setBackupStatus(QVariantMap &map, infrastructure::stick_backup::BackupStatus status,
                            const std::optional<std::int64_t> &wholeLibraryFrom,
                            const std::vector<std::string> &librariesHeld)
{
    map["status"] = wholeLibraryFrom ? QStringLiteral("update-unfinished")
                                     : QString::fromStdString(std::string(infrastructure::stick_backup::toString(status)));
    map["libraryFrom"] = wholeLibraryFrom && *wholeLibraryFrom > 0
        ? QDateTime::fromSecsSinceEpoch(*wholeLibraryFrom).toString(Qt::ISODate)
        : QString();
    QStringList libraries;
    for (const std::string &library : librariesHeld) {
        libraries.append(QString::fromStdString(library));
    }
    map["libraries"] = libraries;
}

}  // namespace seabass::gui
