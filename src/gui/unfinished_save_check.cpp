// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/unfinished_save_check.hpp"

#include <QCryptographicHash>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <utility>

#include "gui/seabass_settings.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

using infrastructure::backup::FilesystemBackupStore;
using infrastructure::backup::InterruptedSaveNote;

QString stateOf(const std::string &backups, const InterruptedSaveNote &note)
{
    if (note.unreadable) {
        return QStringLiteral("unknown");
    }
    const FilesystemBackupStore store(backups);
    const auto any = [&](auto &&says) { return std::any_of(note.ids.begin(), note.ids.end(), says); };
    if (any([&](const std::string &id) { return store.isRestorable(id); })) {
        return QStringLiteral("unfinished");
    }
    // As the session has it: with no record left there is nothing to undo.
    // One that is there and does not read is another matter.
    return any([&](const std::string &id) { return store.isThere(id); }) ? QStringLiteral("unknown") : QString();
}

// The same for a note as long as nobody writes it again.
QString markOf(const std::string &backups)
{
    const std::filesystem::path path = infrastructure::backup::interruptedSaveNote(backups);
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        return {};
    }
    const auto written = std::filesystem::last_write_time(path, ec);
    if (ec) {
        return {};
    }
    std::ifstream in(path, std::ios::binary);
    std::string start(4096, '\0');
    in.read(start.data(), static_cast<std::streamsize>(start.size()));
    start.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
    return QStringLiteral("%1-%2-%3")
        .arg(size)
        .arg(static_cast<qlonglong>(written.time_since_epoch().count()))
        .arg(QString::fromLatin1(QCryptographicHash::hash(QByteArrayView(start), QCryptographicHash::Sha1).toHex()));
}

QString putAwayKey(const QString &stickId)
{
    return QStringLiteral("notesPutAway/")
        + QString::fromLatin1(QCryptographicHash::hash(stickId.toUtf8(), QCryptographicHash::Sha1).toHex());
}

}  // namespace

UnfinishedSaveCheck::Found UnfinishedSaveCheck::findingOf(const std::string &stickRoot)
{
    const std::string backups = infrastructure::backup::backupDirForStickRoot(stickRoot);
    if (stateOf(backups, infrastructure::backup::readInterruptedSaveNote(backups)).isEmpty()) {
        return {};
    }
    // A save that runs has its note there too, and holds the stick's write
    // lock from before the note until after it.
    if (infrastructure::backup::stickWriteLockIsHeld(
            pathFromUtf8(infrastructure::backup::writeLockPathForBackupDir(backups)))) {
        return {QStringLiteral("busy"), {}};
    }
    // One that ended since took its note away.
    const QString mark = markOf(backups);
    return {stateOf(backups, infrastructure::backup::readInterruptedSaveNote(backups)), mark};
}

void UnfinishedSaveCheck::look(const QString &mountPoint, const QString &stickId)
{
    if (mountPoint.isEmpty()) {
        return;
    }
    Look &look = m_looks[mountPoint];
    look.stickId = stickId;
    look.note.clear();
    if (!look.request) {
        look.request = std::make_unique<AsyncRequest<Found>>(this, std::function<void()>());
    }
    look.request->restart(
        mountPoint, mountPoint,
        [root = mountPoint.toStdString()](application::CancellationToken) { return findingOf(root); },
        AsyncRequest<Found>::Ending{
            [this, mountPoint](Found &&found) {
                Look &asked = m_looks[mountPoint];
                asked.note = found.note;
                const bool away = found.state == QStringLiteral("unknown") && !found.note.isEmpty() && !asked.stickId.isEmpty()
                    && openSeabassSettings().value(putAwayKey(asked.stickId)).toString() == found.note;
                emit looked(mountPoint, away ? QString() : found.state);
            },
            [this, mountPoint](const QString &error) {
                qInfo("Unfinished save: no answer for %s: %s", qUtf8Printable(mountPoint), qUtf8Printable(error));
                emit looked(mountPoint, QStringLiteral("unknown"));
            },
            {}});
}

void UnfinishedSaveCheck::stop()
{
    for (auto &[mountPoint, look] : m_looks) {
        look.request->cancel();
    }
}

void UnfinishedSaveCheck::putAway(const QString &mountPoint)
{
    const auto look = m_looks.find(mountPoint);
    if (look != m_looks.end() && !look->second.note.isEmpty() && !look->second.stickId.isEmpty()) {
        openSeabassSettings().setValue(putAwayKey(look->second.stickId), look->second.note);
    }
}

}  // namespace seabass::gui
