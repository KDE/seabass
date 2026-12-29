// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QMap>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>

#include "application/use_cases/restore_stick_backup.hpp"

namespace seabass::gui
{

// The sticks a restore or a clone wrote to whose flush failed (#532), or that
// were pulled while it wrote (#604, noted as unplugged already, and from the
// first write on: the computer can go off), kept
// on this computer: its memory, in which the lost files still read well,
// outlives a restart of Seabass. A note stands until the stick is seen gone
// (or is not there as Seabass starts), is kept after that so that a second
// failure can be told from the first, and goes with a restore that ends
// well, or a format.
//
// Usable from any thread. A note that cannot be written is kept for this run.
class FailedFlushStore
{
public:
    // appDataDirectory()/"failed-flushes.json".
    FailedFlushStore();
    // A test's own file.
    explicit FailedFlushStore(QString path);

    // The key of the stick at `mountPoint`: its strong identity, or without
    // one the place. Once that stick is unplugged, its note only says to
    // compare whatever is there next, once.
    static QString keyFor(const QString &strongId, const QString &mountPoint);

    // For a run of `backup`: nothing when it has been put on the stick whole
    // since, though another backup's files are still in doubt.
    std::optional<application::EarlierFailedFlush> find(const QString &key, const QString &backup = {}) const;
    void noteFailed(const QString &key, const QString &mountPoint, const QString &backup = {}) const;
    // Before the first write of a run of `backup`. A note that is there stays.
    void noteWriting(const QString &key, const QString &mountPoint, const QString &backup) const;
    // The stick was pulled while files were written to it. Also without an
    // identity: whatever stick is at that place next is compared once.
    void notePulled(const QString &key, const QString &mountPoint, const QString &backup = {}) const;
    // What the run of `backup` wrote is on the stick. The note goes, unless
    // another backup was cut short there: songs only that one has were not
    // looked at (#604). remove() after an exact run: no other song is there.
    void noteSound(const QString &key, const QString &backup) const;
    void remove(const QString &key) const;
    // The stick at `mountPoint` is gone.
    void stickGone(const QString &mountPoint) const;
    // As Seabass starts: the key of the stick at each place. A note about
    // any other is of a stick that was unplugged meanwhile; not where a stick
    // is whose identity could not be read: it can be the same one.
    void sticksAtStart(const QMap<QString, QString> &keyByMountPoint) const;

    // Called after every change, from the thread that made it.
    static void setChangeListener(std::function<void()> listener);

private:
    struct Note
    {
        QString mountPoint;
        application::EarlierFailedFlush flush;
        QStringList cutBackups;  // whose files may be there without all of their content
        QString wholeBackup;     // the last one that was put there whole since, as it was then (stampOf())
    };
    using Notes = QMap<QString, Note>;
    Notes read() const;
    // Under the lock: what `change` makes of the notes, written when it
    // says that it changed them.
    void update(const std::function<bool(Notes &)> &change) const;
    static Note &noteOf(Notes &notes, const QString &key, const QString &mountPoint, const QString &backup);
    static bool noteUnplugged(Notes &notes, const std::function<bool(const QString &key, const Note &)> &gone);

    QString m_path;
};

}  // namespace seabass::gui
