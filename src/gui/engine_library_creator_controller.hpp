// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>

#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/pulled_task_rerun.hpp"
#include <QQmlEngine>

#include <functional>
#include <memory>

#include "application/ports/cancellation_token.hpp"
#include "gui/engine_library_creation_task.hpp"
#include "gui/qt_progress_reporter.hpp"

namespace seabass::gui
{

// Wraps infrastructure::engine::EngineLibraryCreator for QML. See that
// class's own doc comment for exactly what is and isn't carried over
// from the rekordbox source, and docs/experimental-features.md for its
// history: it's the first thing in this codebase that fabricates an
// entire new database from scratch rather than modifying an existing,
// already-recognized one, so it stayed experimental until a Prime 4
// took a created 3.x library (2026-11-08); it graduated on 2026-11-19.
class EngineLibraryCreatorController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // True while a cancel would still leave the stick untouched (the
    // scan and the scratch build); false once the copy to the stick has
    // started.
    Q_PROPERTY(bool cancellable READ cancellable NOTIFY cancellableChanged)
    Q_PROPERTY(QString libraryId READ libraryId NOTIFY busyChanged)
    Q_PROPERTY(int scanCurrent READ scanCurrent NOTIFY scanProgressChanged)
    Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressChanged)
    // "Scanning rekordbox" while reading, then "Creating Engine Library"
    // while writing -- both real, ticking phases, not a static message,
    // so a library of any real size doesn't look indistinguishable from
    // a hang (see EngineLibraryCreator::create()'s own progress-reporter
    // parameter for why the write side in particular needs this).
    Q_PROPERTY(QString currentPhase READ currentPhase NOTIFY currentPhaseChanged)
    // Bytes a second the copy to the stick has written, measured after a
    // flush of the stick; 0 in every other phase and before the first
    // flush, and always 0 where the stick cannot be flushed.
    Q_PROPERTY(double writeSpeed READ writeSpeed NOTIFY writeSpeedChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    // A create pulled out in its copy onto the stick, the very stick back
    // and checked: it can carry on (#232). carryOnRemoves lists what of
    // the stopped copy is still on the stick and goes before the create
    // runs again; the page shows it and asks first.
    Q_PROPERTY(bool canCarryOn READ canCarryOn NOTIFY carryOnChanged)
    Q_PROPERTY(QStringList carryOnRemoves READ carryOnRemoves NOTIFY carryOnChanged)

public:
    explicit EngineLibraryCreatorController(QObject *parent = nullptr);
    ~EngineLibraryCreatorController() override;

    bool busy() const { return m_busy; }
    bool cancellable() const;
    QString libraryId() const { return m_libraryId; }
    int scanCurrent() const { return m_scanCurrent; }
    int scanTotal() const { return m_scanTotal; }
    QString currentPhase() const { return m_currentPhase; }
    double writeSpeed() const { return m_writeSpeed; }
    QString errorMessage() const { return m_errorMessage; }
    QString statusMessage() const { return m_statusMessage; }
    bool canCarryOn() const;
    QStringList carryOnRemoves() const { return m_carryOnRemoves; }

    // rekordboxPath: the stick's PIONEER root, scanned fresh (so the
    // library created reflects the current state of the rekordbox
    // export, not a stale earlier scan). schemaGeneration: 0=V1, 1=V2,
    // 2=V3 -- see infrastructure::engine::EngineSchemaGeneration; exposed
    // as a plain int since QML enums would need their own registration
    // for a value used nowhere else in this app.
    // stickLabel only names this instance in the lock cookie other
    // instances see.
    // The page shows the stick at `rekordboxPath`: create() writes only to
    // that stick, not to another one put in its place since (#383).
    Q_INVOKABLE void readStick(const QString &rekordboxPath);
    Q_INVOKABLE void create(const QString &rekordboxPath, int schemaGeneration, const QString &stickLabel = {});
    // Stops the build before the next track; nothing is left on the stick.
    Q_INVOKABLE void cancelWrite();
    // "Carry on": the stick there must be the one the create wrote to.
    // Then what the stopped copy left is looked at: when any of it is not
    // as the copy left it, nothing happens but a message that says what
    // is there. When some of it is there, carryOnRemoves lists it and
    // confirmCarryOn() is the OK; when none is, the create runs again.
    Q_INVOKABLE void carryOn();
    // The OK: the same stick still, the leftovers looked at once more and
    // removed under the stick's lock, then the create runs again.
    Q_INVOKABLE void confirmCarryOn();
    // Not now: the list goes, the offer stays.
    Q_INVOKABLE void keepCarryOnForLater();

    // Runs again by itself when the stick was pulled before the copy onto
    // it began and that very stick is back (#232).
    PulledTaskRerun &rerunForTesting() { return m_rerun; }
    // Stands in for runEngineLibraryCreation() on the worker thread; an
    // empty function puts the real one back.
    using RunForTesting = std::function<EngineLibraryCreationTaskResult(const QString &rekordboxPath)>;
    static void setRunForTesting(RunForTesting run);

signals:
    void busyChanged();
    void cancellableChanged();
    // {written, total, unit, verb, cancelled, error, detail, notes}, the
    // OperationSummaryDialog shape; notes says what the copy of
    // rekordbox's analysis did, when Preferences asks for one.
    void writeFinished(const QVariantMap &summary);
    // Another instance is editing this library; nothing was created.
    void lockRefused(const QVariantMap &holder);
    void scanProgressChanged();
    void currentPhaseChanged();
    void writeSpeedChanged();
    void errorMessageChanged();
    void statusMessageChanged();
    void carryOnChanged();

private:
    void onCreateFinished();
    void setBusy(bool busy);
    void setScanProgress(int current, int total);
    void setCurrentPhase(const QString &phase);
    void setWriteSpeed(double bytesPerSecond);
    void setErrorMessage(const QString &message);
    void setStatusMessage(const QString &message);
    std::shared_ptr<QtProgressReporter> makeReporter();

    QFutureWatcher<EngineLibraryCreationTaskResult> m_watcher;
    bool m_busy = false;
    // The library's lock for the write, given back by the write's ending
    // or, if the page goes first, by the destructor once the write is
    // over. It was a bare enterDirectWrite() released only by the ending,
    // which never ran for a page destroyed mid-create: the lock and
    // anyWriting stayed on until the app quit.
    DirectWriteHold m_writeHold;
    // Which library the lock is for, for the locked dialog.
    QString m_libraryId;
    // The stick being written, for what the destructor hands on.
    QString m_rekordboxPath;
    // What readStick() read: the path and the strong id of the stick there
    // (empty when it had none).
    QString m_readPath;
    QString m_strongIdAtRead;
    application::CancellationToken m_cancel;
    // What create() was last asked, for a run again (#232).
    int m_lastSchema = 0;
    QString m_lastLabel;
    PulledTaskRerun m_rerun;
    // What the last copy that was stopped made on the stick, and what of it
    // the page was shown (#232).
    std::vector<infrastructure::engine::MadeOnTarget> m_madeOnStick;
    // Counts each new m_madeOnStick, so a look at the stick that ends
    // after another run answers nothing.
    quint64 m_madeOnStickGeneration = 0;
    // carryOn() is looking at the stick in a worker: no second press.
    bool m_carryOnLooking = false;
    // create(), with what a stopped copy left removed first, in the worker
    // and under the hold (#232).
    // Only paths in `shown` (what the page listed) may go.
    void startCreate(const QString &rekordboxPath, int schemaGeneration, const QString &stickLabel,
                     std::vector<infrastructure::engine::MadeOnTarget> removeFirst, std::vector<std::string> shown);
    // The stick at the page's path is the one read, by its strong identity.
    bool sameStickAsRead() const;
    // What the page lists, for showing; m_carryOnShown is the same paths
    // as the record spells them, for the OK.
    QStringList m_carryOnRemoves;
    std::vector<std::string> m_carryOnShown;
    int m_scanCurrent = 0;
    int m_scanTotal = 0;
    // Scan, then create, then copy-to-stick share one continuous bar
    // rather than each restarting from 0 -- see makeReporter()'s own
    // comment. Reset to 0 at the start of create(), not per phase.
    QString m_currentPhase;
    double m_writeSpeed = 0.0;
    QString m_errorMessage;
    QString m_statusMessage;
};

}  // namespace seabass::gui
