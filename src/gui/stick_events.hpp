// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QString>

namespace seabass::gui
{

// One process-wide place that says a stick went away. MediaController
// tells it; every AsyncRequest listens, so a page reading a stick that
// was pulled ends its read with an error instead of waiting for I/O on a
// device that is gone. Pages are QML-instantiated and never see the
// MediaController, which is why this is a singleton and not a pointer
// handed around. See docs/async-requests.md, rule 6.
class StickEvents : public QObject
{
    Q_OBJECT

public:
    static StickEvents &instance();

    // Also tells the background prefetches and the tasks waiting on them
    // (application::PrefetchRegistry, #229).
    void announceStickGone(const QString &mountPoint);
    // A stick appeared at `mountPoint`, its strong identity `strongId`
    // (StickIdentity::strongId(); empty for a weak or no identity).
    // `identityStrength` is how surely it is one that went away before
    // ("hardware", "filesystem", "weak"; empty for a stick nobody was
    // waiting for). A task that waited for its stick carries on only when
    // this is that very stick, at the same place (PrefetchRegistry::
    // stickBack), its USB serial `serial` too where it has one: an exact
    // copy has the same strong identity (#626).
    void announceStickBack(const QString &mountPoint, const QString &identityStrength, const QString &strongId,
                           const QString &serial = {});
    // The folder library at `mountPoint` was closed: a task waiting to
    // write it ends.
    void announceLibraryClosed(const QString &mountPoint);
    // The backup browsed at `root` is about to be closed: the player lets go
    // of a song from it (#621).
    void announceBrowsedBackupClosing(const QString &root) { emit browsedBackupClosing(root); }
    // A write rewrote what is on a stick after the page that made it had
    // gone, so nobody was left to ask for a re-detect. MediaController
    // listens.
    void announceStickContentsChanged(const QString &stickRoot) { emit stickContentsChanged(stickRoot); }

    // A save or an undo is about to move or remove this file, or waits
    // to: the player lets go of it (#271). From any thread.
    void announceFileGoing(const QString &path) { emit fileGoing(path); }

signals:
    void fileGoing(const QString &path);
    void browsedBackupClosing(const QString &root);
    void stickGone(const QString &mountPoint);
    // Any stick: whether it is the one that went is for the listener.
    // `identityStrength` and `strongId` as announceStickBack() was given
    // them (StickReturnWatch, #232).
    void stickBack(const QString &mountPoint, const QString &identityStrength, const QString &strongId);
    void stickContentsChanged(const QString &stickRoot);

private:
    StickEvents() = default;
};

}  // namespace seabass::gui
