// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/failed_flushes.hpp"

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
                                    {QStringLiteral("onlyPulled"), it->flush.onlyPulled}});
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

std::optional<application::EarlierFailedFlush> FailedFlushStore::find(const QString &key) const
{
    const std::lock_guard<std::mutex> mine(storeMutex());
    const Notes notes = read();
    const auto it = notes.constFind(key);
    return it == notes.cend() ? std::nullopt : std::optional(it->flush);
}

void FailedFlushStore::noteFailed(const QString &key, const QString &mountPoint) const
{
    update([&](Notes &notes) {
        Note &note = notes[key];
        note.mountPoint = mountPoint;
        note.flush.again = note.flush.again || (note.flush.unplugged && !note.flush.onlyPulled);
        note.flush.unplugged = false;
        note.flush.onlyPulled = false;
        return true;
    });
}

void FailedFlushStore::notePulled(const QString &key, const QString &mountPoint) const
{
    update([&](Notes &notes) {
        const bool known = notes.contains(key);
        Note &note = notes[key];
        note.mountPoint = mountPoint;
        note.flush.onlyPulled = !known || note.flush.onlyPulled;
        note.flush.unplugged = true;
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
        if (it.key().startsWith(PlaceKey)) {
            it = notes.erase(it);  // the next stick there may be another one
        } else {
            it->flush.unplugged = true;
            ++it;
        }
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
