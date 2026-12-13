// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QDir>
#include <QFileInfo>
#include <QString>

namespace seabass::gui
{

// Whether `path` is `root` or below it, compared as text. The root may
// already end in a slash (a Windows drive root, "E:/"), and /media/A is
// not inside /media/AB.
inline bool pathIsInside(const QString &path, const QString &root)
{
    if (path.isEmpty() || root.isEmpty()) {
        return false;
    }
    if (path == root) {
        return true;
    }
    return path.startsWith(root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/'));
}

// The real path of `path`, also when it (or its tail) does not exist yet:
// the nearest existing ancestor is resolved through its symlinks and the
// rest appended, so a folder that is not there yet but sits under a link
// onto a stick is still found there.
inline QString resolvedPathOf(const QString &path)
{
    QString existing = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    QString rest;
    while (!existing.isEmpty() && !QFileInfo::exists(existing)) {
        const int slash = existing.lastIndexOf(QLatin1Char('/'));
        if (slash < 0) {
            return QDir::cleanPath(path);
        }
        rest = existing.mid(slash) + rest;
        existing = slash == 0 ? QStringLiteral("/") : existing.left(slash);
    }
    // A walk that ends at a Windows drive letter ("E:") means its root:
    // "E:" alone is the drive's current folder.
    if (existing.size() == 2 && existing.at(1) == QLatin1Char(':')) {
        existing += QLatin1Char('/');
    }
    const QString real = QFileInfo(existing).canonicalFilePath();
    const QString base = real.isEmpty() ? existing : real;
    // A root ("/", "E:/") already ends in the slash the rest starts with.
    if (base.endsWith(QLatin1Char('/')) && rest.startsWith(QLatin1Char('/'))) {
        rest.remove(0, 1);
    }
    return base + rest;
}

// Whether a backup archive in `archiveDir` is written onto the stick
// mounted at `stickRoot`. The backup folder is a setting and may be on a
// removable stick; only then does a backup run write to the stick it
// reads.
inline bool archiveDirIsOnStick(const QString &archiveDir, const QString &stickRoot)
{
    if (archiveDir.isEmpty() || stickRoot.isEmpty()) {
        return false;
    }
    return pathIsInside(resolvedPathOf(archiveDir), resolvedPathOf(stickRoot));
}

}  // namespace seabass::gui
