// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QMap>
#include <QString>

#include <functional>
#include <optional>

#include "application/use_cases/restore_stick_backup.hpp"

namespace seabass::gui
{

// The sticks a restore or a clone wrote to whose flush failed (#532), or that
// were pulled while it wrote (#604, noted as unplugged already), kept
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
    // one the place, whose note goes as soon as that stick does.
    static QString keyFor(const QString &strongId, const QString &mountPoint);

    std::optional<application::EarlierFailedFlush> find(const QString &key) const;
    void noteFailed(const QString &key, const QString &mountPoint) const;
    // The stick was pulled while files were written to it. Also without an
    // identity: whatever stick is at that place next is compared once.
    void notePulled(const QString &key, const QString &mountPoint) const;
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
    };
    using Notes = QMap<QString, Note>;
    Notes read() const;
    // Under the lock: what `change` makes of the notes, written when it
    // says that it changed them.
    void update(const std::function<bool(Notes &)> &change) const;
    static bool noteUnplugged(Notes &notes, const std::function<bool(const QString &key, const Note &)> &gone);

    QString m_path;
};

}  // namespace seabass::gui
