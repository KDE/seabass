// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/unsupported_schema.hpp"
#include "gui/async_request.hpp"
#include "gui/backup_status_map.hpp"

#include "application/bounded_look.hpp"
#include "application/prefetch_registry.hpp"
#include "application/target_look.hpp"
#include "gui/backup_changelog_text.hpp"
#include "gui/local_file_url.hpp"
#include "gui/sleep_inhibitor.hpp"
#include "gui/library_catalog_cache.hpp"
#include "restore_stick_backup_controller.hpp"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QPointer>
#include <QStorageInfo>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <utility>

#include "gui/stick_backup_paths.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/failed_flushes.hpp"
#include "gui/edit/stick_trouble_notes.hpp"
#include "gui/drive_walk.hpp"
#include "gui/future_result.hpp"
#include "gui/stick_events.hpp"
#include "gui/target_refusal.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/engine/engine_restore_check.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/track_import/stick_import_marks.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "gui/qt_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using application::DetectedStick;
using application::logNoteSentence;
using application::RestoreLogNote;
using application::RestoreOptions;
using application::RestorePreview;
using application::RestoreProgress;
using application::RestoreStickBackup;
using application::RestoreSummary;

namespace
{

RestoreStickBackupController::RestoreProgressHook &restoreProgressHookForTesting()
{
    static RestoreStickBackupController::RestoreProgressHook hook;
    return hook;
}

std::function<void()> &playerCheckHookForTesting()
{
    static std::function<void()> hook;
    return hook;
}

constexpr int PlayerCheckLimitMs = 60000;

std::function<void()> &targetAskedHookForTesting()
{
    static std::function<void()> hook;
    return hook;
}

std::function<QString(const QString &)> &targetIdentifierForTesting()
{
    static std::function<QString(const QString &)> reader;
    return reader;
}

// The identifier a stick backup records for the stick at `root`, and the
// stick as the system tells it apart. To be run through lookWithin(): it
// blocks while the drive does not answer.
std::function<std::pair<QString, application::StickIdentity>()> stickAt(const QString &root)
{
    return [root, hook = targetAskedHookForTesting(), reader = targetIdentifierForTesting()] {
        if (hook) {
            hook();
        }
        const QString identifier = reader ? reader(root)
                                          : QString::fromStdString(infrastructure::system::readStickHardwareInfo(
                                                                       root.toStdString(), std::string())
                                                                       .stickIdentifier);
        return std::pair(identifier, EditSessionRegistry::freshStickIdentityAt(root));
    };
}

QVariantMap diskToVariant(const DetectedStick &disk)
{
    QVariantMap map;
    map["label"] = QString::fromStdString(disk.label);
    // Forward-slash, like every QString path (gui/qt_path.hpp): the page
    // preselects a drive by the stick list's mount point, and on Windows
    // the native "E:\" never equalled the list's "E:/".
    map["mountPoint"] = qtPathFromUtf8(disk.mountPoint);
    map["devicePath"] = QString::fromStdString(disk.devicePath);
    map["wholeDiskPath"] = QString::fromStdString(disk.wholeDiskPath);
    map["capacityBytes"] = static_cast<qlonglong>(disk.capacityBytes);
    map["mounted"] = disk.mounted;
    map["hasNoFilesystem"] = disk.hasNoFilesystem;
    // Not reported as removable media: the page asks the user to confirm
    // it is a drive they use as a stick before restoring onto it.
    map["reportedFixed"] = disk.reportedFixed;
    map["hasDjLibrary"] = disk.rekordboxPath.has_value() || disk.enginePath.has_value();
    // Exposed so the result page can route "referenced tracks are
    // missing" straight to Library Health for this same stick, rather
    // than only naming the problem -- see RestoreStickBackupPage.qml's
    // onRepairLibraryRequested.
    map["rekordboxPath"] = disk.rekordboxPath ? qtPathFromUtf8(*disk.rekordboxPath) : QString();
    map["enginePath"] = disk.enginePath ? qtPathFromUtf8(*disk.enginePath) : QString();
    map["usable"] = disk.mounted && !disk.hasNoFilesystem && !disk.mountPoint.empty() && !disk.silent;
    map["silent"] = disk.silent;
    QVariantList rootEntries;
    for (const auto &entry : disk.rootEntries) {
        rootEntries.push_back(QString::fromStdString(entry));
    }
    map["rootEntries"] = rootEntries;
    map["rootUnlisted"] = disk.rootUnlisted;
    return map;
}

QString phaseName(RestoreProgress::Phase phase)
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

// The two phases that move the bar.
bool phaseHasBytes(RestoreProgress::Phase phase)
{
    return phase == RestoreProgress::Phase::Comparing || phase == RestoreProgress::Phase::Writing;
}

QVariantList toVariantList(const std::vector<std::string> &items)
{
    QVariantList list;
    for (const std::string &item : items) {
        list.push_back(QString::fromStdString(item));
    }
    return list;
}

}  // namespace

struct RestoreStickBackupController::AnalyzeResult
{
    RestorePreview preview;
    bool targetGiven = false;
    // Which drive this preview describes, so restore() can tell whether
    // the drive it is about to write is still that one.
    QString targetRoot;
    QString targetIdentifier;
    application::StickIdentity target;
    // The drive did not answer, and the preview is without it.
    QString silentTarget;
};

struct RestoreStickBackupController::RestoreResult
{
    QString refusal;
    RestoreSummary summary;
};

struct RestoreStickBackupController::MountResult
{
    QString devicePath;
    QString mountPoint;
    QString error;
};

RestoreStickBackupController::RestoreStickBackupController(QObject *parent) : QObject(parent)
{
    connect(&m_restoreWatcher, &QFutureWatcher<std::shared_ptr<RestoreResult>>::finished, this,
            &RestoreStickBackupController::onRestoreFinished);
    connect(&m_listWatcher, &QFutureWatcher<QVariantList>::finished, this,
            &RestoreStickBackupController::onListFinished);
    connect(&m_mountWatcher, &QFutureWatcher<std::shared_ptr<MountResult>>::finished, this,
            &RestoreStickBackupController::onMountFinished);
    // Queued: a save lets go of one hold and takes the next in between.
    for (const auto changed : {&EditSessionRegistry::stateChanged, &EditSessionRegistry::holdsChanged}) {
        connect(EditSessionRegistry::instance(), changed, this, &RestoreStickBackupController::onWritesChanged,
                Qt::QueuedConnection);
    }
    refresh();

    // A stick plugged in or pulled while this page is open lists again (and a listing that failed is tried
    // again): one scan for a burst of events, as the format page and the stick list do it.
    m_debounceTimer.setSingleShot(true);
    m_debounceTimer.setInterval(500);
    connect(&m_debounceTimer, &QTimer::timeout, this, &RestoreStickBackupController::refresh);
    m_monitor = infrastructure::media::createRemovableMediaMonitor();
    m_monitor->start([this]() {
        QMetaObject::invokeMethod(this, [this]() { m_debounceTimer.start(); }, Qt::QueuedConnection);
    });

    // A restore cut off by a pull (#232) never runs again by itself: it
    // may have written, and a player may write the stick before it comes
    // back. Once the very stick is back and checked, Carry On is offered,
    // also past damaged files, which the restore writes again whole.
    m_rerun.setDamageStillOffersCarryOn(true);
    connect(&m_rerun, &PulledTaskRerun::rerunNow, this, [this] { m_rerun.offerCarryOnInstead(); });
    connect(&m_rerun, &PulledTaskRerun::carryOnChanged, this, [this] {
        if (!m_rerun.carryOnOffered()) {
            m_carryOnAdvice.clear();
        }
        emit carryOnChanged();
    });
    connect(this, &RestoreStickBackupController::busyChanged, this, &RestoreStickBackupController::carryOnChanged);
    connect(&m_rerun, &PulledTaskRerun::waitingChanged, this, &RestoreStickBackupController::carryOnChanged);
    connect(&m_rerun, &PulledTaskRerun::backWithProblems, this, [this](const QString &message) {
        setErrorMessage(message);
        emit actionFeedback(message, true, QString());
    });
    // Said before carryOnChanged() of the same offer (setCarryOnOffered()
    // comes first): kept until the offer goes.
    connect(&m_rerun, &PulledTaskRerun::offerLostToAPull, this, [this] {
        const QString message = QStringLiteral(
            "The USB Stick was pulled out again before Carry On began. It is still only partly restored: plug it in "
            "and restore it again.");
        setErrorMessage(message);
        emit actionFeedback(message, true, QString());
    });
    connect(&m_rerun, &PulledTaskRerun::backWithAdvice, this, [this](const QString &message) {
        m_carryOnAdvice = message;
        emit carryOnChanged();
    });
    m_playerCheckLimit.setSingleShot(true);
    m_playerCheckLimit.setInterval(PlayerCheckLimitMs);
    connect(&m_playerCheckLimit, &QTimer::timeout, this, [this] {
        if (!m_checkingPlayerChanges) {
            return;
        }
        // The read stays on its own thread until the stick lets go; its
        // answer, if it comes, is no longer waited for.
        m_checkingPlayerChanges = false;
        emit carryOnChanged();
        if (m_rerun.carryOnOffered()) {
            emit playerChangedFiles({QStringLiteral("Not known: the USB Stick did not answer in time")});
        }
    });
    connect(&m_playerCheckWatcher, &QFutureWatcher<QStringList>::finished, this, [this] {
        QString thrown;
        const QStringList changed = takeResult(m_playerCheckWatcher, &thrown);
        if (!m_checkingPlayerChanges) {
            return;  // given up on at the time limit
        }
        m_playerCheckLimit.stop();
        m_checkingPlayerChanges = false;
        emit carryOnChanged();
        if (!m_rerun.carryOnOffered()) {
            return;  // dropped meanwhile (Start Over, another restore)
        }
        if (!thrown.isEmpty()) {
            // Not knowing is asked like a change: the person decides.
            qWarning() << "Carry On could not look for a player's changes:" << thrown;
            emit playerChangedFiles({QStringLiteral("Not known: the USB Stick could not be read")});
            return;
        }
        if (!changed.isEmpty()) {
            emit playerChangedFiles(changed);
            return;
        }
        startCarryOn();
    });
}

void RestoreStickBackupController::setRestoreProgressHookForTesting(RestoreProgressHook hook)
{
    restoreProgressHookForTesting() = std::move(hook);
}

void RestoreStickBackupController::setTargetAskedHookForTesting(std::function<void()> hook)
{
    targetAskedHookForTesting() = std::move(hook);
}

void RestoreStickBackupController::setTargetIdentifierForTesting(std::function<QString(const QString &)> reader)
{
    targetIdentifierForTesting() = std::move(reader);
}

void RestoreStickBackupController::setPlayerCheckHookForTesting(std::function<void()> hook)
{
    playerCheckHookForTesting() = std::move(hook);
}

RestoreStickBackupController::~RestoreStickBackupController()
{
    if (m_monitor) {
        m_monitor->stop();
    }
    // StickJobs, which has the window's controllers, lets go of one only
    // once it restores nothing (#342), so leaving the page no longer comes
    // here with a restore going. One made elsewhere (a test) still may:
    // a restore still going is asked to stop (it keeps the files it has
    // finished and leaves nothing half written) and waited
    // for, freeze or not (docs/async-requests.md, "Writes are
    // different"), and then what its finished handler would have done
    // without the page: the target's catalogs are forgotten and the stick
    // list is told to look again.
    //
    // Not the backup listing: it only reads the folder and captures
    // nothing of this object, so it runs out on its own and its result is
    // dropped with the watcher.
    //
    // m_restoring, not isRunning(): a restore that has returned but whose
    // finished handler has not run yet is just as unhandled. A mount is
    // not waited for: it changes no stick's contents and captures only
    // its device path, so it finishes on its own.
    m_cancel.cancel();
    // Not needed for a restore waiting on the background reads (its own
    // token wakes it), but harmless and kept with every cancel (#229).
    application::PrefetchRegistry::instance().wakeWriters();
    if (!m_restoring) {
        return;
    }
    awaitQuietly(m_restoreWatcher);
    QString thrown;
    const std::shared_ptr<RestoreResult> result = takeResult(m_restoreWatcher, &thrown);
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(m_restoreTarget.toStdString());
    // As onRestoreFinished(): anything that wrote a byte counts. A restore
    // that threw may have, so it counts too.
    if (!result || !thrown.isEmpty()
        || result->summary.status != RestoreSummary::Status::Failed || result->summary.filesWritten > 0) {
        StickEvents::instance().announceStickContentsChanged(m_restoreTarget);
    }
}

void RestoreStickBackupController::refresh()
{
    // The drives are asked on a thread of their own (#285): one that does not answer holds the walk up, and
    // the window must not wait with it (LatestAnswer: asks made while one is out give one more run, and one
    // that hangs does not stop the next).
    m_disksAsk.ask([]() { return walkDrives(); });
}

void RestoreStickBackupController::onDisks(std::vector<application::DetectedStick> &&found)
{
    QVariantList disks;
    for (const auto &disk : found) {
        disks.push_back(diskToVariant(disk));
    }
    const bool wasSilent = listedAsSilent(m_silentTarget);
    m_disks = std::move(disks);
    emit disksChanged();
    // It answers again: compared once, as its row turns. While it is written
    // the end of that write does it (onWritesChanged()).
    if (wasSilent && !m_silentWhileSaving && labelInList(m_silentTarget) && !listedAsSilent(m_silentTarget)) {
        tryAgain();
    }
    // A listing that worked takes its own error away, and no other (a restore's, a mount's).
    if (!m_listError.isEmpty() && m_errorMessage == m_listError) {
        setErrorMessage({});
    }
    m_listError.clear();
    if (m_drivesListing) {
        m_drivesListing = false;
        emit listingChanged();
    }
    // A mount that ended (if the walk after it fails, this stays set: the page is told with the next listing
    // that works): the list this answer made is of the time after it, so it knows the stick, and
    // the page finds it there (a list from before the mount does not).
    if (m_mountedDevice) {
        QString mountPoint = m_mountedDevice->second;
        if (mountPoint.isEmpty()) {
            // udisksctl's reply may omit the mount point; the fresh disk list knows it either way.
            for (const QVariant &disk : m_disks) {
                const QVariantMap map = disk.toMap();
                if (map["devicePath"].toString() == m_mountedDevice->first) {
                    mountPoint = map["mountPoint"].toString();
                    break;
                }
            }
        }
        m_mountedDevice.reset();
        emit driveMounted(mountPoint);
    }
}

// The walk of the drives threw (a stick pulled while it was asked, a system call that failed): the page
// stops saying it is looking and says what happened. The monitor asks again with the next plug-in or pull,
// and a later good listing takes the message away.
void RestoreStickBackupController::onDisksFailed(const QString &why)
{
    if (m_drivesListing) {
        m_drivesListing = false;
        emit listingChanged();
    }
    // A restore running has its own word to say (a stick pulled under it is the likely cause of this), and
    // any other message of the page stays as well: this one replaces nothing but its own or an empty one.
    if (m_restoring || (!m_errorMessage.isEmpty() && m_errorMessage != m_listError)) {
        return;
    }
    m_listError = QStringLiteral("The drives could not be listed (%1). Plug the drive in again, or open this page again.")
                      .arg(why);
    setErrorMessage(m_listError);
}

void RestoreStickBackupController::setArchivePath(const QString &path)
{
    const QString cleaned = localPathFromUrl(path);
    if (m_archivePath == cleaned) {
        return;
    }
    m_archivePath = cleaned;
    // What was confirmed was the restore of the backup being left (#631).
    m_confirmAgainFor.clear();
    m_keepFirstConfirmed = false;
    // Carry On restores the backup whose restore stopped: another one
    // picked drops the wait for the stick and the offer (review MUST 5).
    if (!m_restoring) {
        m_rerun.cancel();
    }
    m_archiveInfo.clear();
    m_preview.clear();
    m_result.clear();
    // An analysis of the archive being left is over: its answer would
    // describe that archive under this one's name. Ended after the old
    // description is gone, so its ending announces an empty one.
    m_analyze.cancel();
    emit archivePathChanged();
    emit archiveInfoChanged();
    emit previewChanged();
    emit resultChanged();
}

void RestoreStickBackupController::setDefaultBackupDirectory(const QString &directory)
{
    if (m_defaultBackupDirectory == directory) {
        return;
    }
    m_defaultBackupDirectory = directory;
    emit defaultBackupDirectoryChanged();
    refreshKnownBackups();
}

QString RestoreStickBackupController::archivePathForLabel(const QString &label) const
{
    return gui::existingArchivePathForLabel(m_defaultBackupDirectory, label);
}

void RestoreStickBackupController::refreshKnownBackups()
{
    if (m_listing) {
        // The folder changed mid-listing: list again once this one lands,
        // so the list ends up being the folder asked for last.
        m_refreshAgain = true;
        return;
    }
    const fs::path directory = pathFromQString(m_defaultBackupDirectory);
    m_listWatcher.setFuture(runRead([directory]() {
        QVariantList backups;
        if (directory.empty()) {
            return backups;
        }
        for (const application::StickBackupDescription &d : application::RestoreStickBackup::describeAll(directory)) {
            QVariantMap map;
            map["archivePath"] = pathToQString(d.archivePath);
            map["fileName"] = pathToQString(d.archivePath.filename());
            map["error"] = QString::fromStdString(d.error);
            map["label"] = QString::fromStdString(d.stickLabel);
            map["identifier"] = QString::fromStdString(d.stickIdentifier);
            setBackupStatus(map, d.status, d.wholeLibraryFrom, d.librariesHeld);
            map["createdAt"] = QDateTime::fromSecsSinceEpoch(d.createdAtUnix).toString(Qt::ISODate);
            map["entries"] = static_cast<qlonglong>(d.entries);
            map["bytes"] = static_cast<qlonglong>(d.archiveBytes);
            map["sourceReadOnly"] = d.sourceReadOnly;
            map["name"] = QString::fromStdString(d.userName);
            map["lacksCatalog"] = d.lacksCatalog;
            backups.push_back(map);
        }
        return backups;
    }));
    m_listing = true;
    emit knownBackupsChanged();
}

void RestoreStickBackupController::onListFinished()
{
    QString thrown;
    QVariantList backups = takeResult(m_listWatcher, &thrown);
    m_listing = false;
    if (m_refreshAgain) {
        // A listing of a folder no longer asked for: not shown, and the
        // page stays listing until the one it asked for has landed.
        m_refreshAgain = false;
        refreshKnownBackups();
        return;
    }
    m_knownBackups = std::move(backups);
    if (!thrown.isEmpty()) {
        setErrorMessage(QStringLiteral("Could not list the backup folder: ") + thrown);
    }
    emit knownBackupsChanged();
}

void RestoreStickBackupController::mount(const QString &devicePath)
{
    if (busy() || devicePath.isEmpty()) {
        return;
    }
    m_mounting = true;
    emit busyChanged();
    setErrorMessage({});
    // Not the writes' pool: a mount changes no stick's contents, and the
    // end of the process must not wait on one without limit.
    m_mountWatcher.setFuture(runRead([devicePath]() {
        auto result = std::make_shared<MountResult>();
        result->devicePath = devicePath;
        auto mounter = infrastructure::media::createRemovableMediaMounter();
        std::string error;
        if (const std::optional<std::string> mountPoint = mounter->mount(devicePath.toStdString(), error)) {
            result->mountPoint = qtPathFromUtf8(*mountPoint);  // the spelling diskToVariant gives
        } else {
            result->error = QString::fromStdString(error);
        }
        return result;
    }));
}

void RestoreStickBackupController::onMountFinished()
{
    QString thrown;
    const std::shared_ptr<MountResult> result = takeResult(m_mountWatcher, &thrown);
    m_mounting = false;
    if (!thrown.isEmpty()) {
        setErrorMessage(thrown);
        emit actionFeedback(thrown, true, QString());
    }
    emit busyChanged();
    if (!result) {
        return;
    }
    if (!result->error.isEmpty()) {
        setErrorMessage(QStringLiteral("Couldn't mount %1: %2").arg(result->devicePath, result->error.trimmed()));
        emit actionFeedback(m_errorMessage, true, QString());
        return;
    }
    // The page is told when the list that knows the stick has come, not now: its own list is from before.
    m_mountedDevice = std::make_pair(result->devicePath, result->mountPoint);
    m_disksAsk.dropOlder();
    refresh();
}

std::optional<QString> RestoreStickBackupController::labelInList(const QString &targetRoot) const
{
    for (const QVariant &disk : m_disks) {
        const QVariantMap map = disk.toMap();
        if (!targetRoot.isEmpty() && map["mountPoint"].toString() == targetRoot) {
            return map["label"].toString();
        }
    }
    return std::nullopt;
}

bool RestoreStickBackupController::listedAsSilent(const QString &targetRoot) const
{
    return !targetRoot.isEmpty() && std::any_of(m_disks.begin(), m_disks.end(), [&](const QVariant &disk) {
        const QVariantMap map = disk.toMap();
        return map["mountPoint"].toString() == targetRoot && map["silent"].toBool();
    });
}

bool RestoreStickBackupController::savingTo(const QString &targetRoot) const
{
    const auto *registry = EditSessionRegistry::instance();
    return registry->writingAt(targetRoot) || !registry->placeJobAt(targetRoot).first.isEmpty()
        || infrastructure::track_import::StickImportMarks::instance().importingAt(pathFromQString(targetRoot));
}

QString RestoreStickBackupController::targetIsSilentText(const QString &targetRoot, bool saving) const
{
    const std::optional<QString> label = labelInList(targetRoot);
    const bool isStick = label.has_value();
    const QString silent = QString::fromStdString(application::targetIsSilent(label.value_or(QString()).toStdString(), isStick));
    if (saving) {
        // Unplugging it would cut that off.
        return silent
            + (isStick ? QStringLiteral("Seabass is still saving. Leave the stick plugged in and try again when that is done.")
                       : QStringLiteral("Seabass is still saving. Try again when that is done."));
    }
    return silent + QStringLiteral("Nothing was written to it. ")
        + QString::fromStdString(application::whatToDoWithASilentTarget(isStick));
}

void RestoreStickBackupController::saySilent(const QString &targetRoot)
{
    const QString target = targetRoot;  // may be m_silentTarget, which setErrorMessage() empties
    const bool saving = savingTo(target);
    setErrorMessage(targetIsSilentText(target, saving));
    m_silentTarget = target;
    m_silentWhileSaving = saving;
    emit canTryAgainChanged();
}

void RestoreStickBackupController::tryAgain()
{
    if (m_silentTarget.isEmpty() || m_restoring) {
        return;
    }
    const QString target = m_silentTarget;
    setErrorMessage({});
    analyze(target);
}

void RestoreStickBackupController::onWritesChanged()
{
    if (m_silentTarget.isEmpty() || m_restoring) {
        return;
    }
    const bool saving = savingTo(m_silentTarget);
    if (m_silentWhileSaving && !saving) {
        tryAgain();
    } else if (saving && !m_silentWhileSaving) {
        saySilent(m_silentTarget);
    }
}

std::optional<std::pair<QString, application::StickIdentity>> RestoreStickBackupController::stickOrSaySilent(const QString &targetRoot)
{
    auto look = application::lookWithin(std::min(application::driveAnswersWithin(), std::chrono::milliseconds(3000)),
                                        application::CancellationToken::none(), stickAt(targetRoot));
    if (!look.answer) {
        saySilent(targetRoot);
        emit actionFeedback(m_errorMessage, true, QString());
    } else if (canTryAgain()) {
        setErrorMessage({});
    }
    return std::move(look.answer);
}

void RestoreStickBackupController::analyze(const QString &targetRoot)
{
    if (m_archivePath.isEmpty() || m_restoring) {
        return;
    }
    if (!m_silentTarget.isEmpty() && targetRoot != m_silentTarget) {
        setErrorMessage({});  // about the drive picked before
    }
    // The same archive and drive again is answered by the analysis
    // running; another supersedes it (AsyncRequest).
    RestoreOptions options;
    options.archivePath = pathFromQString(m_archivePath);
    options.targetRoot = pathFromQString(targetRoot);
    bool targetGiven = !targetRoot.isEmpty();
    m_analyze.start(m_archivePath + QLatin1Char('\n') + targetRoot, targetRoot,
                    [options, targetGiven, targetRoot, askStick = stickAt(targetRoot)](
                        application::CancellationToken cancel) mutable {
        // Nothing to read for an analysis nobody waits for any more; the
        // preview inside stops on the same token.
        cancel.throwIfCancelled();
        options.cancel = cancel;
        auto result = std::make_shared<AnalyzeResult>();
        if (targetGiven) {
            // The same identity a stick backup records for the stick it
            // was taken from. An empty label on both this read and the one
            // in restore(), so the two can only differ if the drive does.
            const auto look = application::lookWithin(application::driveAnswersWithin(), cancel, askStick);
            cancel.throwIfCancelled();
            if (look.answer) {
                result->targetRoot = targetRoot;
                result->targetIdentifier = look.answer->first;
                result->target = look.answer->second;
            } else {
                result->silentTarget = targetRoot;
                targetGiven = false;
                options.targetRoot.clear();
            }
        }
        result->targetGiven = targetGiven;
        cancel.throwIfCancelled();
        result->preview = RestoreStickBackup::preview(options);
        cancel.throwIfCancelled();
        return result;
    },
                    {
                        [this](std::shared_ptr<AnalyzeResult> &&result) { onAnalyzeFinished(result, {}); },
                        [this](const QString &message) { onAnalyzeFinished(nullptr, message); },
                        [this]() {
                            emit archiveInfoChanged();
                            emit previewChanged();
                        },
                    });
}

void RestoreStickBackupController::onAnalyzeFinished(const std::shared_ptr<AnalyzeResult> &result,
                                                     const QString &thrown)
{
    QString notTheFirst;
    bool looksChanged = false;
    if (!thrown.isEmpty()) {
        setErrorMessage(prefixedReadError(QStringLiteral("Could not read the backup: "), thrown, ReadSite::Backup));
    }
    if (result) {
        const RestorePreview &p = result->preview;
        QVariantMap info;
        info["error"] = QString::fromStdString(p.error);
        info["label"] = QString::fromStdString(p.stickLabel);
        info["identifier"] = QString::fromStdString(p.stickIdentifier);
        setBackupStatus(info, p.status, p.wholeLibraryFrom, p.librariesHeld);
        info["createdAt"] = QDateTime::fromSecsSinceEpoch(p.createdAtUnix).toString(Qt::ISODate);
        info["entries"] = static_cast<qlonglong>(p.entries);
        info["bytes"] = static_cast<qlonglong>(p.bytes);
        info["sourceReadOnly"] = p.sourceReadOnly;
        info["rejectedCount"] = static_cast<qlonglong>(p.rejected.size());
        info["unreadableEntries"] = static_cast<qlonglong>(p.unreadableEntries);
        m_archiveInfo = info;
        QVariantMap preview;
        if (result->targetGiven && p.error.empty()) {
            preview["filesToWrite"] = static_cast<qlonglong>(p.filesToWrite);
            preview["filesUnchanged"] = static_cast<qlonglong>(p.filesUnchanged);
            preview["filesHeldBack"] = static_cast<qlonglong>(p.filesHeldBack);
            preview["bytesToWrite"] = static_cast<qlonglong>(p.bytesToWrite);
            preview["extras"] = static_cast<qlonglong>(p.extras);
            preview["targetHasEngineLibrary"] = p.targetHasEngineLibrary;
            if (p.freeBytesAtTarget) {  // left out when it could not be measured
                preview["freeBytes"] = static_cast<qlonglong>(*p.freeBytesAtTarget);
            }
            preview["enoughFreeSpace"] = p.enoughFreeSpace;
            preview["rollsBackUnfinishedUpdate"] = p.rollsBackUnfinishedUpdate;
            preview["extrasStay"] = QString::fromStdString(p.extrasStay);
            // #499: what the restore does with each library left with
            // unfinished changes, as an overlay and as an exact restore.
            QVariantList logNotes;
            for (const RestoreLogNote &note : p.logNotes) {
                QVariantMap entry;
                entry["database"] = QString::fromStdString(note.database);
                entry["text"] = QString::fromStdString(logNoteSentence(note, false));
                entry["textExact"] = QString::fromStdString(logNoteSentence(note, true));
                logNotes.append(entry);
            }
            preview["logNotes"] = logNotes;
        }
        m_preview = preview;
        m_previewExtras = p.extrasSeen;
        if (result->targetGiven) {
            if (std::exchange(m_keepFirstConfirmed, false) && result->targetRoot == m_restoreTarget) {
                notTheFirst = targetRefusal(m_restoreConfirmed.target, result->target, m_restoreLabel, TargetPickedIn::DriveList);
                looksChanged = result->targetIdentifier != m_restoreConfirmed.identifier;
            } else {
                m_analyzedTargetIdentifier = result->targetIdentifier;
                m_analyzedTarget = result->target;
            }
            m_analyzedTargetRoot = result->targetRoot;
        } else if (result->silentTarget.isEmpty()) {
            m_keepFirstConfirmed = false;
        }
        if (!p.error.empty()) {
            setErrorMessage(userFacingReadError(QString::fromStdString(p.error), ReadSite::Backup));
        } else {
            setErrorMessage({});
            if (!result->silentTarget.isEmpty()) {
                saySilent(result->silentTarget);
            }
        }
    }
    emit archiveInfoChanged();
    emit previewChanged();
    // The number is new: the restore that stopped for it asks again (#631).
    const QString askAgain = std::exchange(m_confirmAgainFor, {});
    if (!notTheFirst.isEmpty()) {
        setErrorMessage(notTheFirst);
        emit actionFeedback(notTheFirst, true, QString());
        return;
    }
    if (looksChanged) {
        emit targetChangedSinceAnalysis(result->targetRoot);
        return;
    }
    if (!askAgain.isEmpty() && result && result->targetRoot == askAgain && result->preview.error.empty()) {
        emit confirmAgain(askAgain);
    }
}

void RestoreStickBackupController::applyProgress(const RestoreProgress &progress)
{
    const QString phase = phaseName(progress.phase);
    const bool phaseChanged = phase != m_phase;
    m_phase = phase;
    m_comparesAfterACut = progress.phase == RestoreProgress::Phase::Comparing && progress.afterACut;
    m_comparesForThePlace = progress.onlyThePlace;
    m_filesDone = static_cast<qlonglong>(progress.filesDone);
    m_filesTotal = static_cast<qlonglong>(progress.filesTotal);
    m_bytesDone = static_cast<qlonglong>(progress.bytesDone);
    m_bytesTotal = static_cast<qlonglong>(progress.bytesTotal);
    m_currentFile = QString::fromStdString(progress.currentFile);
    // The speed and the time left come from one TransferEstimate (see
    // domain/transfer_estimate.hpp). It works on what this phase moved,
    // not on bytesDone: on a restore run again onto a half-restored
    // drive bytesDone starts at what was already there.
    const qint64 now = m_progressClock.elapsed();
    if (phaseChanged) {
        // Reading the drive says nothing about how fast it is written.
        m_estimate.restart(now, static_cast<qint64>(progress.bytesMoved), static_cast<qint64>(progress.filesDone));
        m_estimate.setBytesBefore(static_cast<qint64>(progress.bytesDone) - static_cast<qint64>(progress.bytesMoved));
    }
    if (phaseHasBytes(progress.phase) && progress.bytesLeft.has_value()) {
        // Only the writing phase knows the files still to write; while
        // comparing, filesDone counts what is already there.
        const bool writing = progress.phase == RestoreProgress::Phase::Writing;
        const qint64 filesLeft = writing ? static_cast<qint64>(progress.filesTotal - progress.filesDone) : 0;
        m_estimate.update(now, static_cast<qint64>(progress.bytesMoved), static_cast<qint64>(*progress.bytesLeft),
                          static_cast<qint64>(progress.filesDone), filesLeft);
        m_bytesPerSecond = m_estimate.bytesPerSecond();
        m_etaSeconds = m_estimate.etaSeconds();
        m_waiting = m_estimate.waiting();
        // The bar goes by the work (bytes and files) while writing. What
        // was already on the drive counts as done from the start.
        m_progressFraction = writing ? m_estimate.fraction() : -1.0;
        m_keepAlive.feed({static_cast<qint64>(progress.bytesMoved), static_cast<qint64>(*progress.bytesLeft),
                          static_cast<qint64>(progress.filesDone), filesLeft});
    } else {
        m_keepAlive.stop();
        m_bytesPerSecond = 0;
        m_etaSeconds = -1;
        m_waiting = false;
        m_progressFraction = -1.0;
    }
    emit progressChanged();
}

void RestoreStickBackupController::keepEstimateAlive()
{
    if (!(m_restoring)) {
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

QString RestoreStickBackupController::copyRefusal(const QString &targetRoot) const
{
    auto *registry = EditSessionRegistry::instance();
    if (!targetRoot.isEmpty()) {
        const QString onTarget =
            registry->copyRunningRefusal(registry->libraryIdForPath(targetRoot), targetRoot, QStringLiteral("restore"));
        if (!onTarget.isEmpty()) {
            return onTarget;
        }
        // Nor while a save copies tracks from it (#342): it would read the
        // stick's files as they are replaced.
        if (const QString saving = registry->saveReadingRefusal(targetRoot); !saving.isEmpty()) {
            return saving;
        }
    }
    if (m_archivePath.isEmpty()) {
        return {};
    }
    const QString folder = QFileInfo(m_archivePath).absolutePath();
    const QString archiveStick = registry->listedStickRootHolding(folder);
    if (!archiveStick.isEmpty()) {
        const QString onIt = registry->copyRunningRefusal(registry->libraryIdForPath(archiveStick), archiveStick,
                                                          QStringLiteral("restoreFrom"));
        if (!onIt.isEmpty()) {
            return onIt;
        }
    }
    const QString archiveId = m_archiveInfo.value("identifier").toString();
    return archiveId.isEmpty() ? QString()
                               : registry->copyRunningRefusal(archiveId, QString(), QStringLiteral("restoreBackupOf"));
}

void RestoreStickBackupController::confirming()
{
    m_confirmed = Confirmed{m_analyzedTargetIdentifier, m_analyzedTarget, m_previewExtras};
}

void RestoreStickBackupController::restore(const QString &targetRoot, bool exact, bool checkEveryFile)
{
    m_confirmAgainFor.clear();
    const bool carryOnRun = m_carryOnAsked;
    m_carryOnAsked = false;
    // Without a confirmation (a Carry On): as the drive was looked at last.
    const Confirmed asSeen{m_analyzedTargetIdentifier, m_analyzedTarget, m_previewExtras};
    const std::optional<Confirmed> inDialog = std::exchange(m_confirmed, std::nullopt);
    const Confirmed confirmed = inDialog && !carryOnRun ? *inDialog : asSeen;
    // A Carry On refused before it began wrote nothing: the offer is back,
    // and the user can press it again (#232).
    const auto keepCarryOnOffer = [this, carryOnRun] {
        if (carryOnRun) {
            m_rerun.returnCarryOn();
        }
    };

    if (busy() || m_archivePath.isEmpty() || targetRoot.isEmpty()) {
        keepCarryOnOffer();
        emit actionFeedback(QStringLiteral("Still busy. Try again once the current operation finishes."), true,
                            QString());
        return;
    }
    // Before anything is locked, held or opened: a copy from a stick this
    // restore touches would only refuse it halfway, by the backup's lock.
    if (const QString copying = copyRefusal(targetRoot); !copying.isEmpty()) {
        keepCarryOnOffer();
        auto *registry = EditSessionRegistry::instance();
        emit registry->directWriteRefused(registry->libraryIdForPath(targetRoot), copying, QStringLiteral("waits"));
        return;
    }
    // The drive about to be written has to be the drive the user saw the
    // preview for. Between that preview and pressing Restore, a stick can
    // be pulled and another plugged in at the same mount point -- same
    // path, same label on a desk full of "NO NAME" sticks -- and the
    // confirm dialog would still show the old drive's name and file
    // counts. Re-identified here, at the last moment before the write,
    // rather than trusted from the preview.
    //
    // Two drives with no readable identity at all compare equal (empty to
    // empty): there is nothing to tell them apart with, and warning on
    // every restore to such a drive would teach the user to click through
    // the warning.
    //
    // The volume number alone is the same on a stick and on an exact copy of
    // it. Told only by the run, there would be no way on to that other one:
    // it is picked in the list already (#631).
    {
        const auto now = stickOrSaySilent(targetRoot);
        if (!now) {
            keepCarryOnOffer();
            return;
        }
        // Only once it answered: until then Try Again still compares with the
        // stick that was confirmed first. From here on it is the run that
        // does, or Look Again, which starts over with the stick that is there.
        m_keepFirstConfirmed = false;
        const bool sameDrive = targetRoot == m_analyzedTargetRoot && now->first == confirmed.identifier
            && targetRefusal(confirmed.target, now->second, QString(), TargetPickedIn::DriveList).isEmpty();
        if (!sameDrive) {
            keepCarryOnOffer();
            emit targetChangedSinceAnalysis(targetRoot);
            return;
        }
    }
    // The target stick's library is overwritten, so it is locked. The
    // archive's own library is locked too only when the archive is on its
    // stick: restoring takes the archive's write lock there and may
    // truncate it or rewrite its journal, on that stick. An archive
    // anywhere else (the computer, another stick) is only read, under its
    // own file lock (RestoreStickBackup::execute), and its library's stick
    // is not touched: holding that library would keep its saves out for
    // the whole restore, though nothing of it is written (#342). A stick
    // the archive is read from is held as the restore's source all the
    // same (sourceRoot below), by design.
    const QString targetId = EditSessionRegistry::instance()->libraryIdForPath(targetRoot);
    const QString archiveId = m_archiveInfo.value("identifier").toString();
    const bool archiveOnItsStick =
        !archiveId.isEmpty()
        && EditSessionRegistry::instance()->libraryIdOfDriveHolding(QFileInfo(m_archivePath).absolutePath()) == archiveId;
    QStringList libraryIds{targetId};
    if (archiveOnItsStick && archiveId != targetId) {
        libraryIds.push_back(archiveId);
    }
    if (auto refusal = m_writeHold.acquire(libraryIds, QString(),
                                          // A Carry On waited for goes through
                                          // carryOn() again: same stick, same backup,
                                          // still a Carry On, and the look for
                                          // changes made meanwhile runs again.
                                          [this, targetRoot, exact, checkEveryFile, carryOnRun,
                                           confirmed] {
                                              if (carryOnRun) {
                                                  carryOn();
                                              } else {
                                                  // What was confirmed, also when the
                                                  // drive was looked at again since (#631).
                                                  m_confirmed = confirmed;
                                                  restore(targetRoot, exact, checkEveryFile);
                                              }
                                          },
                                          {}, {},
                                          DirectWriteHold::Kind::Exclusive, {},
                                          // The target is the restore's until it ends, and the
                                          // stick the backup is read from, if it is on one (#402).
                                          QStringLiteral("restore"), targetRoot,
                                          EditSessionRegistry::instance()->listedStickRootHolding(
                                              QFileInfo(m_archivePath).absolutePath()))) {
        keepCarryOnOffer();
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder, m_writeHold.refusedLibraryId());

        }
        return;
    }
    {
        // The sticks the restore works on (#232): the target, whose library
        // it replaces, and the stick the backup is read from when that is
        // another one.
        std::vector<PulledTaskRerun::Stick> sticks{
            {targetRoot, QDir(targetRoot).filePath(QStringLiteral("PIONEER")),
             QDir(targetRoot).filePath(QStringLiteral("Engine Library")), true}};
        const QString archiveStick =
            EditSessionRegistry::instance()->listedStickRootHolding(QFileInfo(m_archivePath).absolutePath());
        if (!archiveStick.isEmpty() && archiveStick != targetRoot) {
            sticks.push_back({archiveStick, {}, {}});
        }
        m_rerun.begin(tr("The restore onto %1").arg(targetRoot), sticks);
        m_lastExact = exact;
        m_lastTargetIdentity = EditSessionRegistry::instance()->strongStickIdentityAt(targetRoot);
        // A Carry On keeps the stamps it carries on from until it makes
        // new ones: one cut before its plan leaves the old ones to compare
        // with (#232).
        if (!carryOnRun) {
            m_lastStamps.clear();
        }
        m_runIsCarryOn = carryOnRun;
        if (!carryOnRun) {
            m_extrasAtStop.reset();
            m_extraStampsAtStop.clear();
            m_archiveRestored = archiveStamp();
        }
        noteRestoreBegins(targetRoot, carryOnRun);
    }
    // The backup's library is free all the same, but a copy from its stick
    // would back that stick up into this very backup first.
    if (!archiveId.isEmpty() && archiveId != targetId && !archiveOnItsStick) {
        m_archiveRead = EditSessionRegistry::instance()->holdArchiveRead(archiveId, m_archiveInfo.value("label").toString());
    }
    setErrorMessage({});
    setStatusMessage({});
    m_result.clear();
    emit resultChanged();
    m_restoring = true;
    emit busyChanged();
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
    m_cancel = application::CancellationToken();
    RestoreOptions options;
    options.archivePath = pathFromQString(m_archivePath);
    options.targetRoot = pathFromQString(targetRoot);
    m_restoreTarget = targetRoot;
    options.exact = exact;
    options.checkEveryFile = checkEveryFile;
    options.cancel = m_cancel;
    options.targetIdentity = m_lastTargetIdentity.toStdString();
    options.targetSerial = EditSessionRegistry::instance()->stickIdentityAt(targetRoot).hardwareSerial;
    options.targetPartlyRestored = carryOnRun || m_recordBefore.has_value();
    if (carryOnRun && exact) {
        const std::vector<std::string> atStop = m_extrasAtStop.value_or(std::vector<std::string>{});
        options.removableExtras = std::set<std::string>(atStop.begin(), atStop.end());
        options.removableExtraStamps = m_extraStampsAtStop;
    } else if (exact) {
        options.confirmedExtras = confirmed.extras;
    }
    // The check reads the target the restore has just written, which every
    // other reader keeps off until the restore is done (#342).
    options.libraryCheck = [check = withSchemaWording(infrastructure::engine::checkRestoredEngineLibrary)](
                               const std::filesystem::path &root) {
        const infrastructure::StickJobGate::OwnReads ownReads;
        return check(root);
    };
    // The label the drive carries, from the same list the page picked it
    // in: a restore onto a stick called something else than the backup's
    // makes its Engine covers label-proof. A folder has none, and gets
    // the library exactly as backed up.
    for (const QVariant &disk : m_disks) {
        const QVariantMap map = disk.toMap();
        if (!targetRoot.isEmpty() && map["mountPoint"].toString() == targetRoot) {
            options.targetLabel = map["label"].toString().toStdString();
            // A drive from the list, whether or not it has a label.
            options.targetIsStick = true;
            break;
        }
    }
    m_restoreConfirmed = confirmed;
    m_restoreLabel = QString::fromStdString(options.targetLabel);
    // The writing takes a while, and so does the comparing before it: asked
    // on the worker, of the system itself. Of a drive that is gone the
    // restore itself says so (lookAtTarget()).
    options.targetRefusal = [picked = confirmed.target,
                             targetRoot, label = QString::fromStdString(options.targetLabel)] {
        return targetRefusal(picked, EditSessionRegistry::freshStickIdentityAt(targetRoot), label, TargetPickedIn::DriveList)
            .toStdString();
    };
    QPointer<RestoreStickBackupController> self(this);
    auto lastPost = std::make_shared<std::chrono::steady_clock::time_point>();
    options.onProgress = [self, lastPost, hook = restoreProgressHookForTesting(),
                          cancel = m_cancel](const RestoreProgress &progress) mutable {
        if (hook) {
            hook(progress, cancel);
        }
        auto now = std::chrono::steady_clock::now();
        bool edge = progress.bytesDone == progress.bytesAlreadyPresent || progress.bytesDone == progress.bytesTotal;
        if (!edge && now - *lastPost < std::chrono::milliseconds(100)) {
            return;
        }
        *lastPost = now;
        RestoreProgress copy = progress;
        QMetaObject::invokeMethod(
            self, [self, copy] {
                if (self) {
                    self->applyProgress(copy);
                }
            },
            Qt::QueuedConnection);
    };
    // Awake for the whole restore: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Restoring a stick backup"));
    const QString flushKey = FailedFlushStore::keyFor(m_lastTargetIdentity, targetRoot);
    m_restoreWatcher.setFuture(QtConcurrent::run([keepAwake, options, flushKey, targetRoot]() {
        auto result = std::make_shared<RestoreResult>();
        result->refusal = refuseIfDjSoftwareRunning();
        if (!result->refusal.isEmpty()) {
            return result;
        }
        // A stick that gave read errors before gets every file that looks
        // unchanged compared (#407); one that gives them now, or gives other
        // bytes than the backup's under the same size and time, is noted
        // for the next time. A folder is not a stick, and gets neither.
        const auto stick = options.targetIsStick
            ? stickWriteKeyFor(pathToUtf8(options.targetRoot), options.targetLabel)
            : std::nullopt;
        RestoreOptions run = options;
        run.readErrorsSeen = readErrorsNoted(stick);
        const FailedFlushStore flushes;
        const QString backup = pathToQString(run.archivePath.lexically_normal());
        if (options.targetIsStick) {
            run.earlierFailedFlush = flushes.find(flushKey, backup);
            run.onFlushFailed = [&] { flushes.noteFailed(flushKey, targetRoot, backup); };
            run.onFirstWrite = [&] { flushes.noteWriting(flushKey, targetRoot, backup); };
            run.onPulledWhileWriting = [&] { flushes.notePulled(flushKey, targetRoot, backup); };
        }
        result->summary = RestoreStickBackup::execute(run);
        // Also when a run stopped with everything it wrote on the stick, and
        // none before it was in doubt.
        if (options.targetIsStick && result->summary.onlyTheBackupThere) {
            flushes.remove(flushKey);
        } else if (options.targetIsStick
                   && (application::everyFileIsThere(result->summary)
                       || (!run.earlierFailedFlush && !result->summary.writesUnconfirmed))) {
            flushes.noteSound(flushKey, backup);
        }
        // Files that differ after a run that was cut short say nothing of the
        // stick (#604); after a flush that failed they do.
        const bool wasCut = run.earlierFailedFlush && run.earlierFailedFlush->onlyPulled;
        if (result->summary.filesUnreadable > 0 || (result->summary.filesRepaired > 0 && !wasCut)
            || result->summary.filesFoundBadNotWritten > 0) {
            noteStickTrouble(stick, domain::StickTroubleNote::Event::ReadError);
        }
        return result;
    }));
}

void RestoreStickBackupController::cancel()
{
    // Stopped by the user: nothing waits for a stick (#232).
    m_rerun.cancel();
    m_cancel.cancel();
    // A restore waiting for background reads to let go sees it at once.
    application::PrefetchRegistry::instance().wakeWriters();
}

void RestoreStickBackupController::clearResult()
{
    if (m_restoring) {
        return;
    }
    m_result.clear();
    emit resultChanged();
    setErrorMessage({});
    setStatusMessage({});
    // Closing the report keeps a Carry On offered or waited for: the
    // stick is still only partly restored, and the form shows the offer
    // again. Picking another backup or drive, or leaving the page, drops it.
}

void RestoreStickBackupController::dropRerun()
{
    m_rerun.cancel();
}

QString RestoreStickBackupController::archiveStamp() const
{
    if (m_archivePath.isEmpty()) {
        return {};
    }
    const QFileInfo info(m_archivePath);
    if (!info.exists()) {
        return m_archivePath + QStringLiteral("|gone");
    }
    return QStringLiteral("%1|%2|%3").arg(m_archivePath).arg(info.size()).arg(info.lastModified().toMSecsSinceEpoch());
}

QString RestoreStickBackupController::carryOnSubject() const
{
    if (!m_rerun.carryOnOffered()) {
        return {};
    }
    return QStringLiteral("Onto %1, %2.")
        .arg(QDir::toNativeSeparators(m_restoreTarget),
             m_lastExact ? QStringLiteral("Exact restore") : QStringLiteral("Overlay (keeps other files)"));
}

void RestoreStickBackupController::carryOn()
{
    if (!canCarryOn()) {
        return;
    }
    if (refuseCarryOnForArchive()) {
        return;
    }
    // What a player may have written since the restore stopped is looked
    // for first, off the GUI thread: the stick may be slow.
    m_checkingPlayerChanges = true;
    emit carryOnChanged();
    const std::filesystem::path root = pathFromQString(m_restoreTarget);
    // A read: on a thread of its own, never on the writes' pool, which
    // the end of the process waits for without a limit (review SHOULD).
    m_playerCheckLimit.start();
    m_playerCheckWatcher.setFuture(runRead([root, stamps = m_lastStamps, hook = playerCheckHookForTesting()]() {
        if (hook) {
            hook();
        }
        QStringList changed;
        for (const std::string &relative : application::filesChangedSinceRestore(root, stamps)) {
            changed << QString::fromStdString(relative);
        }
        return changed;
    }));
}

bool RestoreStickBackupController::refuseCarryOnForArchive()
{
    if (archiveStamp() == m_archiveRestored) {
        return false;
    }
    const bool otherBackup = !m_archiveRestored.startsWith(m_archivePath + QLatin1Char('|'));
    m_rerun.cancel();
    const QString message = otherBackup
        ? QStringLiteral("Carry On was for the backup whose restore stopped, and another backup is picked now. "
                         "Press Restore to restore it.")
        : QStringLiteral("The backup changed since the restore stopped, so Carry On would mix two backups on the "
                         "USB Stick. Press Restore to restore it again.");
    setErrorMessage(message);
    emit actionFeedback(message, true, QString());
    return true;
}

void RestoreStickBackupController::carryOnAnyway()
{
    if (canCarryOn()) {
        startCarryOn();
    }
}

void RestoreStickBackupController::startCarryOn()
{
    if (busy() || !m_rerun.carryOnOffered()) {
        return;
    }
    const QString target = m_restoreTarget;
    // The watch saw the very stick come back; it may have been swapped
    // since the offer.
    const QString identity = EditSessionRegistry::instance()->strongStickIdentityAt(target);
    if (identity.isEmpty() || identity != m_lastTargetIdentity) {
        m_rerun.cancel();
        const QString message =
            QStringLiteral("The drive at %1 is not the USB Stick the restore stopped on. Pick the drive and restore again.")
                .arg(target);
        setErrorMessage(message);
        emit actionFeedback(message, true, QString());
        return;
    }
    // A copy from a stick the restore touches: restore() says so and
    // starts nothing, and the offer stays for later.
    if (!copyRefusal(target).isEmpty()) {
        restore(target, m_lastExact, true);
        return;
    }
    // Asked again: the player question may have stood open a while.
    if (refuseCarryOnForArchive()) {
        return;
    }
    const auto stick = stickOrSaySilent(target);
    if (!stick) {
        return;  // the offer stays
    }
    if (!m_rerun.takeCarryOn()) {
        return;
    }
    // The same stick as the restore that stopped, checked above: the
    // preview's drive check would only ask again.
    m_analyzedTargetRoot = target;
    m_analyzedTargetIdentifier = stick->first;
    // The stick of the drive list, which is the one checked above, and never
    // stick->second: exchanged before the list has heard of it, that is the
    // other stick already, and restore() and the run would compare that one
    // with itself and write to it (#631).
    m_analyzedTarget = EditSessionRegistry::instance()->stickIdentityAt(target);
    // Every file is read and compared: one the pull cut short has the
    // backup's size but not all its bytes.
    m_carryOnAsked = true;
    restore(target, m_lastExact, true);
}

namespace
{

// Written in full and nothing else wrong, only the database check found
// rows pointing at files that are not on the drive. Mirrors
// TransferResultFrame.libraryIssueOnly, which decides the report's colours
// and the overlay's "Ignore" from the result map.
// Exact carried on after a pull: what it kept, named, the list kept short.
QString namedList(const std::vector<std::string> &kept)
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
    return list;
}

QString keptAddedAfterStopSentence(const std::vector<std::string> &kept)
{
    // The earlier run listed what was there before it wrote anything:
    // what it did not list was put on the stick after that, which is all
    // that is known.
    return (kept.size() == 1
                ? QStringLiteral("Kept 1 file not in the backup: %1. It was not on the USB Stick when the restore began.")
                : QStringLiteral("Kept %1 files not in the backup: %2. They were not on the USB Stick when the restore began.")
                      .arg(kept.size()))
        .arg(namedList(kept));
}

QString keptChangedAfterStopSentence(const std::vector<std::string> &kept)
{
    return (kept.size() == 1
                ? QStringLiteral("Kept 1 file not in the backup because it changed after the restore stopped: %1. "
                                 "Remove it by hand if it should go.")
                : QStringLiteral("Kept %1 files not in the backup because they changed after the restore stopped: %2. "
                                 "Remove them by hand if they should go.")
                      .arg(kept.size()))
        .arg(namedList(kept));
}

QString keptWithChangedDatabaseSentence(const std::vector<std::string> &kept)
{
    return (kept.size() == 1
                ? QStringLiteral("Kept 1 file not in the backup because a file of the same database changed after the "
                                 "restore stopped, and a database is kept with its log: %1. Remove it by hand if "
                                 "it should go.")
                : QStringLiteral("Kept %1 files not in the backup because a file of the same database changed after "
                                 "the restore stopped, and a database is kept with its log: %2. Remove them by hand "
                                 "if they should go.")
                      .arg(kept.size()))
        .arg(namedList(kept));
}

bool libraryIssueOnly(const RestoreSummary &s)
{
    return s.rejected.empty() && s.writeErrors.empty() && s.partial.empty() && s.warnings.empty()
           && s.missingTrackPaths.has_value() && !s.missingTrackPaths->empty();
}

}  // namespace

void RestoreStickBackupController::onRestoreFinished()
{
    QString thrown;
    std::shared_ptr<RestoreResult> result = takeResult(m_restoreWatcher, &thrown);
    // A restore replaces the catalogs wholesale, so nothing that read them
    // before may be trusted afterwards.
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(m_restoreTarget.toStdString());
    // A refusal (DJ software running) came before anything was written.
    if (thrown.isEmpty() && result && !result->refusal.isEmpty()) {
        m_writeHold.releaseNothingWritten();
    } else {
        m_writeHold.release(thrown.isEmpty() && result && result->summary.status == RestoreSummary::Status::Restored);
    }
    m_archiveRead.reset();
    m_restoring = false;
    m_keepAlive.stop();
    {
        // #232: a restore that ended because a stick went waits for it
        // and then offers Carry On; one that ended for a reason of its own
        // (done, stopped, refused, thrown) waits for nothing. The drive
        // gone is usually heard only after the run said so, so a late
        // pull counts when how it failed fits one: the target gone, a
        // read of the backup failed (its drive went), or a write onto a
        // target whose mount still answers failed.
        const bool usable = thrown.isEmpty() && result && result->refusal.isEmpty();
        const RestoreSummary::Status status = usable ? result->summary.status : RestoreSummary::Status::Failed;
        const bool driveRemoved = usable && result->summary.driveRemoved;
        const bool lateCounts =
            driveRemoved || (usable && (result->summary.archiveReadFailed || result->summary.targetWriteFailed));
        const bool pulled = m_rerun.pulledWhileRunning();
        m_targetLeftPartly = !usable || !result->summary.stickUntouched || result->summary.stillPartlyRestored;
        const bool ownEnd = !usable || status == RestoreSummary::Status::Restored
                            || status == RestoreSummary::Status::Cancelled || !(lateCounts || pulled);
        if (usable) {
            if (!result->summary.libraryStamps.empty()) {
                m_lastStamps = result->summary.libraryStamps;
            }
            if (!m_runIsCarryOn && result->summary.extrasFound) {
                m_extrasAtStop = result->summary.extrasFound;
                m_extraStampsAtStop = result->summary.extraStamps;
            }
        }
        m_rerun.end(false, lateCounts, ownEnd);
        // A refusal came before anything was written; a throw may have
        // come after.
        const bool refused = thrown.isEmpty() && result && !result->refusal.isEmpty();
        // A Carry On refused before its first write (DJ software running,
        // the backup locked, no room) leaves the stick as partly restored
        // as before: the offer stays, with the stick still there, so the
        // user can press Carry On again (#232). One the user stopped
        // offers nothing, as a first run stopped does.
        const bool untouchedNotStopped =
            usable && result->summary.stickUntouched && status != RestoreSummary::Status::Cancelled;
        if (m_runIsCarryOn && (refused || untouchedNotStopped) && !driveRemoved && !pulled) {
            m_rerun.returnCarryOn();
        }
        if (refused) {
            settleRestoreRecord({RecordEnding::Kind::NothingWritten, 0});
        } else if (usable) {
            settleRestoreRecord(recordEndingFor(result->summary));
        } else {
            settleRestoreRecord({RecordEnding::Kind::Stopped, 0});
        }
    }
    if (!thrown.isEmpty()) {
        setErrorMessage(thrown);
        emit actionFeedback(thrown, true, QString());
    }
    emit busyChanged();
    if (!result) {
        if (!thrown.isEmpty()) {
            emit outcome(QStringLiteral("failed"), thrown, 0);
        }
        return;
    }
    if (!result->refusal.isEmpty()) {
        setErrorMessage(result->refusal);
        emit actionFeedback(result->refusal, true, QString());
        emit outcome(QStringLiteral("failed"), result->refusal, 0);
        return;
    }
    if (result->summary.extrasNotConfirmed > 0) {
        // Files came onto the drive after the number was shown. Nothing was
        // written: the drive is looked at again, and then the page asks again
        // with the new number (confirmAgain()).
        m_confirmAgainFor = m_restoreTarget;
        m_analyzedTargetRoot = m_restoreTarget;
        m_analyzedTargetIdentifier = m_restoreConfirmed.identifier;
        m_analyzedTarget = m_restoreConfirmed.target;
        m_keepFirstConfirmed = true;
        emit outcome(QStringLiteral("failed"),
                     // Which stick is there now is not known before the new count.
                     QStringLiteral("Nothing was restored: what is on the drive is not what was counted when you "
                                    "confirmed. Open Restore a Stick Backup and check which stick is there and the "
                                    "new number."),
                     0);
        analyze(m_restoreTarget);
        return;
    }
    applySummary(result->summary);
    // A stick Seabass cannot tell again later gets no record: said where
    // the restore did not end complete (#232).
    const RecordEnding::Kind ending = recordEndingFor(result->summary).kind;
    if (ending != RecordEnding::Kind::Complete && ending != RecordEnding::Kind::NothingWritten && !m_recordNoted) {
        const QString sentence =
            m_lastTargetIdentity.isEmpty()
                ? tr(" Seabass cannot recognise this USB Stick again later, so it will not remind you that "
                     "it is only partly restored.")
                : tr(" Seabass could not note on this computer that the restore did not finish, so it "
                     "will not remind you that the USB Stick is only partly restored.");
        if (!m_errorMessage.isEmpty()) {
            setErrorMessage(m_errorMessage + sentence);
        } else if (!m_statusMessage.isEmpty()) {
            setStatusMessage(m_statusMessage + sentence);
        }
    }
}

void RestoreStickBackupController::noteRestoreBegins(const QString &targetRoot, bool carryOnRun)
{
    m_recordBefore.reset();
    m_recordNoted = false;
    if (m_lastTargetIdentity.isEmpty()) {
        return;
    }
    const auto before = m_unfinished.find(m_lastTargetIdentity);
    if (before.lookup == UnfinishedRestoreStore::Lookup::Found) {
        m_recordBefore = before.restore;
    }
    UnfinishedRestore record;
    if (carryOnRun && m_recordBefore) {
        // The same restore going on: it began when it first began.
        record = *m_recordBefore;
    } else {
        const QFileInfo archive(m_archivePath);
        record.strongId = m_lastTargetIdentity;
        record.archivePath = archive.absoluteFilePath();
        record.archiveSize = archive.size();
        record.archiveModifiedMs = archive.lastModified().toMSecsSinceEpoch();
        record.backupName = archive.completeBaseName();
        record.exact = m_lastExact;
        record.startedUtc = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    }
    const QString label = QStorageInfo(targetRoot).name();
    record.stickLabel = label.isEmpty() ? QDir(targetRoot).dirName() : label;
    record.stoppedUtc.clear();
    m_recordNoted = m_unfinished.put(record);
    if (!m_recordNoted) {
        qWarning().noquote() << "Could not note the restore onto" << targetRoot << "in" << m_unfinished.path();
    }
    ++m_unfinishedRevision;
    emit unfinishedRestoresChanged();
}

RestoreStickBackupController::RecordEnding
RestoreStickBackupController::recordEndingFor(const RestoreSummary &s)
{
    if (s.stickUntouched) {
        return {RecordEnding::Kind::NothingWritten, 0};
    }
    switch (s.status) {
    case RestoreSummary::Status::Restored:
        return {RecordEnding::Kind::Complete, 0};
    case RestoreSummary::Status::RestoredWithProblems:
        if (application::everyFileIsThere(s)) {
            return {RecordEnding::Kind::Complete, 0};
        }
        // Of a flush that failed nobody knows how many files it lost.
        return {RecordEnding::Kind::EndedWithProblems,
                s.flushFailed || s.flushFailedEarlier ? 0 : static_cast<qint64>(s.writeErrors.size() + s.databasesNotConfirmed)};
    case RestoreSummary::Status::Cancelled:
    case RestoreSummary::Status::Failed:
        break;
    }
    return {RecordEnding::Kind::Stopped, 0};
}

QString RestoreStickBackupController::waitingText() const
{
    const QString gone = m_rerun.waitingFor();
    if (gone.isEmpty()) {
        return {};
    }
    const QString target = QDir::toNativeSeparators(m_restoreTarget);
    if (gone == m_restoreTarget) {
        return m_targetLeftPartly
            ? QStringLiteral("The USB Stick is only partly restored. Plug it back in: Seabass checks it and then offers "
                             "Carry On, which restores the rest.")
            : QStringLiteral("The USB Stick was pulled out before anything was written to it. Plug it back in: Seabass "
                             "checks it and then offers Carry On, which restores it.");
    }
    const QString backupStick = QStringLiteral("The USB Stick holding the backup, %1, was pulled out. ")
                                    .arg(QDir::toNativeSeparators(gone));
    return backupStick
           + (m_targetLeftPartly
                  ? QStringLiteral("%1 is only partly restored. Plug the backup's stick back in: Seabass checks it and "
                                   "then offers Carry On, which restores the rest.")
                  : QStringLiteral("Nothing was written to %1. Plug the backup's stick back in: Seabass checks it and "
                                   "then offers Carry On, which restores it."))
                 .arg(target);
}

void RestoreStickBackupController::settleRestoreRecord(RecordEnding ending)
{
    if (m_lastTargetIdentity.isEmpty()) {
        return;
    }
    if (ending.kind == RecordEnding::Kind::Complete) {
        m_unfinished.remove(m_lastTargetIdentity);
    } else if (ending.kind == RecordEnding::Kind::NothingWritten) {
        if (m_recordBefore) {
            m_unfinished.put(*m_recordBefore);
        } else {
            m_unfinished.remove(m_lastTargetIdentity);
        }
    } else {
        const QString now = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        const auto noted = ending.kind == RecordEnding::Kind::EndedWithProblems ? m_unfinished.find(m_lastTargetIdentity)
                                                                                : UnfinishedRestoreStore::Result{};
        if (noted.lookup == UnfinishedRestoreStore::Lookup::Found) {
            UnfinishedRestore record = noted.restore;
            record.stoppedUtc = now;
            record.endedWithProblems = true;
            record.filesMissed = ending.filesMissed;
            m_unfinished.put(record);
        } else {
            m_unfinished.markStopped(m_lastTargetIdentity, now);
        }
    }
    ++m_unfinishedRevision;
    emit unfinishedRestoresChanged();
}

QVariantMap RestoreStickBackupController::unfinishedRestoreFor(const QString &targetRoot) const
{
    const QString id = EditSessionRegistry::instance()->strongStickIdentityAt(targetRoot);
    if (id.isEmpty()) {
        return {};
    }
    const auto found = m_unfinished.find(id);
    if (found.lookup == UnfinishedRestoreStore::Lookup::Unknown) {
        return {{QStringLiteral("unknown"), true}};
    }
    if (found.lookup == UnfinishedRestoreStore::Lookup::None) {
        return {};
    }
    const UnfinishedRestore &r = found.restore;
    const QFileInfo archive(r.archivePath);
    const auto flush = FailedFlushStore().find(FailedFlushStore::keyFor(id, targetRoot));
    return {{QStringLiteral("found"), true},
            {QStringLiteral("notAllTaken"), flush && !flush->unplugged},
            {QStringLiteral("backupName"), r.backupName},
            {QStringLiteral("archivePath"), r.archivePath},
            {QStringLiteral("archiveFound"), archive.exists()},
            {QStringLiteral("archiveChanged"),
             archive.exists()
                 && (archive.size() != r.archiveSize || archive.lastModified().toMSecsSinceEpoch() != r.archiveModifiedMs)},
            {QStringLiteral("exact"), r.exact},
            {QStringLiteral("stickLabel"), r.stickLabel},
            {QStringLiteral("startedUtc"), r.startedUtc},
            {QStringLiteral("stoppedUtc"), r.stoppedUtc},
            {QStringLiteral("endedWithProblems"), r.endedWithProblems},
            {QStringLiteral("filesMissed"), r.filesMissed}};
}

void RestoreStickBackupController::leaveStickAsItIs(const QString &targetRoot)
{
    const QString id = EditSessionRegistry::instance()->strongStickIdentityAt(targetRoot);
    if (id.isEmpty() || busy()) {
        return;
    }
    m_unfinished.remove(id);
    ++m_unfinishedRevision;
    emit unfinishedRestoresChanged();
}

namespace {
// #232: a restore that could not put every file back leaves the stick
// only partly restored; said with what to do next. Empty when every file
// got there (the problems were of another kind).
QString unfinishedSentence(const RestoreSummary &s)
{
    if (const std::string advice = application::failedFlushSentence(s); !advice.empty()) {
        return QLatin1Char(' ') + QString::fromStdString(advice);
    }
    const std::size_t missed = s.writeErrors.size();
    if (missed == 0 && !s.archiveReadFailed) {
        return {};
    }
    const QString files = missed == 0   ? QStringLiteral("Some files")
                          : missed == 1 ? QStringLiteral("1 file")
                                        : QStringLiteral("%1 files").arg(missed);
    if (s.archiveReadFailed) {
        return QStringLiteral(" %1 could not be read from the backup, so the USB Stick is only partly restored. "
                              "Plug in the drive with the backup and the USB Stick, and restore again.")
            .arg(files);
    }
    return QStringLiteral(" %1 could not be written, so the USB Stick is only partly restored. "
                          "Restoring again may finish it.")
        .arg(files);
}
}  // namespace

void RestoreStickBackupController::applySummary(const RestoreSummary &s)
{
    QVariantMap map;
    map["filesWritten"] = static_cast<qlonglong>(s.filesWritten);
    map["filesUnchanged"] = static_cast<qlonglong>(s.filesUnchanged);
    map["filesRepaired"] = static_cast<qlonglong>(s.filesRepaired);
    map["filesUnreadable"] = static_cast<qlonglong>(s.filesUnreadable);
    map["filesHeldBack"] = static_cast<qlonglong>(s.filesHeldBack);
    map["directoriesCreated"] = static_cast<qlonglong>(s.directoriesCreated);
    map["extrasRemoved"] = static_cast<qlonglong>(s.extrasRemoved);
    map["keptAddedAfterStop"] = toVariantList(s.keptAddedAfterStop);
    map["keptChangedAfterStop"] = toVariantList(s.keptChangedAfterStop);
    map["keptWithChangedDatabase"] = toVariantList(s.keptWithChangedDatabase);
    // The overlay's heading: "finished" only over a stick that holds the
    // whole backup now; one stopped or missing files is not (delta NIT).
    const bool stopped = s.status == RestoreSummary::Status::Cancelled || s.status == RestoreSummary::Status::Failed;
    map["leftPartly"] = !unfinishedSentence(s).isEmpty() || (stopped && (!s.stickUntouched || s.stillPartlyRestored));
    map["bytesWritten"] = static_cast<qlonglong>(s.bytesWritten);
    QVariantList rejected;
    for (const auto &[name, reason] : s.rejected) {
        rejected.push_back(QString::fromStdString(name + ": " + reason));
    }
    map["rejected"] = rejected;
    map["writeErrors"] = toVariantList(s.writeErrors);
    map["warnings"] = toVariantList(s.warnings);
    // Files the backup only holds part of, because it was taken off a
    // stick that had already failed. Said as a sentence per file rather
    // than as a count, because "which of my tracks is short" is the
    // question, and a number cannot answer it.
    QVariantList partial;
    for (const auto &entry : s.partial) {
        const QString what = QStringLiteral("%1: the backup holds %2 of %3")
                                 .arg(QString::fromStdString(entry.path))
                                 .arg(humanBytes(entry.bytesAvailable))
                                 .arg(humanBytes(entry.originalSize));
        partial.push_back(entry.written ? what + QStringLiteral(" (put back; the rest was never readable)")
                                        : what + QStringLiteral(" (left alone: the copy already here is whole)"));
    }
    map["partial"] = partial;
    map["missingTracks"] = s.missingTrackPaths ? toVariantList(*s.missingTrackPaths) : QVariantList{};
    map["databaseChecked"] = s.missingTrackPaths.has_value();
    map["coverLinks"] = QString::fromStdString(application::coverLinksSentence(s));
    m_result = map;
    emit resultChanged();

    // Said after the counts: files that only looked up to date, and the
    // covers on a restore that got as far as those.
    QString notesAfter;
    for (const std::string &sentence : {application::libraryKeptSentence(s), application::repairedSentence(s), application::spellingSentence(s), application::coverLinksSentence(s)}) {
        if (!sentence.empty()) {
            notesAfter += QLatin1Char(' ') + QString::fromStdString(sentence);
        }
    }
    if (!s.keptAddedAfterStop.empty()) {
        notesAfter += QLatin1Char(' ') + keptAddedAfterStopSentence(s.keptAddedAfterStop);
    }
    if (!s.keptChangedAfterStop.empty()) {
        notesAfter += QLatin1Char(' ') + keptChangedAfterStopSentence(s.keptChangedAfterStop);
    }
    if (!s.keptWithChangedDatabase.empty()) {
        notesAfter += QLatin1Char(' ') + keptWithChangedDatabaseSentence(s.keptWithChangedDatabase);
    }
    switch (s.status) {
    case RestoreSummary::Status::Restored:
        // "Already up to date" is only said about files that are. A
        // member held back because its database set could not be
        // restored whole is not up to date -- it is the backup's copy
        // withheld -- and counting it here told the user the opposite of
        // the warning printed beside it.
        {
            // "1 file", not "1 files": this line is now said as a toast.
            const QString written = s.filesWritten == 1 ? QStringLiteral("Restored 1 file")
                                                        : QStringLiteral("Restored %1 files").arg(s.filesWritten);
            setStatusMessage((s.filesHeldBack == 0
                                  ? QStringLiteral("%1 (%2 already up to date).").arg(written).arg(s.filesUnchanged)
                                  : QStringLiteral("%1 (%2 already up to date, %3 held back).")
                                        .arg(written)
                                        .arg(s.filesUnchanged)
                                        .arg(s.filesHeldBack))
                             + notesAfter);
        }
        emit actionFeedback(m_statusMessage, false, QString());
        break;
    case RestoreSummary::Status::RestoredWithProblems:
        if (libraryIssueOnly(s)) {
            // Every file the backup holds is on the drive as it was backed
            // up; the only finding is the database check's, about rows the
            // library already had when the backup was taken. That is not a
            // failed restore, so no "That did not work" and no warning
            // colour: the headline reads as the success it was (#305), and
            // the report on the overlay carries the findings behind one
            // quiet "Show details" line.
            // The bracket only when something was already up to date: "(0
            // already up to date)" is a count of nothing.
            setStatusMessage(QStringLiteral("Backup restored. %1%2.")
                                 .arg(s.filesWritten == 1 ? QStringLiteral("1 file written")
                                                          : QStringLiteral("%1 files written").arg(s.filesWritten),
                                      s.filesUnchanged == 0 ? QString()
                                                            : QStringLiteral(" (%1 already up to date)").arg(s.filesUnchanged))
                             + notesAfter);
            break;
        }
        if (!s.partial.empty()) {
            // Named ahead of the general wording: a restore that put back
            // truncated files is a different thing from one that hit a
            // checksum, and the person is about to play these tracks.
            // No "see the report below": the report is on the overlay the
            // restore runs in (TransferOverlay), right under this line.
            setStatusMessage(QStringLiteral("Restored %1 files. %2 of them could only be read in part off the "
                                            "damaged stick.")
                                 .arg(s.filesWritten)
                                 .arg(s.partial.size())
                             + notesAfter);
        } else {
            setStatusMessage(QStringLiteral("Restored %1 files, but with problems.").arg(s.filesWritten)
                             + unfinishedSentence(s) + notesAfter);
        }
        emit actionFeedback(m_statusMessage, true, QString());
        break;
    case RestoreSummary::Status::Cancelled:
        setStatusMessage(QString::fromStdString(s.message));
        break;
    case RestoreSummary::Status::Failed:
        setErrorMessage(QString::fromStdString(s.message));
        // A pulled stick is something that happened to the restore, not
        // something it did wrong, and the message says how to go on: the
        // popup names it rather than calling it "That did not work".
        emit actionFeedback(m_errorMessage, true,
                            s.driveRemoved ? QStringLiteral("The drive was removed") : QString());
        break;
    }

    // Anything that wrote a byte counts, including a cancelled run: a
    // stick left half restored is exactly the state Home must not keep
    // describing with its old numbers.
    if (s.status != RestoreSummary::Status::Failed || s.filesWritten > 0) {
        emit stickContentsChanged(m_restoreTarget);
    }

    switch (s.status) {
    // "As it was" and "complete" only when known (#342): the stick is
    // untouched only when the run stopped comparing, and the files
    // restored are complete only after a final flush that came back.
    case RestoreSummary::Status::Cancelled:
        emit outcome(s.stickUntouched && s.stillPartlyRestored ? QStringLiteral("cancelledStillPartly")
                     : s.stickUntouched                        ? QStringLiteral("cancelledUntouched")
                     : !s.writeErrors.empty() ? QStringLiteral("cancelledUnflushed")
                                              : QStringLiteral("cancelled"),
                     m_statusMessage, 0);
        break;
    case RestoreSummary::Status::Failed:
        emit outcome(!s.driveRemoved          ? QStringLiteral("failed")
                     : s.stickUntouched && s.stillPartlyRestored ? QStringLiteral("removedStillPartly")
                     : s.stickUntouched                          ? QStringLiteral("removedUnchanged")
                                        : QStringLiteral("removed"),
                     m_errorMessage, 0);
        break;
    case RestoreSummary::Status::RestoredWithProblems:
        emit outcome(QStringLiteral("problems"), m_statusMessage, 0);
        break;
    default:
        emit outcome(QStringLiteral("done"), m_statusMessage, 0);
        break;
    }
}

void RestoreStickBackupController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    if (!m_silentTarget.isEmpty()) {
        m_silentTarget.clear();
        emit canTryAgainChanged();
    }
    emit errorMessageChanged();
}

void RestoreStickBackupController::setStatusMessage(const QString &message)
{
    if (m_statusMessage == message) {
        return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
}

}  // namespace seabass::gui
