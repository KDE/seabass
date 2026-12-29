// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/stick_path.hpp"
#include "gui/unsupported_schema.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "clone_stick_controller.hpp"

#include <utility>
#include <QFileInfo>
#include <QPointer>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>

#include "application/find_stick_archive.hpp"
#include "application/target_look.hpp"
#include "gui/library_fingerprint_reader.hpp"
#include "gui/stick_backup_paths.hpp"
#include "gui/edit/archive_location.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/failed_flushes.hpp"
#include "gui/edit/unfinished_restores.hpp"
#include "gui/future_result.hpp"
#include "gui/stick_events.hpp"
#include "gui/target_refusal.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/engine/engine_restore_check.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/system/rekordbox_process_detector.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "gui/qt_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using application::BackupOutcomeStatus;
using application::BackupProgress;
using application::CloneProgress;
using application::CloneStick;
using application::CloneStickOptions;
using application::CloneStickOutcome;
using application::CloneStickPreview;
using application::RestoreProgress;
using application::RestoreSummary;

namespace
{

QString backupPhaseName(BackupProgress::Phase phase)
{
    switch (phase) {
    case BackupProgress::Phase::Scanning: return QStringLiteral("scanning");
    case BackupProgress::Phase::Reading: return QStringLiteral("reading");
    case BackupProgress::Phase::Database: return QStringLiteral("database");
    case BackupProgress::Phase::Writing: return QStringLiteral("writing");
    case BackupProgress::Phase::Verifying: return QStringLiteral("verifying");
    }
    return {};
}

QString restorePhaseName(RestoreProgress::Phase phase)
{
    switch (phase) {
    case RestoreProgress::Phase::Analyzing: return QStringLiteral("analyzing");
    case RestoreProgress::Phase::Comparing: return QStringLiteral("comparing");
    case RestoreProgress::Phase::Writing: return QStringLiteral("writing");
    case RestoreProgress::Phase::Removing: return QStringLiteral("removing");
    case RestoreProgress::Phase::Flushing: return QStringLiteral("flushing");
    case RestoreProgress::Phase::Checking: return QStringLiteral("checking");
    }
    return {};
}

QString backupStatusName(BackupOutcomeStatus status)
{
    switch (status) {
    case BackupOutcomeStatus::Complete: return QStringLiteral("complete");
    case BackupOutcomeStatus::NothingToDo: return QStringLiteral("nothing-to-do");
    case BackupOutcomeStatus::Cancelled: return QStringLiteral("cancelled");
    case BackupOutcomeStatus::KeptPartial: return QStringLiteral("kept-partial");
    case BackupOutcomeStatus::Discarded: return QStringLiteral("discarded");
    case BackupOutcomeStatus::ConflictAborted: return QStringLiteral("conflict-aborted");
    case BackupOutcomeStatus::DbTooLarge: return QStringLiteral("db-too-large");
    case BackupOutcomeStatus::DbUnstable: return QStringLiteral("db-unstable");
    case BackupOutcomeStatus::Failed: return QStringLiteral("failed");
    }
    return QStringLiteral("failed");
}

QVariantList toVariantList(const std::vector<std::string> &items)
{
    QVariantList list;
    for (const std::string &item : items) {
        list.push_back(QString::fromStdString(item));
    }
    return list;
}

// What an exact clone left on the target because it was not in what the
// person confirmed (#631), whichever way it came there.
std::vector<std::string> keptExtras(const RestoreSummary &summary)
{
    std::vector<std::string> kept = summary.keptAddedAfterStop;
    kept.insert(kept.end(), summary.keptChangedAfterStop.begin(), summary.keptChangedAfterStop.end());
    kept.insert(kept.end(), summary.keptWithChangedDatabase.begin(), summary.keptWithChangedDatabase.end());
    return kept;
}

QString keptExtrasSentence(const std::vector<std::string> &kept, const QString &sourceLabel)
{
    constexpr std::size_t named = 5;
    QStringList names;
    for (std::size_t i = 0; i < kept.size() && i < named; ++i) {
        names << QString::fromStdString(kept[i]);
    }
    QString list = names.join(QStringLiteral(", "));
    if (kept.size() > named) {
        list += QStringLiteral(" and %1 more").arg(kept.size() - named);
    }
    const QString source = sourceLabel.isEmpty() ? QStringLiteral("the source stick") : sourceLabel;
    return kept.size() == 1
        ? QStringLiteral("Kept 1 file or folder that is not on %1, because it was not among those counted when you "
                         "confirmed: %2. Copy again to remove it too.")
              .arg(source, list)
        : QStringLiteral("Kept %1 files or folders that are not on %2, because they were not among those counted when "
                         "you confirmed: %3. Copy again to remove them too.")
              .arg(QString::number(kept.size()), source, list);
}

}  // namespace

struct CloneStickController::PreviewResult
{
    CloneStickPreview preview;
    QString blockedBy;
    QString archivePath;
};

namespace
{
CloneStickController::StickReader &stickReaderForTesting()
{
    static CloneStickController::StickReader reader;
    return reader;
}

infrastructure::system::StickHardwareInfo readSourceStick(const QString &root, const QString &label)
{
    if (const auto &reader = stickReaderForTesting()) {
        return reader(root);
    }
    return infrastructure::system::readStickHardwareInfo(root.toStdString(), label.toStdString());
}
}  // namespace

void CloneStickController::setStickReaderForTesting(StickReader reader)
{
    stickReaderForTesting() = std::move(reader);
}

struct CloneStickController::RunResult
{
    QString refusal;
    CloneStickOutcome outcome;
};

CloneStickController::CloneStickController(QObject *parent) : QObject(parent)
{
    connect(&m_runWatcher, &QFutureWatcher<std::shared_ptr<RunResult>>::finished, this,
            &CloneStickController::onRunFinished);
    connect(&m_rerun, &PulledTaskRerun::rerunNow, this, [this] {
        // What was confirmed for the run the pull cut short, whatever the
        // stick holds by now (#631).
        m_extrasInDialog = m_confirmedExtras;
        start(m_lastExact);
    });
    connect(&m_rerun, &PulledTaskRerun::carryOnChanged, this, &CloneStickController::carryOnChanged);
    connect(&m_rerun, &PulledTaskRerun::backWithProblems, this, &CloneStickController::setErrorMessage);
}

CloneStickController::~CloneStickController()
{
    // A clone still going is asked to stop and waited for, freeze or not
    // (docs/async-requests.md, "Writes are different"). Its own finished
    // handler will not run for an object going away, so what it would
    // have done without the page is done here: the target's catalogs are
    // forgotten and the stick list is told to look again. The locks go
    // back with m_writeHold after that.
    //
    // m_cloning, not isRunning(): a run that has returned but whose
    // finished handler has not run yet is just as unhandled.
    m_cancel.cancel();
    if (!m_cloning) {
        return;
    }
    awaitQuietly(m_runWatcher);
    QString thrown;
    const std::shared_ptr<RunResult> result = takeResult(m_runWatcher, &thrown);
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(m_targetRoot.toStdString());
    // As onRunFinished(): the target changed only once the restore half
    // began. A run that threw may have begun it, so it counts.
    if (!result || !thrown.isEmpty() || result->outcome.restoreStarted) {
        StickEvents::instance().announceStickContentsChanged(m_targetRoot);
    }
}

void CloneStickController::configure(const QString &sourceLabel, const QString &sourceRekordboxPath,
                                     const QString &sourceEnginePath, const QString &targetMountPoint,
                                     const QString &targetLabel, const QString &backupDirectory)
{
    const QString anyPath = sourceEnginePath.isEmpty() ? sourceRekordboxPath : sourceEnginePath;
    m_sourceLabel = sourceLabel;
    m_sourceRekordboxPath = sourceRekordboxPath;
    m_sourceEnginePath = sourceEnginePath;
    m_sourceRoot = stickRootOf(anyPath);
    m_targetLabel = targetLabel;
    m_targetRoot = targetMountPoint;
    // Which sticks these are, as configured: a clone writes only to the
    // sticks that were picked, not to whichever ones are at these places by
    // the time it starts.
    m_sourceIdAtRead = EditSessionRegistry::instance()->strongStickIdentityAt(m_sourceRoot);
    m_halfRestoredConfirmedFor.clear();
    m_previewExtras = {};
    m_extrasInDialog.reset();
    m_targetIdAtRead = EditSessionRegistry::instance()->strongStickIdentityAt(m_targetRoot);
    m_target = EditSessionRegistry::instance()->stickIdentityAt(m_targetRoot);
    m_archivePath = archivePathForLabel(backupDirectory, sourceLabel);
    m_shownArchivePath = m_archivePath;
    // Other sticks now: what waited for the old ones to come back is off.
    m_rerun.cancel();
    emit configuredChanged();
    refresh();
}

CloneStickOptions CloneStickController::baseOptions() const
{
    CloneStickOptions options;
    options.backup.stickRoot = pathFromQString(m_sourceRoot);
    options.backup.archivePath = pathFromQString(m_archivePath);
    options.backup.stickLabel = m_sourceLabel.toStdString();
    options.targetRoot = pathFromQString(m_targetRoot);
    return options;
}

void CloneStickController::refresh()
{
    refreshPreview(false);
}

void CloneStickController::refreshPreview(bool restart)
{
    if (m_sourceRoot.isEmpty() || m_targetRoot.isEmpty() || m_cloning) {
        return;
    }
    m_previewAfterRun = restart;
    // A preview still running for another configuration is superseded,
    // not queued behind; one for this configuration answers, unless a
    // clone just changed what it read (restart). It takes no token, so a
    // request for the same thing must not start another.
    CloneStickOptions options = baseOptions();
    const QString key = m_archivePath + QLatin1Char('\n') + m_sourceRoot + QLatin1Char('\n') + m_targetRoot;
    AsyncRequest<std::shared_ptr<PreviewResult>>::Work work = [options, root = m_sourceRoot, label = m_sourceLabel,
                                                                rekordboxPath = m_sourceRekordboxPath,
                                                                enginePath = m_sourceEnginePath](
                                                                  application::CancellationToken cancel) mutable {
        // Nothing to read for a preview nobody waits for any more, and
        // the source walk inside stops on the same token.
        cancel.throwIfCancelled();
        options.cancel = cancel;
        options.backup.cancel = cancel;
        auto result = std::make_shared<PreviewResult>();
        result->blockedBy = QString::fromStdString(infrastructure::system::conflictingDjSoftwareName());
        cancel.throwIfCancelled();
        // As the run does it, so the page says what the run will do.
        const auto sourceHardware = readSourceStick(root, label);
        options.backup.stickIdentifier = sourceHardware.stickIdentifier;
        options.backup.legacyStickIdentifier = sourceHardware.legacyStickIdentifier;
        options.backup.readLibraryIdentity = libraryIdentityReader(rekordboxPath, enginePath, false, cancel);
        application::takeCertainArchive(options.backup);
        result->archivePath = pathToQString(options.backup.archivePath);
        cancel.throwIfCancelled();
        result->preview = CloneStick::preview(options);
        cancel.throwIfCancelled();
        return result;
    };
    AsyncRequest<std::shared_ptr<PreviewResult>>::Ending ending{
        [this](std::shared_ptr<PreviewResult> &&result) { onPreviewFinished(result, {}); },
        [this](const QString &message) { onPreviewFinished(nullptr, message); },
        nullptr,
    };
    if (restart) {
        m_previewRequest.restartOnSticks(key, {m_sourceRoot, m_targetRoot}, std::move(work), std::move(ending));
    } else {
        // Both sticks: the preview reads the target as well, and pulling
        // either one ends it.
        m_previewRequest.startOnSticks(key, {m_sourceRoot, m_targetRoot}, std::move(work), std::move(ending));
    }
}

void CloneStickController::onPreviewFinished(const std::shared_ptr<PreviewResult> &result, const QString &thrown)
{
    if (!thrown.isEmpty()) {
        setErrorMessage(prefixedReadError(QStringLiteral("Could not read the source stick or its backup: "), thrown));
    }
    if (result) {
        if (m_shownArchivePath != result->archivePath) {
            m_shownArchivePath = result->archivePath;
            emit configuredChanged();
        }
        const CloneStickPreview &p = result->preview;
        QVariantMap map;
        map["error"] = QString::fromStdString(p.error);
        map["ready"] = p.error.empty();
        map["archiveExists"] = p.backup.archiveExists;
        map["archiveCurrent"] = p.archiveCurrent;
        map["added"] = static_cast<qlonglong>(p.backup.added);
        map["changed"] = static_cast<qlonglong>(p.backup.changed);
        map["removed"] = static_cast<qlonglong>(p.backup.removed);
        map["databaseChanged"] = p.backup.databaseChanged;
        map["bytesToRead"] = static_cast<qlonglong>(p.backup.bytesToRead);
        map["sourceBytes"] = static_cast<qlonglong>(p.sourceBytes);
        map["backupFreeBytes"] = static_cast<qlonglong>(p.backup.freeBytesAtDestination);
        map["enoughBackupSpace"] = p.backup.enoughFreeSpace;
        map["bytesToTarget"] = static_cast<qlonglong>(p.bytesToTarget);
        if (p.targetFreeBytes) {  // left out when it could not be measured
            map["targetFreeBytes"] = static_cast<qlonglong>(*p.targetFreeBytes);
        }
        map["enoughTargetSpace"] = p.enoughTargetSpace;
        map["targetHasEngineLibrary"] = p.targetHasEngineLibrary;
        map["restoreKnown"] = p.restore.has_value();
        map["restoreFilesToWrite"] = p.restore ? static_cast<qlonglong>(p.restore->filesToWrite) : -1;
        // Asked of the source itself, so known before there is a backup.
        map["restoreExtras"] = static_cast<qlonglong>(p.extras.paths.size());
        m_previewExtras = p.extras;
        m_preview = map;
        m_blockedBy = result->blockedBy;
        // Why the run ended stays said: nothing wrong in the preview after it
        // is no answer to that.
        if (!p.error.empty() || !m_previewAfterRun) {
            setErrorMessage(QString::fromStdString(p.error));
        }
    }
    emit previewChanged();
}

void CloneStickController::resetProgress()
{
    m_stage.clear();
    m_phase.clear();
    m_comparesAfterACut = false;
    m_filesDone = m_filesTotal = m_bytesDone = m_bytesTotal = 0;
    m_bytesPerSecond = 0.0;
    m_etaSeconds = -1;
    m_waiting = false;
    m_progressFraction = -1.0;
    m_keepAlive.stop();
    m_progressClock.start();
    m_estimate.restart(0, 0);
    m_currentFile.clear();
    emit progressChanged();
}

void CloneStickController::applyProgress(const CloneProgress &progress)
{
    const QString stage = progress.stage == CloneProgress::Stage::Backup ? QStringLiteral("backup") : QStringLiteral("restore");
    const qint64 now = m_progressClock.elapsed();
    if (stage != m_stage) {
        // A new stage is a new transfer: its own rate window and ETA.
        m_stage = stage;
        m_estimate = seabass::domain::TransferEstimate(stage == QLatin1String("backup") ? seabass::domain::TransferEstimate::readCostPerFile
                                                                                         : seabass::domain::TransferEstimate::restoreCostPerFile);
        m_estimate.restart(now, 0);
        m_bytesPerSecond = 0.0;
    }
    bool determinate = false;
    // The rate is over bytes this stage moved. The restore stage's
    // bytesDone starts at what the target already held (see
    // RestoreProgress): counted as moved, an update onto a stick that
    // already has most of the library opened on a rate of gigabytes a
    // second and an ETA to match.
    qlonglong moved = 0;
    qlonglong left = 0;
    bool phaseChanged = false;
    m_comparesAfterACut = progress.stage == CloneProgress::Stage::Restore
        && progress.restore.phase == RestoreProgress::Phase::Comparing && progress.restore.afterACut;
    m_comparesForThePlace = progress.restore.onlyThePlace;
    if (progress.stage == CloneProgress::Stage::Backup) {
        const BackupProgress &b = progress.backup;
        m_phase = backupPhaseName(b.phase);
        m_filesDone = static_cast<qlonglong>(b.filesDone);
        m_filesTotal = static_cast<qlonglong>(b.filesTotal);
        m_bytesDone = static_cast<qlonglong>(b.bytesDone);
        m_bytesTotal = static_cast<qlonglong>(b.bytesTotal);
        m_currentFile = QString::fromStdString(b.currentFile);
        determinate = b.phase == BackupProgress::Phase::Reading;
        moved = m_bytesDone;
        left = m_bytesTotal - m_bytesDone;
    } else {
        const RestoreProgress &r = progress.restore;
        const QString phase = restorePhaseName(r.phase);
        phaseChanged = phase != m_phase;
        m_phase = phase;
        m_filesDone = static_cast<qlonglong>(r.filesDone);
        m_filesTotal = static_cast<qlonglong>(r.filesTotal);
        m_bytesDone = static_cast<qlonglong>(r.bytesDone);
        m_bytesTotal = static_cast<qlonglong>(r.bytesTotal);
        m_currentFile = QString::fromStdString(r.currentFile);
        // Comparing with files to write after it: what is left is not known.
        determinate = (r.phase == RestoreProgress::Phase::Comparing || r.phase == RestoreProgress::Phase::Writing) && r.bytesLeft.has_value();
        moved = static_cast<qlonglong>(r.bytesMoved);
        left = static_cast<qlonglong>(r.bytesLeft.value_or(0));
    }
    // One TransferEstimate per stage (the same class the backup and restore
    // controllers use): a smoothed rate, a cost per file, and a time left
    // that changes rarely. The files counted are the ones bytesTotal counts.
    if (phaseChanged) {
        // Reading the target says nothing about how fast it is written.
        m_estimate.restart(now, moved, m_filesDone);
        m_estimate.setBytesBefore(m_bytesDone - moved);
    }
    if (determinate) {
        const bool writing = progress.stage == CloneProgress::Stage::Backup || progress.restore.phase == RestoreProgress::Phase::Writing;
        const qlonglong filesLeft = writing ? std::max<qlonglong>(0, m_filesTotal - m_filesDone) : 0;
        m_estimate.update(now, moved, std::max<qlonglong>(0, left), m_filesDone, filesLeft);
        m_bytesPerSecond = m_estimate.bytesPerSecond();
        m_etaSeconds = m_estimate.etaSeconds();
        m_waiting = m_estimate.waiting();
        m_progressFraction = writing ? m_estimate.fraction() : -1.0;
        m_keepAlive.feed({moved, std::max<qlonglong>(0, left), m_filesDone, filesLeft});
    } else {
        m_keepAlive.stop();
        m_bytesPerSecond = 0.0;
        m_etaSeconds = -1;
        m_waiting = false;
        m_progressFraction = -1.0;
    }
    emit progressChanged();
}

void CloneStickController::keepEstimateAlive()
{
    if (!(m_cloning)) {
        m_keepAlive.stop();
        return;
    }
    // Nothing came from the use case since the last look (a stick that
    // stands still sends nothing): ask the estimate again with the same
    // numbers, the clock has moved on. Say so only when what is shown
    // changed.
    const auto &last = m_keepAlive.last();
    m_estimate.update(m_progressClock.elapsed(), last.bytesMoved, last.bytesLeft, last.filesDone, last.filesLeft);
    const double bytesPerSecond = m_estimate.bytesPerSecond();
    const int etaSeconds = static_cast<int>(m_estimate.etaSeconds());
    const bool waiting = m_estimate.waiting();
    const double fraction = m_progressFraction < 0.0 ? -1.0 : m_estimate.fraction();
    if (bytesPerSecond == m_bytesPerSecond && etaSeconds == m_etaSeconds && waiting == m_waiting && fraction == m_progressFraction) {
        return;
    }
    m_progressFraction = fraction;
    m_bytesPerSecond = bytesPerSecond;
    m_etaSeconds = etaSeconds;
    m_waiting = waiting;
    emit progressChanged();
}

bool CloneStickController::askIfHalfRestored()
{
    const QString strongId = EditSessionRegistry::instance()->strongStickIdentityAt(m_sourceRoot);
    if (strongId.isEmpty() || strongId == m_halfRestoredConfirmedFor) {
        return false;
    }
    const UnfinishedRestoreStore::Result found = UnfinishedRestoreStore().find(strongId);
    if (found.lookup == UnfinishedRestoreStore::Lookup::None) {
        return false;
    }
    QVariantMap info;
    if (found.lookup == UnfinishedRestoreStore::Lookup::Unknown) {
        info.insert(QStringLiteral("unknown"), true);
    } else {
        info.insert(QStringLiteral("backupName"), found.restore.backupName);
        const auto same = [&](const QString &path) {
            if (path.isEmpty() || found.restore.archivePath.isEmpty()) {
                return false;
            }
            const QFileInfo a(path);
            const QFileInfo b(found.restore.archivePath);
            if (a.absoluteFilePath() == b.absoluteFilePath()) {
                return true;
            }
            const QString ca = a.canonicalFilePath();
            return !ca.isEmpty() && ca == b.canonicalFilePath();
        };
        info.insert(QStringLiteral("sameBackup"), same(m_archivePath) || same(m_shownArchivePath));
    }
    emit halfRestoredSource(info);
    return true;
}

void CloneStickController::startAnyway(bool exact)
{
    m_halfRestoredConfirmedFor = EditSessionRegistry::instance()->strongStickIdentityAt(m_sourceRoot);
    start(exact);
}

void CloneStickController::start(bool exact)
{
    if (busy() || m_sourceRoot.isEmpty() || m_targetRoot.isEmpty()) {
        emit actionFeedback(QStringLiteral("Still busy. Try again once the current operation finishes."), true);
        return;
    }
    if (const QString refusal =
            targetRefusal(m_target, EditSessionRegistry::instance()->stickIdentityAt(m_targetRoot), m_targetLabel,
                          TargetPickedIn::StickList);
        !refusal.isEmpty()) {
        setErrorMessage(refusal);
        emit actionFeedback(refusal, true);
        return;
    }
    if (askIfHalfRestored()) {
        return;
    }
    // The source's archive on disk is updated and the target is
    // overwritten: both libraries' locks, or neither.
    // The source is only read, so a pull of it is not a pulled write, unless
    // the backup folder is on it: the archive, its journal and the lock go
    // there. The target is the one written.
    auto *registry = EditSessionRegistry::instance();
    const QString sourceId = registry->libraryIdForPath(m_sourceRoot);
    const QString targetId = registry->libraryIdForPath(m_targetRoot);
    // A backup or a restore that has the source, or a restore reading a
    // backup of it (#342): refused before anything starts, as the card
    // says it. The copy backs the source up first, and a restore may be
    // reading that very backup; its lock would only refuse the copy
    // halfway, in words about a stick being written.
    if (const QString busySource = registry->copyFromRefusal(sourceId, m_sourceRoot); !busySource.isEmpty()) {
        // Busy, when a job has the source; otherwise nothing holds it and
        // only the restore of its backup has to end first.
        const bool held = !registry->jobRefusal(sourceId, QStringLiteral("copyFrom"), m_sourceRoot).isEmpty();
        emit registry->directWriteRefused(sourceId, busySource, held ? QStringLiteral("held") : QStringLiteral("waits"));
        return;
    }
    const QString archiveDir = QFileInfo(m_archivePath).absolutePath();
    m_archiveOnSource = archiveDirIsOnStick(archiveDir, m_sourceRoot);
    m_archiveOnTarget = archiveDirIsOnStick(archiveDir, m_targetRoot);
    m_writeHold.setActivity(QStringLiteral("clone"), {}, {m_sourceLabel, m_targetLabel});
    if (auto refusal = m_writeHold.acquire({sourceId, targetId}, m_sourceLabel,
                                          [this, exact, confirmed = m_extrasInDialog.value_or(m_previewExtras)] {
                                              m_extrasInDialog = confirmed;
                                              start(exact);
                                          },
                                          {m_sourceRoot, m_targetRoot}, {m_sourceIdAtRead, m_targetIdAtRead},
                                          DirectWriteHold::Kind::Exclusive,
                                          sourceId == targetId || m_archiveOnSource ? QStringList() : QStringList{sourceId})) {
        if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
            setErrorMessage(refusal->message);
        }
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder, m_writeHold.refusedLibraryId());

        }
        return;
    }
    m_writeHold.refuseReadsForCopyOnto(m_targetRoot);
    m_copyFrom = registry->holdCopyFrom(sourceId, m_sourceRoot, m_sourceLabel);
    setErrorMessage({});
    setStatusMessage({});
    m_result.clear();
    emit resultChanged();
    m_lastExact = exact;
    m_rerun.begin(QStringLiteral("The copy to %1").arg(m_targetLabel.isEmpty() ? QStringLiteral("the USB Stick") : QStringLiteral("USB Stick ") + m_targetLabel),
                  {{m_sourceRoot, m_sourceRekordboxPath, m_sourceEnginePath}, {m_targetRoot, {}, {}}});
    m_cloning = true;
    emit busyChanged();
    resetProgress();
    m_cancel = application::CancellationToken();
    CloneStickOptions options = baseOptions();
    options.exact = exact;
    // Only what was counted when the person confirmed is removed (#631).
    m_confirmedExtras = std::exchange(m_extrasInDialog, std::nullopt).value_or(m_previewExtras);
    options.confirmedExtras = m_confirmedExtras;
    options.cancel = m_cancel;
    options.backup.conflictingProcessProbe = [] { return infrastructure::system::isConflictingDjSoftwareRunning(); };
    // It reads the target, which every other reader keeps off (#623).
    options.libraryCheck = [check = withSchemaWording(infrastructure::engine::checkRestoredEngineLibrary)](
                               const std::filesystem::path &root) {
        const infrastructure::StickJobGate::OwnReads ownReads;
        return check(root);
    };
    options.targetLabel = m_targetLabel.toStdString();
    const QString flushKey = FailedFlushStore::keyFor(m_targetIdAtRead, m_targetRoot);
    const QString targetRoot = m_targetRoot;
    QPointer<CloneStickController> self(this);
    auto lastPost = std::make_shared<std::chrono::steady_clock::time_point>();
    options.onProgress = [self, lastPost](const CloneProgress &progress) {
        const auto now = std::chrono::steady_clock::now();
        const std::uint64_t done = progress.stage == CloneProgress::Stage::Backup ? progress.backup.bytesDone : progress.restore.bytesDone;
        const std::uint64_t total = progress.stage == CloneProgress::Stage::Backup ? progress.backup.bytesTotal : progress.restore.bytesTotal;
        const std::uint64_t start = progress.stage == CloneProgress::Stage::Backup ? 0 : progress.restore.bytesAlreadyPresent;
        const bool edge = done == start || done == total;
        if (!edge && now - *lastPost < std::chrono::milliseconds(100)) {
            return;
        }
        *lastPost = now;
        CloneProgress copy = progress;
        QMetaObject::invokeMethod(
            self, [self, copy] {
                if (self) {
                    self->applyProgress(copy);
                }
            },
            Qt::QueuedConnection);
    };
    // On the worker, asked of the system itself: the list may not have heard yet.
    options.targetRefusal = [picked = m_target, root = m_targetRoot, label = m_targetLabel] {
        return targetRefusal(picked, EditSessionRegistry::freshStickIdentityAt(root), label, TargetPickedIn::StickList)
            .toStdString();
    };
    options.targetIdentity = m_targetIdAtRead.toStdString();
    options.targetSerial = m_target.hardwareSerial;
    const QString sourceLabel = m_sourceLabel;
    const QString sourceRoot = m_sourceRoot;
    const QString rekordboxPath = m_sourceRekordboxPath;
    const QString enginePath = m_sourceEnginePath;
    // Awake for the whole copy: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Copying a DJ library to a USB stick"));
    m_runWatcher.setFuture(
        QtConcurrent::run([keepAwake, options, sourceLabel, sourceRoot, rekordboxPath, enginePath, flushKey,
                           targetRoot]() mutable {
        auto result = std::make_shared<RunResult>();
        result->refusal = refuseIfDjSoftwareRunning();
        if (result->refusal.isEmpty()) {
            // A target that is gone is said by the run itself, which has the
            // words for it; a cancel ends it below.
            std::string refusal;
            const auto look = application::lookAtTarget({options.targetRefusal, options.targetRoot, true, options.cancel}, refusal);
            if (look == application::TargetLook::Silent) {
                refusal = application::targetIsSilent(options.targetLabel, true) + "Nothing was written to it. "
                    + application::whatToDoWithASilentTarget(true);
            }
            result->refusal = QString::fromStdString(refusal);
        }
        if (!result->refusal.isEmpty()) {
            return result;
        }
        const auto sourceHardware = readSourceStick(sourceRoot, sourceLabel);
        options.backup.stickIdentifier = sourceHardware.stickIdentifier;
        options.backup.legacyStickIdentifier = sourceHardware.legacyStickIdentifier;
        options.backup.cancel = options.cancel;
        options.backup.readLibraryIdentity = libraryIdentityReader(rekordboxPath, enginePath, true, options.cancel);
        application::takeCertainArchive(options.backup);
        // Stopped at any point up to here (the DJ software scan, the archive
        // search, its library read) must not go on to execute(): that starts
        // a new "<label>.zip". End as a cancel inside the run ends.
        if (options.cancel.cancelled()) {
            result->outcome.status = CloneStickOutcome::Status::Cancelled;
            result->outcome.backupStatus = BackupOutcomeStatus::Cancelled;
            result->outcome.message =
                "Stopped during the backup step. The backup and the target were not changed.";
            return result;
        }
        options.backup.stickStillThere = [sourceRoot, sourceLabel, identifier = sourceHardware.stickIdentifier] {
            return readSourceStick(sourceRoot, sourceLabel).stickIdentifier == identifier;
        };
        options.backup.anotherStickThere = [sourceRoot, sourceLabel, identifier = sourceHardware.stickIdentifier] {
            const auto there = readSourceStick(sourceRoot, sourceLabel);
            return !there.identifierIsFallback && there.stickIdentifier != identifier;
        };
        // Handed over rather than read now, and read fresh when it is:
        // see BackupStickOptions::readLibraryFingerprint. A clone writes
        // the same manifest header a backup does and has the same way of
        // getting it wrong.
        options.backup.readLibraryFingerprint = [rekordboxPath, enginePath, cancel = options.cancel]() -> std::string {
            const auto fingerprint = readLibraryFingerprintUncached(rekordboxPath, enginePath, cancel);
            return fingerprint ? fingerprint->serialize() : std::string();
        };
        const FailedFlushStore flushes;
        const QString backup = pathToQString(options.backup.archivePath.lexically_normal());
        std::optional<application::EarlierFailedFlush> earlier;
        options.earlierFailedFlush = [&] { return earlier = flushes.find(flushKey, backup); };
        options.onFlushFailed = [&] { flushes.noteFailed(flushKey, targetRoot, backup); };
        options.onFirstWrite = [&] { flushes.noteWriting(flushKey, targetRoot, backup); };
        options.onPulledWhileWriting = [&] { flushes.notePulled(flushKey, targetRoot, backup); };
        result->outcome = CloneStick::execute(options);
        // Here, not when the page hears of it: the page can be closed by then.
        // Also with problems of another kind, and when a run stopped with
        // everything it wrote on the stick and none before it was in doubt.
        if (result->outcome.restoreStarted && result->outcome.restore.onlyTheBackupThere) {
            flushes.remove(flushKey);
        } else if (result->outcome.restoreStarted
                   && (application::everyFileIsThere(result->outcome.restore)
                       || (!earlier && !result->outcome.restore.writesUnconfirmed))) {
            flushes.noteSound(flushKey, backup);
        }
        return result;
    }));
}

void CloneStickController::cancel()
{
    m_cancel.cancel();
}

void CloneStickController::clearResult()
{
    if (m_cloning) {
        return;
    }
    m_result.clear();
    emit resultChanged();
    setErrorMessage({});
    setStatusMessage({});
}

bool CloneStickController::pullHeardLateCounts(application::CloneStickOutcome::Status status,
                                               application::BackupOutcomeStatus backupStatus)
{
    return status == application::CloneStickOutcome::Status::BackupIncomplete
           && (backupStatus == application::BackupOutcomeStatus::KeptPartial
               || backupStatus == application::BackupOutcomeStatus::Failed);
}

void CloneStickController::onRunFinished()
{
    QString thrown;
    std::shared_ptr<RunResult> result = takeResult(m_runWatcher, &thrown);
    // The target stick's catalogs were replaced wholesale.
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(m_targetRoot.toStdString());
    // Clean when the clone finished as Cloned. When nothing was written
    // (a refusal, DJ software running, the backup step not capturing the
    // library, or a cancel before the restore started, the last two only
    // while its archive is on neither stick: a cancelled backup step
    // keeps or rolls back a partial generation in the archive), the hold
    // lets go without touching the mark. Anything else leaves it to the settle
    // timer.
    using Status = application::CloneStickOutcome::Status;
    if (thrown.isEmpty() && result) {
        const Status status = result->outcome.status;
        // Refused after the backup step (another target by then): that step
        // has written its archive.
        const bool archiveOnAStick = m_archiveOnSource || m_archiveOnTarget;
        const bool nothingWritten = !result->refusal.isEmpty()
                                    || (status == Status::Refused
                                        && !(archiveOnAStick && result->outcome.backupStatus == BackupOutcomeStatus::Complete))
                                    || (status == Status::BackupIncomplete && !m_archiveOnSource && !m_archiveOnTarget)
                                    || (status == Status::Cancelled && !result->outcome.restoreStarted && !m_archiveOnSource
                                        && !m_archiveOnTarget);
        if (nothingWritten) {
            m_writeHold.releaseNothingWritten();
        } else {
            m_writeHold.release(result->refusal.isEmpty() && status == Status::Cloned);
        }
        // The target now holds the whole source: a restore that did not
        // finish on it is nothing left to finish (#232).
        if (result->refusal.isEmpty() && status == Status::Cloned && !m_targetIdAtRead.isEmpty()) {
            UnfinishedRestoreStore().remove(m_targetIdAtRead);
        }
    } else {
        m_writeHold.release();
    }
    m_copyFrom.reset();
    // Runs again only when the target was never touched and the archive is
    // on neither stick (then the backup step wrote only to this computer).
    // Written, it offers "Carry on" once the stick is back. Neither when
    // the user stopped it, it was refused or threw, or it is done.
    {
        const bool ownEnd = !thrown.isEmpty() || !result || !result->refusal.isEmpty()
                            || result->outcome.status == Status::Cancelled
                            || result->outcome.status == Status::Cloned;
        const bool written = result && (result->outcome.restoreStarted || m_archiveOnSource || m_archiveOnTarget);
        m_rerun.end(!written, result && pullHeardLateCounts(result->outcome.status, result->outcome.backupStatus),
                    ownEnd);
    }
    m_cloning = false;
    m_keepAlive.stop();
    emit busyChanged();
    if (!thrown.isEmpty()) {
        setErrorMessage(thrown);
        emit actionFeedback(thrown, true);
        refreshPreview(true);
        return;
    }
    if (!result) {
        return;
    }
    if (!result->refusal.isEmpty()) {
        setErrorMessage(result->refusal);
        emit actionFeedback(result->refusal, true);
        refreshPreview(true);
        return;
    }
    const CloneStickOutcome &o = result->outcome;
    if (o.restoreStarted) {
        // Only once the restore half began: up to that point a clone has
        // read the source and written an archive, and the target stick is
        // untouched.
        emit stickContentsChanged(m_targetRoot);
    }
    QVariantMap map;
    map["status"] = QString::fromUtf8(std::string(application::toString(o.status)).c_str());
    map["message"] = QString::fromStdString(o.message);
    map["backupStatus"] = backupStatusName(o.backupStatus);
    map["backupSkipped"] = o.backupStatus == BackupOutcomeStatus::NothingToDo;
    map["backupBytesRead"] = static_cast<qlonglong>(o.backupBytesRead);
    map["restoreStarted"] = o.restoreStarted;
    if (o.restoreStarted) {
        const RestoreSummary &s = o.restore;
        map["filesWritten"] = static_cast<qlonglong>(s.filesWritten);
        map["filesUnchanged"] = static_cast<qlonglong>(s.filesUnchanged);
        map["filesRepaired"] = static_cast<qlonglong>(s.filesRepaired);
        map["filesUnreadable"] = static_cast<qlonglong>(s.filesUnreadable);
        map["filesHeldBack"] = static_cast<qlonglong>(s.filesHeldBack);
        map["directoriesCreated"] = static_cast<qlonglong>(s.directoriesCreated);
        map["extrasRemoved"] = static_cast<qlonglong>(s.extrasRemoved);
        map["bytesWritten"] = static_cast<qlonglong>(s.bytesWritten);
        QVariantList rejected;
        for (const auto &[name, reason] : s.rejected) {
            rejected.push_back(QString::fromStdString(name + ": " + reason));
        }
        map["rejected"] = rejected;
        map["writeErrors"] = toVariantList(s.writeErrors);
        map["warnings"] = toVariantList(s.warnings);
        map["missingTracks"] = s.missingTrackPaths ? toVariantList(*s.missingTrackPaths) : QVariantList{};
        map["databaseChecked"] = s.missingTrackPaths.has_value();
        map["coverLinks"] = QString::fromStdString(application::coverLinksSentence(s));
        map["keptExtras"] = toVariantList(keptExtras(s));
    }
    m_result = map;
    emit resultChanged();

    const QString target = m_targetLabel.isEmpty() ? QStringLiteral("the target") : m_targetLabel;
    QString notesAfter;
    if (o.restoreStarted) {
        for (const std::string &sentence :
             {o.status == CloneStickOutcome::Status::ClonedWithProblems ? application::failedFlushSentence(o.restore) : std::string(),
              application::libraryKeptSentence(o.restore), application::repairedSentence(o.restore), application::spellingSentence(o.restore), application::coverLinksSentence(o.restore)}) {
            if (!sentence.empty()) {
                notesAfter += QLatin1Char(' ') + QString::fromStdString(sentence);
            }
        }
        if (const std::vector<std::string> kept = keptExtras(o.restore); !kept.empty()) {
            notesAfter += QLatin1Char(' ') + keptExtrasSentence(kept, m_sourceLabel);
        }
    }
    switch (o.status) {
    case CloneStickOutcome::Status::Cloned:
        setStatusMessage(QStringLiteral("%1 now holds %2's library: %3 files written, %4 already up to date.")
                             .arg(target, m_sourceLabel)
                             .arg(o.restore.filesWritten)
                             .arg(o.restore.filesUnchanged)
                         + notesAfter);
        emit actionFeedback(m_statusMessage, false);
        break;
    case CloneStickOutcome::Status::ClonedWithProblems:
        setStatusMessage(QStringLiteral("%1 was written, but with problems; see the report below.").arg(target)
                         + notesAfter);
        emit actionFeedback(m_statusMessage, true);
        break;
    case CloneStickOutcome::Status::Cancelled:
        setStatusMessage(QString::fromStdString(o.message));
        break;
    case CloneStickOutcome::Status::Refused:
    case CloneStickOutcome::Status::BackupIncomplete:
    case CloneStickOutcome::Status::RestoreFailed:
        setErrorMessage(QString::fromStdString(o.message));
        emit actionFeedback(m_errorMessage, true);
        break;
    }
    refreshPreview(true);
}

void CloneStickController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

void CloneStickController::setStatusMessage(const QString &message)
{
    if (m_statusMessage == message) {
        return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
}

void CloneStickController::carryOn()
{
    // Plans again from a fresh read of both sticks; nothing is copied
    // until the user starts it.
    if (m_rerun.takeCarryOn()) {
        clearResult();
        refreshPreview(true);
    }
}

bool CloneStickController::canCarryOn() const
{
    return m_rerun.carryOnOffered();
}

}  // namespace seabass::gui
