// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "libraries_creator_controller.hpp"

#include <QDate>
#include <QtConcurrent/QtConcurrentRun>

#include "application/path_key.hpp"
#include "gui/detached_write.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/future_result.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/product_names.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "gui/stick_events.hpp"

namespace seabass::gui
{

using infrastructure::local::EmptyLibrariesChoice;
using infrastructure::local::EmptyLibrariesResult;

LibrariesCreatorController::LibrariesCreatorController(QObject *parent) : QObject(parent)
{
    connect(&m_watcher, &QFutureWatcher<EmptyLibrariesResult>::finished, this,
            &LibrariesCreatorController::onCreateFinished);
}

LibrariesCreatorController::~LibrariesCreatorController()
{
    // The page went mid-write: the write runs to its end and gives the
    // lock back then, as EngineLibraryCreatorController's does. The worker
    // owns everything it touches.
    if (m_busy) {
        finishWriteDetached(m_watcher.future(), m_writeHold.handOver(), [stickRoot = m_mountPoint] {
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(stickRoot.toStdString());
            StickEvents::instance().announceStickContentsChanged(stickRoot);
        });
    }
}

void LibrariesCreatorController::readStick(const QString &mountPoint)
{
    m_readPath = mountPoint;
    m_strongIdAtRead = EditSessionRegistry::instance()->strongStickIdentityAt(mountPoint);
}

void LibrariesCreatorController::create(const QString &mountPoint, bool deviceLibrary, bool oneLibrary, bool engine,
                                        int engineSchema, const QString &stickLabel)
{
    if (m_busy) {
        return;
    }
    if (m_readPath.isEmpty() || !application::samePath(m_readPath.toStdString(), mountPoint.toStdString())) {
        readStick(mountPoint);
    }
    using infrastructure::engine::EngineSchemaGeneration;
    m_choice = {deviceLibrary, oneLibrary, engine,
                engineSchema == 0       ? EngineSchemaGeneration::V1
                    : engineSchema == 1 ? EngineSchemaGeneration::V2
                                        : EngineSchemaGeneration::V3};
    m_mountPoint = mountPoint;
    // A stick without a library has an id all the same, read off the drive:
    // the one the new libraries will have.
    m_libraryId = EditSessionRegistry::instance()->libraryIdForPath(mountPoint);
    m_writeHold.setActivity(QStringLiteral("engineLibrary"), {mountPoint});
    if (auto refusal = m_writeHold.acquire({m_libraryId}, stickLabel, {}, {mountPoint}, {m_strongIdAtRead})) {
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder);
        } else if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
            setErrorMessage(refusal->message);
        }
        return;
    }
    setErrorMessage({});
    setProgress(0, 0);
    m_cancel = application::CancellationToken();
    setBusy(true);
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    connect(reporter.get(), &QtProgressReporter::started, this,
            [this](const QString &, int total) { setProgress(0, total); });
    connect(reporter.get(), &QtProgressReporter::progressed, this,
            [this](int current) { setProgress(current, m_total); });
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Creating libraries on a USB stick"));
    // The day here, as rekordbox writes it.
    const std::string day = QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")).toStdString();
    m_watcher.setFuture(QtConcurrent::run(
        [keepAwake, reporter, day, root = mountPoint.toStdString(), choice = m_choice, cancel = m_cancel] {
            return infrastructure::local::createEmptyLibraries(root, choice, day, *reporter, cancel);
        }));
}

void LibrariesCreatorController::cancelWrite()
{
    if (cancellable()) {
        m_cancel.cancel();
        emit cancellableChanged();
    }
}

void LibrariesCreatorController::onCreateFinished()
{
    QString thrown;
    const EmptyLibrariesResult result = takeResult(m_watcher, &thrown);
    const QString error = thrown.isEmpty() ? QString::fromStdString(result.errorMessage) : thrown;
    const bool created = error.isEmpty() && !result.cancelled;
    m_writeHold.release(created);
    if (result.stickWritten || !thrown.isEmpty()) {
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(m_mountPoint.toStdString());
        StickEvents::instance().announceStickContentsChanged(m_mountPoint);
    }
    setBusy(false);
    setErrorMessage(error);
    const int asked = (m_choice.deviceLibrary ? 1 : 0) + (m_choice.oneLibrary ? 1 : 0) + (m_choice.engine ? 1 : 0);
    QString detail;
    if (result.cancelled) {
        detail = QStringLiteral("Stopped at your request. Nothing was created on the stick.");
    } else if (created && result.importNotRecorded) {
        detail = QStringLiteral("The Engine library could not record that it knows this %1 library, so a Denon player "
                                "may offer to import it. Library Health can mark it imported.")
                     .arg(productName(domain::product_names::kRekordbox));
    }
    emit writeFinished(QVariantMap{
        {"headline", created ? (asked == 1 ? QStringLiteral("Library created.") : QStringLiteral("Libraries created."))
                             : QString()},
        {"guidance", created ? QStringLiteral("They are empty until you add music to them.") : QString()},
        {"written", created ? asked : 0},
        {"total", asked},
        {"unit", QStringLiteral("libraries")},
        {"verb", QStringLiteral("created")},
        {"cancelled", result.cancelled},
        {"error", error},
        {"detail", detail},
    });
}

void LibrariesCreatorController::setBusy(bool busy)
{
    if (m_busy != busy) {
        m_busy = busy;
        emit busyChanged();
        emit cancellableChanged();
    }
}

void LibrariesCreatorController::setProgress(int current, int total)
{
    if (m_current != current || m_total != total) {
        m_current = current;
        m_total = total;
        emit progressChanged();
    }
}

void LibrariesCreatorController::setErrorMessage(const QString &message)
{
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

}  // namespace seabass::gui
