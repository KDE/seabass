// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QList>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <vector>

namespace seabass::gui
{

class StickBackupController;
class RestoreStickBackupController;
class StickJobs;

// One backup or restore as the bar at the foot of the window shows it, on
// every page (BackgroundSaveBar, #342): its controller, for the live
// progress, the keep or discard question and Cancel; whether a page has it;
// and how it ended while no page had it, until Close.
class StickJobItem : public QObject
{
    Q_OBJECT
    QML_ANONYMOUS
    Q_PROPERTY(QObject *controller READ controller CONSTANT)
    // "backup" or "restore".
    Q_PROPERTY(QString kind READ kind CONSTANT)
    // The paths the backup page was opened with, to open it again.
    Q_PROPERTY(QString rekordboxPath READ rekordboxPath CONSTANT)
    Q_PROPERTY(QString enginePath READ enginePath CONSTANT)
    // The stick's name as the job's sentences have it ("" when unknown).
    Q_PROPERTY(QString stickName READ stickName NOTIFY changed)
    Q_PROPERTY(bool hasPage READ hasPage NOTIFY changed)
    // How the run ended while no page had it, {kind, message} with the
    // controller's outcome() kind and, for "unread", the count of files
    // not read ({kind, message, unread}); empty while it runs, once
    // Closed, or when a page said it.
    Q_PROPERTY(QVariantMap result READ result NOTIFY changed)
    // Why the bar's "Keep what was copied" did nothing (another program
    // or Seabass window holds the stick's lock), what, why and what next;
    // "" otherwise. Gone once the question is answered.
    Q_PROPERTY(QString notice READ notice NOTIFY changed)

public:
    StickJobItem(StickJobs *jobs, QObject *controller, bool restore, const QString &rekordboxPath,
                 const QString &enginePath);

    QObject *controller() const { return m_controller; }
    QString kind() const { return m_restore ? QStringLiteral("restore") : QStringLiteral("backup"); }
    QString rekordboxPath() const { return m_rekordboxPath; }
    QString enginePath() const { return m_enginePath; }
    QString stickName() const;
    bool hasPage() const { return m_hasPage; }
    QVariantMap result() const { return m_result; }
    QString notice() const { return m_notice; }
    void setNotice(const QString &notice);

    // The bar shows the result: what the controller said with it counts as
    // seen, so the page opened later does not say it again (takeUnseen).
    // A verify that failed stays, for the page's question.
    Q_INVOKABLE void resultShown();
    // Close: the result goes, and with it the job once it has nothing else.
    Q_INVOKABLE void dismiss();

    void setHasPage(bool hasPage);
    void setResult(const QVariantMap &result);
    // Adds a sentence after the shown result's message, which stays.
    void appendToMessage(const QString &sentence);

signals:
    void changed();

private:
    StickJobs *m_jobs;
    QPointer<QObject> m_controller;
    bool m_restore;
    QString m_rekordboxPath;
    QString m_enginePath;
    bool m_hasPage = false;
    QVariantMap m_result;
    QString m_notice;
};

// The window's full stick backups and restores (#342). Owns their
// controllers, so a backup or a restore goes on when its page is left:
// a page asks for its controller here and gives it back when it goes,
// counted per page as EditSessionRegistry::openSession/closeSession
// count a library's pages.
//
// A controller outlives its last page while it has something to say:
// a run (backup, verify, compact, the keep or discard of a cancelled
// backup, a restore), a cancelled backup waiting for keep or discard,
// or an outcome no page saw. It is let go of once it has none of these
// and no page. A page opened again on the same stick (a backup), or
// any restore page while a restore runs or has news, gets the same
// controller, live, and the outcome it missed through takeUnseen().
//
// One backup or restore runs at a time (v1). The refusal itself is in
// DirectWriteHold::acquire, which every backup and restore passes;
// startRefusal is the same sentence for a page to show beside its
// disabled button.
//
// GUI thread only.
class StickJobs : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    // A backup or a restore of this window runs (verify and compact of a
    // backup too, and its keep or discard), or a cancelled backup waits for
    // keep or discard to be answered on its page.
    Q_PROPERTY(bool running READ running NOTIFY changed)
    // The controllers this keeps: those with a page, a run, a decision
    // or an outcome to show.
    Q_PROPERTY(QVariantList jobs READ jobs NOTIFY changed)
    // The same jobs as StickJobItems, for the bar on every page. Its list
    // changes only when a job comes or goes, so the bar's rows (open or
    // minimised) stay as they are while a job runs. A verify that failed
    // with no page keeps its job after Close, for the question only the
    // backup page asks; it goes once that page has seen it.
    Q_PROPERTY(QVariantList items READ items NOTIFY itemsChanged)
    // Why a backup or a restore may not start now (one runs already),
    // what, why and what next; empty when one may.
    Q_PROPERTY(QString startRefusal READ startRefusal NOTIFY changed)
    // An import of this window writes to some stick (#342). A page reads
    // it to ask importRefusal() again: changed() is sent whenever an
    // import starts or stops writing to any stick.
    Q_PROPERTY(bool importing READ importing NOTIFY changed)
    // What runs, for the window's question when it is closed: "backup",
    // "verify", "compact", "decide" (a keep or discard runs), "pending"
    // (one waits to be answered), "restore", or "".
    Q_PROPERTY(QString runningKind READ runningKind NOTIFY changed)
    // The name of the stick the running job has, or "".
    Q_PROPERTY(QString runningName READ runningName NOTIFY changed)
    // Stop and close was asked: every run stops, and a cancelled backup
    // keeps what it copied.
    Q_PROPERTY(bool stopping READ stopping NOTIFY changed)
    // Set while the window waits to close when the jobs are done (Close
    // when done): a backup cancelled meanwhile keeps what it copied, as
    // with Stop and close, rather than asking keep or discard under a
    // window that is about to go.
    Q_PROPERTY(bool closeWhenDone READ closeWhenDone WRITE setCloseWhenDone NOTIFY changed)
    // One calm line for the window when a cancelled backup's copied part
    // could not be kept on the way out (what, why, what next); empty
    // otherwise.
    Q_PROPERTY(QString closeNotice READ closeNotice NOTIFY changed)

public:
    static StickJobs *instance();
    static StickJobs *create(QQmlEngine *, QJSEngine *);

    // The backup page's controller for the stick the paths are on (either
    // one may be empty; the stick root is their parent, as
    // StickBackupController::configure() has it). Give it back with
    // close() when the page goes.
    // js-owner: C++, set where the controller is made.
    Q_INVOKABLE QObject *openBackup(const QString &rekordboxPath, const QString &enginePath);
    // The restore page's: the one that restores now or has an outcome no
    // page saw, else a new one.
    // js-owner: C++, set where the controller is made.
    Q_INVOKABLE QObject *openRestore(const QString &defaultBackupDirectory);
    // A page gives its controller back.
    Q_INVOKABLE void close(QObject *controller);
    // What the controller said while no page had it, oldest first, each
    // {kind: "feedback" | "verifyFailed", message, isError, title}; and
    // forgotten here. A "verifyFailed" is a question that ends in a delete,
    // and carries what was verified as "backup" (StickBackupController::
    // verifyFailed). It belongs to the stick it was asked for (#649), and a
    // job is found by its mount point: with another stick there it stays
    // here for its own, and where nobody can tell the sticks apart it is
    // said as "feedback", with where to delete the file.
    Q_INVOKABLE QVariantList takeUnseen(QObject *controller);
    // Stop and close: every run is cancelled, and a backup cancelled so
    // keeps what it copied (no keep or discard to ask: the window goes).
    Q_INVOKABLE void stopAll();
    // Says now what changed, not a turn later: the window that is closed
    // asks about what runs at that moment, in its words.
    Q_INVOKABLE void tellChanges();
    // Why a backup or a restore (`purpose`) of the stick at `root` may not
    // start now: an import writes to it (#342). The sentence
    // DirectWriteHold::acquire() refuses with; empty when none does.
    Q_INVOKABLE QString importRefusal(const QString &purpose, const QString &root) const;

    bool running() const;
    QVariantList jobs() const;
    QVariantList items() const;
    QString startRefusal() const;
    bool importing() const;
    QString runningKind() const;
    QString runningName() const;
    bool stopping() const { return m_stopping; }
    bool closeWhenDone() const { return m_closeWhenDone; }
    void setCloseWhenDone(bool on);
    QString closeNotice() const { return m_closeNotice; }

    // Tests: how many controllers this keeps.
    int countForTesting() const { return static_cast<int>(m_jobs.size()); }
    // Whether the job of `controller` gave up its refused automatic keep.
    bool forTestingKeepRefused(QObject *controller) const;

signals:
    void changed();
    void itemsChanged();
    // A restore changed what is on a stick (RestoreStickBackupController::
    // stickContentsChanged), page or none: the stick list reads again.
    void stickContentsChanged(const QString &targetRoot);

private:
    friend class StickJobItem;
    StickJobs();

    struct Job
    {
        QPointer<QObject> controller;
        bool restore = false;
        QString stickRoot;  // a backup's
        int pages = 0;
        QVariantList unseen;
        // The automatic keep (Stop and close, Close when done) was refused:
        // the copied part is left to the archive's journal recovery, and
        // the job no longer holds the window.
        bool keepRefused = false;
        // The bar's row; owned here, gone with the job.
        StickJobItem *item = nullptr;
        // Shown on the bar until Closed: the job is kept for it.
        bool resultOpen = false;
    };
    // The bar showed the controller's result, or it was Closed.
    void resultShown(QObject *controller);
    void dismiss(QObject *controller);

    Job *find(QObject *controller);
    void watch(Job &job);
    // Whether the controller runs something, or waits for keep or discard.
    static bool busy(const Job &job);
    static bool pendingDecision(const Job &job);
    // After the signals of a change have all been sent: lets go of a
    // controller with nothing left to show, keeps going with Stop and
    // close, and says what changed.
    void settleLater();
    void settle();

    std::vector<Job> m_jobs;
    bool m_settleQueued = false;
    bool m_stopping = false;
    bool m_closeWhenDone = false;
    QString m_closeNotice;
    // A cancelled backup keeps what it copied by itself (see settle()).
    bool keepsByItself() const { return m_stopping || m_closeWhenDone; }
    void forgetRefusedKeeps();
    // Why a keep was refused when another program or Seabass window holds
    // the stick's lock: one wording for the window's line on the way out
    // and the bar's note.
    static QString lockRefusalReason();
    static bool holdsWindow(const Job &job);
    // What running, startRefusal and the rest said last, so changed() is
    // sent once per change and not in the middle of one.
    QString m_lastState;
    QList<QObject *> m_lastItems;
};

}  // namespace seabass::gui
