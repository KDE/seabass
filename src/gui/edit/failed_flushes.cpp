// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/failed_flushes.hpp"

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
Q_LOGGING_CATEGORY(lcFailedFlushes, "seabass.restore.flushes")

// The backup as it is now: one updated since can hold other songs.
QString stampOf(const QString &backup)
{
    return backup + QLatin1Char('|') + QString::number(QFileInfo(backup).lastModified().toMSecsSinceEpoch());
}

// Of a stick without a strong identity.
const QString PlaceKey = QStringLiteral("at:");

std::mutex &storeMutex()
{
    static std::mutex mutex;
    return mutex;
}

// The file's text as this run last wanted it, by path, where it could not
// be written.
QMap<QString, QByteArray> &unwritten()
{
    static QMap<QString, QByteArray> texts;
    return texts;
}

std::function<void()> &changeListener()
{
    static std::function<void()> listener;
    return listener;
}
}  // namespace

FailedFlushStore::FailedFlushStore()
    : FailedFlushStore(QString::fromStdString(
          seabass::pathToGenericUtf8(infrastructure::local::appDataDirectory() / "failed-flushes.json")))
{
}

FailedFlushStore::FailedFlushStore(QString path)
    : m_path(std::move(path))
{
}

QString FailedFlushStore::keyFor(const QString &strongId, const QString &mountPoint)
{
    return strongId.isEmpty() ? PlaceKey + mountPoint : strongId;
}

FailedFlushStore::Notes FailedFlushStore::read() const
{
    QByteArray text = unwritten().value(m_path);
    if (text.isEmpty()) {
        QFile file(m_path);
        if (!file.exists()) {
            return {};
        }
        if (!file.open(QIODevice::ReadOnly)) {
            qCWarning(lcFailedFlushes).noquote() << "could not read" << m_path << file.errorString();
            return {};
        }
        text = file.readAll();
    }
    Notes notes;
    const QJsonArray list = QJsonDocument::fromJson(text).object().value(QStringLiteral("sticks")).toArray();
    for (const QJsonValue &value : list) {
        const QJsonObject o = value.toObject();
        Note note;
        note.mountPoint = o.value(QStringLiteral("mountPoint")).toString();
        note.flush.unplugged = o.value(QStringLiteral("unplugged")).toBool();
        note.flush.again = o.value(QStringLiteral("again")).toBool();
        note.flush.onlyPulled = o.value(QStringLiteral("onlyPulled")).toBool();
        for (const QJsonValue &backup : o.value(QStringLiteral("cutBackups")).toArray()) {
            note.cutBackups.append(backup.toString());
        }
        note.wholeBackup = o.value(QStringLiteral("wholeBackup")).toString();
        if (const QString key = o.value(QStringLiteral("stick")).toString(); !key.isEmpty()) {
            notes.insert(key, note);
        }
    }
    return notes;
}

void FailedFlushStore::update(const std::function<bool(Notes &)> &change) const
{
    std::function<void()> listener;
    {
        const std::lock_guard<std::mutex> mine(storeMutex());
        // Asked for every stick that goes: nothing to do without a note.
        const bool any = QFile::exists(m_path) || unwritten().contains(m_path);
        if (Notes none; !any && !change(none)) {
            return;
        }
        QDir().mkpath(QFileInfo(m_path).absolutePath());
        // Another Seabass; one that does not let go is not waited for long.
        QLockFile lock(m_path + QStringLiteral(".lock"));
        lock.setStaleLockTime(30'000);
        const bool locked = lock.tryLock(2'000);
        Notes notes = read();
        if (!change(notes)) {
            return;
        }
        QJsonArray list;
        for (auto it = notes.cbegin(); it != notes.cend(); ++it) {
            list.append(QJsonObject{{QStringLiteral("stick"), it.key()},
                                    {QStringLiteral("mountPoint"), it->mountPoint},
                                    {QStringLiteral("unplugged"), it->flush.unplugged},
                                    {QStringLiteral("again"), it->flush.again},
                                    {QStringLiteral("onlyPulled"), it->flush.onlyPulled},
                                    {QStringLiteral("cutBackups"), QJsonArray::fromStringList(it->cutBackups)},
                                    {QStringLiteral("wholeBackup"), it->wholeBackup}});
        }
        const QByteArray text = QJsonDocument(QJsonObject{{QStringLiteral("sticks"), list}}).toJson();
        QSaveFile file(m_path);
        if (locked && file.open(QIODevice::WriteOnly) && file.write(text) == text.size() && file.commit()) {
            unwritten().remove(m_path);
        } else {
            qCWarning(lcFailedFlushes).noquote() << "could not write" << m_path << file.errorString();
            unwritten().insert(m_path, text);
        }
        listener = changeListener();
    }
    if (listener) {
        listener();
    }
}

std::optional<application::EarlierFailedFlush> FailedFlushStore::find(const QString &key, const QString &backup) const
{
    const std::lock_guard<std::mutex> mine(storeMutex());
    const Notes notes = read();
    const auto it = notes.constFind(key);
    if (it == notes.cend() || (!backup.isEmpty() && it->wholeBackup == stampOf(backup))) {
        return std::nullopt;
    }
    application::EarlierFailedFlush flush = it->flush;
    flush.onlyThePlace = key.startsWith(PlaceKey);
    return flush;
}

FailedFlushStore::Note &FailedFlushStore::noteOf(Notes &notes, const QString &key, const QString &mountPoint, const QString &backup)
{
    if (!notes.contains(key)) {
        notes[key].flush = {.unplugged = true, .again = false, .onlyPulled = true};
    }
    Note &note = notes[key];
    note.mountPoint = mountPoint;
    if (!note.cutBackups.contains(backup)) {
        note.cutBackups.append(backup);
    }
    note.wholeBackup.clear();  // written over from here on
    return note;
}

void FailedFlushStore::noteFailed(const QString &key, const QString &mountPoint, const QString &backup) const
{
    update([&](Notes &notes) {
        Note &note = noteOf(notes, key, mountPoint, backup);
        note.flush.again = note.flush.again || (note.flush.unplugged && !note.flush.onlyPulled);
        note.flush.unplugged = false;
        note.flush.onlyPulled = false;
        return true;
    });
}

void FailedFlushStore::noteWriting(const QString &key, const QString &mountPoint, const QString &backup) const
{
    update([&](Notes &notes) {
        noteOf(notes, key, mountPoint, backup);
        return true;
    });
}

void FailedFlushStore::notePulled(const QString &key, const QString &mountPoint, const QString &backup) const
{
    update([&](Notes &notes) {
        noteOf(notes, key, mountPoint, backup).flush.unplugged = true;
        return true;
    });
}

void FailedFlushStore::noteSound(const QString &key, const QString &backup) const
{
    update([&](Notes &notes) {
        const auto it = notes.find(key);
        if (it == notes.end()) {
            return false;
        }
        it->cutBackups.removeAll(backup);
        // By its place alone: that stick was looked at, and the next one there
        // may be another. The note does not follow every stick put in.
        if (it->cutBackups.isEmpty() || key.startsWith(PlaceKey)) {
            notes.erase(it);
            return true;
        }
        // The stick took all of it: what failed before that is over.
        it->flush = {.unplugged = true, .again = false, .onlyPulled = true};
        it->wholeBackup = stampOf(backup);
        return true;
    });
}

void FailedFlushStore::remove(const QString &key) const
{
    update([&](Notes &notes) { return notes.remove(key) > 0; });
}

bool FailedFlushStore::noteUnplugged(Notes &notes, const std::function<bool(const QString &key, const Note &)> &gone)
{
    bool changed = false;
    for (auto it = notes.begin(); it != notes.end();) {
        if (it->flush.unplugged || !gone(it.key(), *it)) {
            ++it;
            continue;
        }
        changed = true;
        it->flush.unplugged = true;
        if (it.key().startsWith(PlaceKey)) {
            // The next stick there may be another one: it is looked at, and
            // not told that it failed before.
            it->flush.again = false;
            it->flush.onlyPulled = true;
        }
        ++it;
    }
    return changed;
}

void FailedFlushStore::stickGone(const QString &mountPoint) const
{
    update([&](Notes &notes) {
        return noteUnplugged(notes, [&](const QString &, const Note &note) { return note.mountPoint == mountPoint; });
    });
}

void FailedFlushStore::sticksAtStart(const QMap<QString, QString> &keyByMountPoint) const
{
    update([&](Notes &notes) {
        return noteUnplugged(notes, [&](const QString &key, const Note &note) {
            const QString now = keyByMountPoint.value(note.mountPoint);
            const bool cannotTell = now.startsWith(PlaceKey) && !key.startsWith(PlaceKey);
            return now != key && !cannotTell;
        });
    });
}

void FailedFlushStore::setChangeListener(std::function<void()> listener)
{
    const std::lock_guard<std::mutex> mine(storeMutex());
    changeListener() = std::move(listener);
}

}  // namespace seabass::gui
