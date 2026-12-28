// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QBuffer>
#include <QByteArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QSaveFile>
#include <QStandardPaths>
#include <QString>

#include "gui/qt_path.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::gui
{

// The desktop's media applet takes a cover as an image file (mpris:artUrl).
// A track of a folder (#458) has its cover inside the audio file, so the
// picture is written to a file in the computer's cache folder, beside the
// cover cache, never into the folder with the music.
inline QString playerCoverFolder()
{
    if (qEnvironmentVariableIsSet("SEABASS_HOME")) {
        return pathToQString(infrastructure::paths::localRoot() / "cache" / "player-covers");
    }
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + QStringLiteral("/seabass/player-covers");
}

// How many are kept: the applet may still be drawing the last one.
inline constexpr int KeptPlayerCovers = 20;

// Larger than any cover a person sees: not copied, and not kept twenty times.
inline constexpr qsizetype LargestPlayerCover = 10 * 1024 * 1024;

inline bool isPlayerCover(QByteArray picture)
{
    // Whatever a tag calls a picture; the applet shows its own icon for none.
    QBuffer buffer(&picture);
    return picture.size() <= LargestPlayerCover && buffer.open(QIODevice::ReadOnly) && QImageReader(&buffer).canRead();
}

// The file the picture is in, or empty when it is no image or cannot be written. Named by
// what is in it: another picture is another URL, which the applet reads
// again, and an album's tracks share one.
inline QString writePlayerCover(const QByteArray &picture)
{
    const QDir folder(playerCoverFolder());
    if (!isPlayerCover(picture) || !folder.mkpath(QStringLiteral("."))) {
        return {};
    }
    const QString name = QString::fromLatin1(QCryptographicHash::hash(picture, QCryptographicHash::Sha256).toHex());
    const QString path = folder.filePath(name);
    if (QFileInfo(path).size() != picture.size()) {
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(picture) != picture.size() || !file.commit()) {
            return {};
        }
    } else if (QFile file(path); file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
        // Used again, so among the newest: the clean-up of another window's
        // player leaves it.
        file.setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
    }
    const QFileInfoList kept = folder.entryInfoList(QDir::Files, QDir::Time);
    for (qsizetype i = KeptPlayerCovers; i < kept.size(); ++i) {
        if (kept[i].fileName() != name) {
            QFile::remove(kept[i].filePath());
        }
    }
    return path;
}

}  // namespace seabass::gui
