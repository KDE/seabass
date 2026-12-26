// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QVariantMap>

#include <memory>

#include "application/ports/cancellation_token.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "infrastructure/local/empty_libraries.hpp"

namespace seabass::gui
{

// Creates empty libraries on a stick that has none (#367), for
// LibrariesCreatorPage: infrastructure::local::createEmptyLibraries() on a
// worker thread, under the stick's lock.
class LibrariesCreatorController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool cancellable READ cancellable NOTIFY cancellableChanged)
    Q_PROPERTY(QString libraryId READ libraryId NOTIFY busyChanged)
    Q_PROPERTY(int current READ current NOTIFY progressChanged)
    Q_PROPERTY(int total READ total NOTIFY progressChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)

public:
    explicit LibrariesCreatorController(QObject *parent = nullptr);
    ~LibrariesCreatorController() override;

    bool busy() const { return m_busy; }
    bool cancellable() const { return m_busy && !m_cancel.cancelled(); }
    QString libraryId() const { return m_libraryId; }
    int current() const { return m_current; }
    int total() const { return m_total; }
    QString errorMessage() const { return m_errorMessage; }

    // The page shows the stick at `mountPoint`: create() writes only to
    // that stick, not to another one put in its place since (#383).
    Q_INVOKABLE void readStick(const QString &mountPoint);
    // `engineSchema`: 0=1.x, 1=2.x, 2=3.x, as in EngineLibraryCreatorController.
    Q_INVOKABLE void create(const QString &mountPoint, bool deviceLibrary, bool oneLibrary, bool engine,
                            int engineSchema, const QString &stickLabel = {});
    Q_INVOKABLE void cancelWrite();

signals:
    void busyChanged();
    void cancellableChanged();
    void progressChanged();
    void errorMessageChanged();
    // The OperationSummaryDialog shape.
    void writeFinished(const QVariantMap &summary);
    // Another instance has this stick; nothing was created.
    void lockRefused(const QVariantMap &holder);

private:
    void onCreateFinished();
    void setBusy(bool busy);
    void setProgress(int current, int total);
    void setErrorMessage(const QString &message);

    QFutureWatcher<infrastructure::local::EmptyLibrariesResult> m_watcher;
    application::CancellationToken m_cancel;
    DirectWriteHold m_writeHold;
    infrastructure::local::EmptyLibrariesChoice m_choice;
    QString m_libraryId;
    QString m_mountPoint;
    QString m_readPath;
    QString m_strongIdAtRead;
    QString m_errorMessage;
    int m_current = 0;
    int m_total = 0;
    bool m_busy = false;
};

}  // namespace seabass::gui
