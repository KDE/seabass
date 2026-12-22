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
// A task that had written when the stick went (class B) runs nothing by
// itself: it waits the same way, with no time limit, and once the very
// stick is back and checked clean it offers "Carry on" (carryOnOffered(),
// carryOnChanged()). The task takes it (takeCarryOn()) when the user
// presses the button, and plans again from a fresh read.
//
// Back with problems, either class: backWithProblems() says what the check
// found and that Check and Repair or a backup is the way on; nothing runs
// and nothing is offered. A restore (setDamageStillOffersCarryOn()) is
// offered "Carry on" past damaged files all the same, since it writes
// them again.
//
// Two sticks pulled, an empty strong identity, a stick not back within
// five minutes, a re-run pulled in its turn, or a run the user stopped:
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
        // A stick the task writes a whole library onto (a restore's
        // target): which library is on it when it comes back says nothing,
        // since the task may have put the backup's there already, or the
        // stick was blank. Only its strong identity tells it again.
        bool libraryMayBeReplaced = false;
    };

    // The task started on `sticks`; `what` names it in the toast ("The
    // copy to USB Stick X"). Their strong identities and library
    // ids are read now, while they are there. Drops anything waited for
    // from an earlier run.
    void begin(const QString &what, const std::vector<Stick> &sticks);
    // The task ended. `nothingWritten`: it changed nothing on any stick.
    // `lateCounts`: how it failed fits a stick that went, so a pull heard
    // only just after the end still counts (a refusal for another reason
    // does not). `nothingWaits`: the user stopped it, it succeeded, or it
    // ended for a reason of its own (a refusal, a throw): nothing waits.
    void end(bool nothingWritten, bool lateCounts = true, bool nothingWaits = false);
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
    // Said inside rerunNow() by a task that cannot start now (its page
    // runs something else): nothing starts by itself later, "Carry on" is
    // offered instead, and the user starts it.
    void offerCarryOnInstead();
    // "Carry on" is offered: the task had written, or could not run again
    // when its stick came back, and the very stick is back, checked clean.
    bool carryOnOffered() const { return m_carryOnOffered; }
    // The user pressed "Carry on": true when it was offered, and then it
    // is not any more.
    bool takeCarryOn();
    // The offer takeCarryOn() took, back: the run it was taken for was
    // refused before it began (a lock, a busy page), so nothing was
    // written and the user can press "Carry on" again.
    void returnCarryOn();

    // For a task that puts whole files back (a restore): a stick back with
    // damaged files still offers "Carry on", with backWithAdvice() saying
    // what was found. A stick back read-only, as another library, or not
    // checkable refuses as for any task (problemBlocksAnyWrite()).
    void setDamageStillOffersCarryOn(bool offers) { m_damageStillOffersCarryOn = offers; }
    bool running() const { return m_running; }
    bool waiting() const { return m_watch.armed(); }
    // The stick waited for: the one that went (a task may work on two).
    QString waitingFor() const { return m_watch.armed() ? m_watch.mountPoint() : QString(); }
    // Anything left that could run again or be offered: a stick waited
    // for, a late pull still listened for, or "Carry on" offered.
    bool pending() const { return m_watch.armed() || m_settle.isActive() || m_carryOnOffered; }
    bool pulledWhileRunning() const { return m_pulled.size() > 0; }

    StickReturnWatch &watchForTesting() { return m_watch; }
    // How long after a run that wrote nothing a pull still counts.
    void setSettleMsForTesting(int ms) { m_settle.setInterval(ms); }
    // How long the stick that went is waited for.
    void setWaitLimitMsForTesting(int ms) { m_waitLimit.setInterval(ms); }

signals:
    void rerunNow();
    void carryOnChanged();
    // The stick is back, but the check found problems: `message` says what
    // and what to do, for the page to show as its error.
    void backWithProblems(const QString &message);
    // The stick is back with problems Carry On writes over (see
    // setDamageStillOffersCarryOn()): "Carry on" is offered, and `message`
    // says what was found, for the page to show beside it.
    void backWithAdvice(const QString &message);
    // waiting() changed.
    void waitingChanged();
    // The stick went again while Carry On was offered: the offer is
    // dropped, and the page says so rather than going quiet.
    void offerLostToAPull();

private:
    struct Tracked {
        Stick stick;
        QString strongId;
        QString libraryId;
        // The catalogs on it at begin(): each must still be there when it
        // is back.
        QStringList catalogs;
    };

    void onStickGone(const QString &mountPoint);
    void onCameBackClean();
    void onCameBackWithProblems(const QStringList &problems);
    void armIfOnePulled();
    bool allSticksStillThere() const;
    void setCarryOnOffered(bool offered);

    QString m_what;
    std::vector<Tracked> m_sticks;
    std::vector<int> m_pulled;
    bool m_running = false;
    bool m_inRerun = false;    // rerunNow() is being said
    bool m_thisIsRerun = false;  // the run began from a rerunNow()
    bool m_holdToast = false;    // announceWhenStarted() was said
    bool m_carryOnWait = false;  // what is waited for offers "Carry on", runs nothing
    bool m_carryOnOffered = false;
    bool m_damageStillOffersCarryOn = false;
    QString m_heldToast;
    StickReturnWatch m_watch;
    QTimer m_settle;
    QTimer m_waitLimit;
};

}  // namespace seabass::gui
