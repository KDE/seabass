// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/unfinished_restores.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSaveFile>

#include <mutex>

#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{
Q_LOGGING_CATEGORY(lcUnfinishedRestores, "seabass.restore.unfinished")

QJsonObject toJson(const UnfinishedRestore &r)
{
    return QJsonObject{{QStringLiteral("strongId"), r.strongId},
                       {QStringLiteral("stickLabel"), r.stickLabel},
                       {QStringLiteral("archivePath"), r.archivePath},
                       {QStringLiteral("archiveSize"), r.archiveSize},
                       {QStringLiteral("archiveModifiedMs"), r.archiveModifiedMs},
                       {QStringLiteral("backupName"), r.backupName},
                       {QStringLiteral("exact"), r.exact},
                       {QStringLiteral("startedUtc"), r.startedUtc},
                       {QStringLiteral("stoppedUtc"), r.stoppedUtc}};
}

UnfinishedRestore fromJson(const QJsonObject &o)
{
    UnfinishedRestore r;
    r.strongId = o.value(QStringLiteral("strongId")).toString();
    r.stickLabel = o.value(QStringLiteral("stickLabel")).toString();
    r.archivePath = o.value(QStringLiteral("archivePath")).toString();
    r.archiveSize = o.value(QStringLiteral("archiveSize")).toInteger(-1);
    r.archiveModifiedMs = o.value(QStringLiteral("archiveModifiedMs")).toInteger(-1);
    r.backupName = o.value(QStringLiteral("backupName")).toString();
    r.exact = o.value(QStringLiteral("exact")).toBool();
    r.startedUtc = o.value(QStringLiteral("startedUtc")).toString();
    r.stoppedUtc = o.value(QStringLiteral("stoppedUtc")).toString();
    return r;
}
}  // namespace

namespace
{
std::mutex &changeListenerMutex()
{
    static std::mutex m;
    return m;
}
std::function<void()> &changeListener()
{
    static std::function<void()> f;
    return f;
}
}  // namespace

UnfinishedRestoreStore::UnfinishedRestoreStore()
    : UnfinishedRestoreStore(QString::fromStdString(
          seabass::pathToGenericUtf8(infrastructure::local::appDataDirectory() / "unfinished-restores.json")))
{
}

UnfinishedRestoreStore::UnfinishedRestoreStore(QString path)
    : m_path(std::move(path))
{
}

std::optional<std::vector<UnfinishedRestore>> UnfinishedRestoreStore::readAll() const
{
    std::vector<UnfinishedRestore> all;
    QFile file(m_path);
    if (!file.exists()) {
        return all;
    }
    bool readable = file.open(QIODevice::ReadOnly);
    QJsonDocument doc;
    if (readable) {
        QJsonParseError error{};
        doc = QJsonDocument::fromJson(file.readAll(), &error);
        readable = error.error == QJsonParseError::NoError && doc.isObject()
                   && doc.object().value(QStringLiteral("restores")).isArray();
        file.close();
    }
    if (!readable) {
        // Never overwritten in silence: it may name a half-restored stick.
        const QString aside = m_path + QStringLiteral(".unreadable-")
                              + QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMddTHHmmsszzz"));
        if (QFile::rename(m_path, aside)) {
            m_setAside = aside;
            qCWarning(lcUnfinishedRestores).noquote()
                << "The list of unfinished restores could not be read; kept as" << aside;
        } else {
            m_setAside.clear();
            qCWarning(lcUnfinishedRestores).noquote()
                << "The list of unfinished restores could not be read, nor set aside:" << m_path;
        }
        return std::nullopt;
    }
    for (const QJsonValue &value : doc.object().value(QStringLiteral("restores")).toArray()) {
        UnfinishedRestore r = fromJson(value.toObject());
        if (!r.strongId.isEmpty()) {
            all.push_back(std::move(r));
        }
    }
    return all;
}

bool UnfinishedRestoreStore::writeAll(const std::vector<UnfinishedRestore> &all) const
{
    const bool written = writeFile(all);
    std::function<void()> listener;
    {
        std::lock_guard lock(changeListenerMutex());
        listener = changeListener();
    }
    if (listener) {
        listener();
    }
    return written;
}

void UnfinishedRestoreStore::setChangeListener(std::function<void()> listener)
{
    std::lock_guard lock(changeListenerMutex());
    changeListener() = std::move(listener);
}

bool UnfinishedRestoreStore::writeFile(const std::vector<UnfinishedRestore> &all) const
{
    if (all.empty()) {
        return !QFile::exists(m_path) || QFile::remove(m_path);
    }
    QJsonArray list;
    for (const UnfinishedRestore &r : all) {
        list.append(toJson(r));
    }
    if (!QDir().mkpath(QFileInfo(m_path).absolutePath())) {
        return false;
    }
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    file.write(QJsonDocument(QJsonObject{{QStringLiteral("restores"), list}}).toJson(QJsonDocument::Indented));
    return file.commit();
}

UnfinishedRestoreStore::Result UnfinishedRestoreStore::find(const QString &strongId) const
{
    if (strongId.isEmpty()) {
        return {Lookup::Unknown, {}};
    }
    const auto all = readAll();
    if (!all) {
        return {Lookup::Unknown, {}};
    }
    for (const UnfinishedRestore &r : *all) {
        if (r.strongId == strongId) {
            return {Lookup::Found, r};
        }
    }
    return {};
}

bool UnfinishedRestoreStore::put(const UnfinishedRestore &restore) const
{
    if (restore.strongId.isEmpty()) {
        return false;
    }
    // A file that cannot be read is set aside by readAll(), so the others
    // it held are not lost to this write.
    std::vector<UnfinishedRestore> all = readAll().value_or(std::vector<UnfinishedRestore>{});
    std::erase_if(all, [&](const UnfinishedRestore &r) { return r.strongId == restore.strongId; });
    all.push_back(restore);
    return writeAll(all);
}

bool UnfinishedRestoreStore::markStopped(const QString &strongId, const QString &stoppedUtc) const
{
    if (strongId.isEmpty()) {
        return false;
    }
    auto all = readAll();
    if (!all) {
        return false;
    }
    for (UnfinishedRestore &r : *all) {
        if (r.strongId == strongId) {
            r.stoppedUtc = stoppedUtc;
            return writeAll(*all);
        }
    }
    return true;
}

bool UnfinishedRestoreStore::remove(const QString &strongId) const
{
    if (strongId.isEmpty()) {
        return true;
    }
    auto all = readAll();
    if (!all) {
        // Set aside: nothing here names the stick any more.
        return true;
    }
    const auto before = all->size();
    std::erase_if(*all, [&](const UnfinishedRestore &r) { return r.strongId == strongId; });
    return all->size() == before || writeAll(*all);
}

}  // namespace seabass::gui
