// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace seabass::gui
{

// A task whose stick was pulled while it ran waits here for that stick to
// come back (#232). Nothing carries on without a quick check first:
// nobody knows what happened to the stick in between (a player wrote to
// it, it was pulled in the middle of a write).
//
// Armed with where the stick was, its strong (hardware) identity and the
// library id the task worked on. It answers only when the very stick is
// back at the same place and holds the same library:
//  - StickEvents::stickBack at the armed mount point;
//  - its strong id the armed one (an empty one on either side is never
//    the same stick: a weak identity says nothing);
//  - the library id there now the armed one (a stick formatted or given
//    another library in between is another library).
// Then the check (stickProblemsBeforeCarryingOn) runs off the GUI thread,
// bounded in time: no answer in time is "could not check", which carries
// nothing on. The watch disarms itself before it answers, once.
//
// What the task does with the answer is the task's: one that had not
// written re-runs from a fresh read, one that had offers "Carry on".
//
// GUI thread only.
class StickReturnWatch : public QObject
{
    Q_OBJECT

public:
    explicit StickReturnWatch(QObject *parent = nullptr);
    ~StickReturnWatch() override;

    // Waits for the stick at `mountPoint`. `rekordboxPath` and
    // `enginePath` (either may be empty) are what the check reads; with
    // both empty (a stick only written to, such as one holding a backup)
    // the system must not have mounted it read-only; the check is then
    // asked with both empty (the real one finds nothing to read).
    // `mustStillBeThere`: files (the catalogs) that were on the stick when
    // the task began; one that is gone is a problem, not a clean return.
    // Arming again replaces what was armed; a check under way is dropped.
    void arm(const QString &mountPoint, const QString &strongId, const QString &libraryId,
             const QString &rekordboxPath, const QString &enginePath, const QStringList &mustStillBeThere = {});
    void disarm();
    bool armed() const { return m_armed; }
    // The stick waited for, while armed().
    QString mountPoint() const { return m_mountPoint; }
    bool checking() const { return m_checking; }

    // The library id at a mount point now, in the form of the one given to
    // arm() (StickIdentity::libraryId), worked out without the registry.
    // Called on the check's own thread, under the time limit, so it must
    // not touch GUI objects. Unset, the library is not compared; an empty
    // answer is "could not tell".
    using LibraryIdAt = std::function<QString(const QString &mountPoint)>;
    void setLibraryIdAt(LibraryIdAt libraryIdAt) { m_libraryIdAt = std::move(libraryIdAt); }

    // Tests: stand-ins for the check and its time limit.
    using Check = std::function<std::vector<std::string>(const std::string &rekordboxPath,
                                                         const std::string &enginePath)>;
    void setCheck(Check check) { m_check = std::move(check); }
    // Tests: whether the stick at a mount point is mounted read-only
    // (infrastructure::media::isMountedReadOnly when unset).
    using ReadOnlyAt = std::function<bool(const std::string &mountPoint)>;
    void setReadOnlyAt(ReadOnlyAt readOnlyAt) { m_readOnlyAt = std::move(readOnlyAt); }
    void setTimeLimit(int milliseconds) { m_timer.setInterval(milliseconds); }

    // The answer to the stick that came back. Called from the slot that
    // announced it, or from the check's end.
    void onStickBack(const QString &mountPoint, const QString &identityStrength, const QString &strongId);

signals:
    // The same stick, same place, same library, and the check found
    // nothing.
    void cameBackClean();
    // The same stick came back, but the check found `problems` (or could
    // not finish in time: then that is the one problem).
    void cameBackWithProblems(const QStringList &problems);
    // armed() changed: a page that says "waiting for the stick" follows it.
    void armedChanged();

private:
    void finish(const std::vector<std::string> &problems);

    bool m_armed = false;
    bool m_checking = false;
    QString m_mountPoint;
    QString m_strongId;
    QString m_libraryId;
    QString m_rekordboxPath;
    QString m_enginePath;
    QStringList m_mustStillBeThere;
    LibraryIdAt m_libraryIdAt;
    Check m_check;
    ReadOnlyAt m_readOnlyAt;
    QTimer m_timer;
    // Bumped on every arm, disarm and answer: a check that ends after its
    // run was dropped finds another number and says nothing.
    std::shared_ptr<int> m_run = std::make_shared<int>(0);
    // Set while the last check's thread still runs, also after its run was
    // dropped: a stick that hangs gets one stuck thread, not one per return.
    std::shared_ptr<std::atomic<bool>> m_previousCheckRunning;
};

}  // namespace seabass::gui
