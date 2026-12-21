// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "gui/edit/stick_return_watch.hpp"

#include <QObject>
#include <QTimer>
#include <QString>

#include <vector>

namespace seabass::gui
{

// A task whose stick was pulled before it wrote anything runs again by
// itself once that very stick is back (#232, class A). The task says what
// it works on when it starts (begin) and how it ended (end); this notes a
// pull of any of its sticks in between and, when exactly one went and the
// task wrote nothing, waits for that one with a StickReturnWatch. Back at
// the same place, with the same strong identity and the same library, and
// with the check finding nothing, it says rerunNow() and announces a
// toast (EditSessionRegistry::taskRunsAgain) naming the task and why.
//
// What runs again is the task's start() from a fresh read: it takes its
// hold again, so a stick swapped in the meantime is still refused there.
//
// Two sticks pulled, an empty strong identity, a stick back with problems,
// a stick not back within five minutes, or a re-run pulled in its turn:
// nothing runs again; the task's own message stays.
//
// GUI thread only.
class PulledTaskRerun : public QObject
{
    Q_OBJECT

public:
    explicit PulledTaskRerun(QObject *parent = nullptr);
    ~PulledTaskRerun() override;

    struct Stick {
        QString mountPoint;
        QString rekordboxPath;
        QString enginePath;
    };

    // The task started on `sticks`; `what` names it in the toast ("The
    // copy to USB Stick X"). Their strong identities and library
    // ids are read now, while they are there. Drops anything waited for
    // from an earlier run.
    void begin(const QString &what, const std::vector<Stick> &sticks);
    // The task ended. `nothingWritten`: it changed nothing on any stick.
    // `lateCounts`: how it failed fits a stick that went, so a pull heard
    // only just after the end still counts (a refusal for another reason
    // does not).
    void end(bool nothingWritten, bool lateCounts = true);
    // Nothing is to run again (the page went, the user started something
    // else).
    void cancel();
    // Said inside rerunNow() by a task that lists the stick again before
    // it knows whether anything is left to do: the toast waits for
    // started(), and is never said when the run ends first.
    void announceWhenStarted();
    // The re-run really works on the stick now: says the toast held back
    // by announceWhenStarted().
    void started();

    bool running() const { return m_running; }
    bool waiting() const { return m_watch.armed(); }
    bool pulledWhileRunning() const { return m_pulled.size() > 0; }

    StickReturnWatch &watchForTesting() { return m_watch; }
    // How long after a run that wrote nothing a pull still counts.
    void setSettleMsForTesting(int ms) { m_settle.setInterval(ms); }
    // How long the stick that went is waited for.
    void setWaitLimitMsForTesting(int ms) { m_waitLimit.setInterval(ms); }

signals:
    void rerunNow();

private:
    struct Tracked {
        Stick stick;
        QString strongId;
        QString libraryId;
    };

    void onStickGone(const QString &mountPoint);
    void onCameBackClean();
    void armIfOnePulled();

    QString m_what;
    std::vector<Tracked> m_sticks;
    std::vector<int> m_pulled;
    bool m_running = false;
    bool m_inRerun = false;    // rerunNow() is being said
    bool m_thisIsRerun = false;  // the run began from a rerunNow()
    bool m_holdToast = false;    // announceWhenStarted() was said
    QString m_heldToast;
    StickReturnWatch m_watch;
    QTimer m_settle;
    QTimer m_waitLimit;
};

}  // namespace seabass::gui
