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
#include <QLockFile>
#include <QLoggingCategory>
#include <QSaveFile>

#include <mutex>
#include <utility>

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
                       {QStringLiteral("stoppedUtc"), r.stoppedUtc},
                       {QStringLiteral("endedWithProblems"), r.endedWithProblems},
                       {QStringLiteral("filesMissed"), r.filesMissed}};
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
    r.endedWithProblems = o.value(QStringLiteral("endedWithProblems")).toBool();
    r.filesMissed = o.value(QStringLiteral("filesMissed")).toInteger(0);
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
// Set by a write in this thread, read once the lock is let go.
thread_local bool wroteInThisCall = false;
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

std::optional<UnfinishedRestoreStore::State> UnfinishedRestoreStore::readState() const
{
    State state;
    QFile file(m_path);
    if (!file.exists()) {
        return state;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        // Perhaps whole, perhaps busy: neither moved nor written over.
        qCWarning(lcUnfinishedRestores).noquote()
            << "The list of unfinished restores could not be opened:" << m_path << file.errorString();
        return std::nullopt;
    }
    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
    file.close();
    const bool readable = error.error == QJsonParseError::NoError && doc.isObject()
                          && doc.object().value(QStringLiteral("restores")).isArray();
    if (!readable) {
        // Never overwritten in silence: it may name a half-restored stick.
        // Two set aside within one millisecond would share a name, and
        // rename() never replaces: the next free name, so none is lost.
        const QString stamped = m_path + QStringLiteral(".unreadable-")
                                + QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMddTHHmmsszzz"));
        QString aside = stamped;
        for (int n = 1; QFileInfo::exists(aside); ++n) {
            aside = stamped + QLatin1Char('-') + QString::number(n);
        }
        if (!QFile::rename(m_path, aside)) {
            m_setAside.clear();
            qCWarning(lcUnfinishedRestores).noquote()
                << "The list of unfinished restores could not be read, nor set aside:" << m_path;
            return std::nullopt;
        }
        m_setAside = aside;
        qCWarning(lcUnfinishedRestores).noquote()
            << "The list of unfinished restores could not be read; kept as" << aside;
        // The new file says so, so the next reader does not take the
        // sticks it named for sticks with no record.
        state.setAside = aside;
        writeState(state);
        return std::nullopt;
    }
    const QJsonObject top = doc.object();
    for (const QJsonValue &value : top.value(QStringLiteral("restores")).toArray()) {
        UnfinishedRestore r = fromJson(value.toObject());
        if (!r.strongId.isEmpty()) {
            state.restores.push_back(std::move(r));
        }
    }
    state.setAside = top.value(QStringLiteral("setAside")).toString();
    if (!state.setAside.isEmpty() && !QFile::exists(state.setAside)) {
        // Taken away by the user: nothing is left that could name a stick.
        state.setAside.clear();
    }
    if (!state.setAside.isEmpty()) {
        m_setAside = state.setAside;
        for (const QJsonValue &value : top.value(QStringLiteral("known")).toArray()) {
            state.known.append(value.toString());
        }
    }
    return state;
}

void UnfinishedRestoreStore::noteKnown(State &state, const QString &strongId)
{
    if (!state.setAside.isEmpty() && !state.known.contains(strongId)) {
        state.known.append(strongId);
    }
}

bool UnfinishedRestoreStore::writeState(const State &state) const
{
    wroteInThisCall = true;
    return writeFile(state);
}

void UnfinishedRestoreStore::tellIfWritten() const
{
    // After the lock is let go: a listener may look the file up again.
    if (!std::exchange(wroteInThisCall, false)) {
        return;
    }
    std::function<void()> listener;
    {
        std::lock_guard lock(changeListenerMutex());
        listener = changeListener();
    }
    if (listener) {
        listener();
    }
}

void UnfinishedRestoreStore::setChangeListener(std::function<void()> listener)
{
    std::lock_guard lock(changeListenerMutex());
    changeListener() = std::move(listener);
}

bool UnfinishedRestoreStore::writeFile(const State &state) const
{
    if (state.restores.empty() && state.setAside.isEmpty()) {
        return !QFile::exists(m_path) || QFile::remove(m_path);
    }
    QJsonArray list;
    for (const UnfinishedRestore &r : state.restores) {
        list.append(toJson(r));
    }
    QJsonObject top{{QStringLiteral("restores"), list}};
    if (!state.setAside.isEmpty()) {
        top.insert(QStringLiteral("setAside"), state.setAside);
        top.insert(QStringLiteral("known"), QJsonArray::fromStringList(state.known));
    }
    if (!QDir().mkpath(QFileInfo(m_path).absolutePath())) {
        return false;
    }
    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    file.write(QJsonDocument(top).toJson(QJsonDocument::Indented));
    return file.commit();
}

namespace
{
// Held around every read and change of the file, across processes: a
// second Seabass waits its turn rather than writing over a record the
// first just put. Locked is false when the other did not let go in time.
struct FileLock
{
    explicit FileLock(const QString &path)
        : lock(path + QStringLiteral(".lock"))
    {
        QDir().mkpath(QFileInfo(path).absolutePath());
        lock.setStaleLockTime(30'000);
        locked = lock.tryLock(5'000);
        if (!locked) {
            qCWarning(lcUnfinishedRestores).noquote() << "The list of unfinished restores is held by another Seabass:"
                                                      << path;
        }
    }
    QLockFile lock;
    bool locked = false;
};
}  // namespace

UnfinishedRestoreStore::Result UnfinishedRestoreStore::find(const QString &strongId) const
{
    const auto result = findLocked(strongId);
    tellIfWritten();
    return result;
}

UnfinishedRestoreStore::Result UnfinishedRestoreStore::findLocked(const QString &strongId) const
{
    if (strongId.isEmpty()) {
        return {Lookup::Unknown, {}};
    }
    const FileLock lock(m_path);
    if (!lock.locked) {
        return {Lookup::Unknown, {}};
    }
    const auto state = readState();
    if (!state) {
        return {Lookup::Unknown, {}};
    }
    for (const UnfinishedRestore &r : state->restores) {
        if (r.strongId == strongId) {
            return {Lookup::Found, r};
        }
    }
    if (!state->setAside.isEmpty() && !state->known.contains(strongId)) {
        return {Lookup::Unknown, {}};
    }
    return {};
}

bool UnfinishedRestoreStore::put(const UnfinishedRestore &restore) const
{
    const auto result = putLocked(restore);
    tellIfWritten();
    return result;
}

bool UnfinishedRestoreStore::putLocked(const UnfinishedRestore &restore) const
{
    if (restore.strongId.isEmpty()) {
        return false;
    }
    const FileLock lock(m_path);
    if (!lock.locked) {
        return false;
    }
    // A file that cannot be parsed is set aside by readState(), so the
    // others it held are not lost to this write; one that cannot be
    // opened is not written over.
    auto state = readState();
    if (!state) {
        if (!QFile::exists(m_path)) {
            return false;
        }
        state = readState();
        if (!state) {
            return false;
        }
    }
    std::erase_if(state->restores, [&](const UnfinishedRestore &r) { return r.strongId == restore.strongId; });
    state->restores.push_back(restore);
    noteKnown(*state, restore.strongId);
    return writeState(*state);
}

bool UnfinishedRestoreStore::markStopped(const QString &strongId, const QString &stoppedUtc) const
{
    const auto result = markStoppedLocked(strongId, stoppedUtc);
    tellIfWritten();
    return result;
}

bool UnfinishedRestoreStore::markStoppedLocked(const QString &strongId, const QString &stoppedUtc) const
{
    if (strongId.isEmpty()) {
        return false;
    }
    const FileLock lock(m_path);
    if (!lock.locked) {
        return false;
    }
    auto state = readState();
    if (!state) {
        return false;
    }
    for (UnfinishedRestore &r : state->restores) {
        if (r.strongId == strongId) {
            r.stoppedUtc = stoppedUtc;
            return writeState(*state);
        }
    }
    return true;
}

bool UnfinishedRestoreStore::remove(const QString &strongId) const
{
    const auto result = removeLocked(strongId);
    tellIfWritten();
    return result;
}

bool UnfinishedRestoreStore::removeLocked(const QString &strongId) const
{
    if (strongId.isEmpty()) {
        return true;
    }
    const FileLock lock(m_path);
    if (!lock.locked) {
        return false;
    }
    auto state = readState();
    if (!state && QFile::exists(m_path)) {
        // Set aside just now: the new file takes the stick as known.
        state = readState();
    }
    if (!state) {
        return false;
    }
    const auto before = state->restores.size();
    std::erase_if(state->restores, [&](const UnfinishedRestore &r) { return r.strongId == strongId; });
    const bool wasUnknown = !state->setAside.isEmpty() && !state->known.contains(strongId);
    noteKnown(*state, strongId);
    return (state->restores.size() == before && !wasUnknown) || writeState(*state);
}

}  // namespace seabass::gui
