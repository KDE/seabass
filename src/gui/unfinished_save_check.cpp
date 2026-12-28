// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/unfinished_save_check.hpp"

#include <algorithm>
#include <functional>
#include <string>
#include <utility>

#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"

namespace seabass::gui
{

QString UnfinishedSaveCheck::stateOf(const std::string &stickRoot)
{
    const std::string backups = infrastructure::backup::backupDirForStickRoot(stickRoot);
    const auto note = infrastructure::backup::readInterruptedSaveNote(backups);
    if (note.unreadable) {
        return QStringLiteral("unknown");
    }
    // As the session has it: with no record left there is nothing to undo.
    const infrastructure::backup::FilesystemBackupStore store(backups);
    const bool restorable =
        std::any_of(note.ids.begin(), note.ids.end(), [&](const std::string &id) { return store.isRestorable(id); });
    return restorable ? QStringLiteral("unfinished") : QString();
}

void UnfinishedSaveCheck::look(const QString &mountPoint)
{
    if (mountPoint.isEmpty()) {
        return;
    }
    auto &request = m_requests[mountPoint];
    if (!request) {
        request = std::make_unique<AsyncRequest<QString>>(this, std::function<void()>());
    }
    request->restart(
        mountPoint, mountPoint,
        [root = mountPoint.toStdString()](application::CancellationToken) { return stateOf(root); },
        AsyncRequest<QString>::Ending{
            [this, mountPoint](QString &&state) { emit looked(mountPoint, state); },
            [this, mountPoint](const QString &error) {
                qInfo("Unfinished save: no answer for %s: %s", qUtf8Printable(mountPoint), qUtf8Printable(error));
                emit looked(mountPoint, QStringLiteral("unknown"));
            },
            {}});
}

void UnfinishedSaveCheck::stop()
{
    for (auto &[mountPoint, request] : m_requests) {
        request->cancel();
    }
}

}  // namespace seabass::gui
