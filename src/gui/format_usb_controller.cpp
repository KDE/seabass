// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "format_usb_controller.hpp"

#include "gui/drive_walk.hpp"
#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/sleep_inhibitor.hpp"

#include <QHash>
#include <QStringList>
#include <QtConcurrent/QtConcurrentRun>

#include <utility>

#include "application/bounded_locator.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/format_usb_stick.hpp"
#include "domain/usb_filesystem.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/failed_flushes.hpp"
#include "gui/edit/unfinished_restores.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/media/media_factory.hpp"

namespace seabass::gui
{

using application::DetectedStick;
using application::NullProgressReporter;
using application::RemovableMediaLocator;
using application::RemovableMediaMounter;
using application::UsbFormatter;
using domain::UsbFilesystem;

namespace
{

QString filesystemToString(UsbFilesystem fs)
{
    return fs == UsbFilesystem::Fat32 ? QStringLiteral("fat32") : QStringLiteral("exfat");
}

UsbFilesystem filesystemFromString(const QString &s)
{
    return s == QStringLiteral("fat32") ? UsbFilesystem::Fat32 : UsbFilesystem::ExFat;
}

QVariantMap diskToVariant(const DetectedStick &disk)
{
    QVariantMap map;
    map["label"] = QString::fromStdString(disk.label);
    // What the page offers as the new volume label. Stays the first
    // partition's when others are folded in (see mergePartitionInto):
    // "label" then joins them all, which no filesystem takes as a name.
    map["volumeLabel"] = QString::fromStdString(disk.label);
    map["wholeDiskPath"] = QString::fromStdString(disk.wholeDiskPath);
    map["devicePath"] = QString::fromStdString(disk.devicePath);
    map["capacityBytes"] = static_cast<qlonglong>(disk.capacityBytes);
    map["mounted"] = disk.mounted;
    map["hasNoFilesystem"] = disk.hasNoFilesystem;
    // Not reported as removable media: the page asks the user to confirm
    // it is a drive they use as a stick before formatting it.
    map["reportedFixed"] = disk.reportedFixed;
    map["hasDjLibrary"] = disk.rekordboxPath.has_value() || disk.enginePath.has_value();
    // The library another instance may be editing right now (see
    // format()); empty for an unlabelled or blank drive.
    map["libraryId"] = QString::fromStdString(disk.identity.libraryId());
    QVariantList rootEntries;
    for (const auto &entry : disk.rootEntries) {
        rootEntries.push_back(QString::fromStdString(entry));
    }
    map["rootEntries"] = rootEntries;
    map["rootUnlisted"] = disk.rootUnlisted;
    map["silent"] = disk.silent;
    // Where its partitions are mounted: a format is refused while a
    // backup or a restore has one of them (#402).
    map["mountPoints"] = disk.mountPoint.empty() ? QStringList()
                                                 : QStringList{QString::fromStdString(disk.mountPoint)};
    return map;
}

// Another partition of a disk already listed: the page shows the disk once,
// and the warning about what a format erases has to hold for every
// partition, so a mounted partition, a DJ library or any root entry of
// any of them shows. Capacity stays the first entry's: every locator
// reports the whole disk's size for each of its partitions.
void mergePartitionInto(QVariant &entry, const DetectedStick &partition)
{
    QVariantMap map = entry.toMap();
    const QString label = QString::fromStdString(partition.label);
    QStringList labels = map["label"].toString().split(QStringLiteral(", "), Qt::SkipEmptyParts);
    if (!label.isEmpty() && !labels.contains(label)) {
        labels.push_back(label);
    }
    map["label"] = labels.join(QStringLiteral(", "));
    map["mounted"] = map["mounted"].toBool() || partition.mounted;
    map["hasNoFilesystem"] = false;
    map["reportedFixed"] = map["reportedFixed"].toBool() || partition.reportedFixed;
    map["hasDjLibrary"] = map["hasDjLibrary"].toBool() || partition.rekordboxPath.has_value()
        || partition.enginePath.has_value();
    QVariantList rootEntries = map["rootEntries"].toList();
    for (const auto &name : partition.rootEntries) {
        rootEntries.push_back(QString::fromStdString(name));
    }
    map["rootEntries"] = rootEntries;
    map["rootUnlisted"] = map["rootUnlisted"].toBool() || partition.rootUnlisted;
    map["silent"] = map["silent"].toBool() || partition.silent;
    QStringList mountPoints = map["mountPoints"].toStringList();
    if (!partition.mountPoint.empty()) {
        mountPoints.push_back(QString::fromStdString(partition.mountPoint));
    }
    map["mountPoints"] = mountPoints;
    entry = map;
}

// Runs entirely on a background thread (see FormatUsbController::format())
// -- no access to the controller itself. Owns its own locator/mounter/
// formatter instances rather than sharing the app-wide MediaController's,
// same as every other write controller in this codebase constructs its
// own use case dependencies per task.
FormatUsbTaskResult runFormatTask(QString wholeDiskPath, application::StickIdentity chosen, QString filesystem,
                                    QString volumeLabel, std::shared_ptr<QtProgressReporter> reporter,
                                    application::CancellationToken pageGone)
{
    FormatUsbTaskResult result;
    QString refusal = refuseIfDjSoftwareRunning();
    if (!refusal.isEmpty()) {
        result.errorMessage = refusal;
        return result;
    }
    try {
        application::BoundedLocator locator(infrastructure::media::createRemovableMediaLocator(), pageGone);
        auto mounter = infrastructure::media::createRemovableMediaMounter();
        auto formatter = infrastructure::media::createUsbFormatter();
        application::FormatUsbStick useCase(locator, *mounter, *formatter);

        std::string errorMessage;
        bool ok = false;
        try {
            ok = useCase.execute(wholeDiskPath.toStdString(), chosen, filesystemFromString(filesystem),
                                 volumeLabel.toStdString(), errorMessage, *reporter);
        } catch (const std::exception &e) {
            // A throw once the formatter had begun is as half formatted as a
            // failure it reported (#232).
            result.errorMessage = QString::fromStdString(e.what());
            result.formatState = useCase.formatState();
            return result;
        }
        if (!ok) {
            result.errorMessage = QString::fromStdString(errorMessage);
            result.formatState = useCase.formatState();
            result.driveGone = useCase.driveGone();
        }
    } catch (const std::exception &e) {
        result.errorMessage = QString::fromStdString(e.what());
    }
    return result;
}

std::function<FormatUsbTaskResult()> &formatTaskOverride()
{
    static std::function<FormatUsbTaskResult()> task;
    return task;
}

}  // namespace

void FormatUsbController::setFormatTaskForTesting(std::function<FormatUsbTaskResult()> task)
{
    formatTaskOverride() = std::move(task);
}

FormatUsbController::FormatUsbController(QObject *parent) : QObject(parent)
{
    connect(&m_watcher, &QFutureWatcher<FormatUsbTaskResult>::finished, this,
            &FormatUsbController::onFormatFinished);

    auto formatter = infrastructure::media::createUsbFormatter();
    if (auto cap = formatter->maxSizeFor(UsbFilesystem::Fat32)) {
        m_fat32MaxBytes = static_cast<qlonglong>(*cap);
    }

    refresh();

    // Without this, a stick pulled (or inserted) while this page is open
    // never disappears (or appears) from "1. Choose a drive" until the
    // page is closed and reopened -- confirmed as a real report, not
    // hypothetical: unplugging an unrelated backup stick mid-session left
    // it sitting in the list as if still present. Same
    // debounce-timer-then-refresh pattern as MediaController's own
    // hotplug handling (a burst of udev events for one physical
    // plug/unplug should still trigger exactly one re-scan, not one per
    // event).
    m_debounceTimer.setSingleShot(true);
    m_debounceTimer.setInterval(500);
    connect(&m_debounceTimer, &QTimer::timeout, this, &FormatUsbController::refresh);

    m_monitor = infrastructure::media::createRemovableMediaMonitor();
    m_monitor->start([this]() {
        QMetaObject::invokeMethod(this, [this]() { m_debounceTimer.start(); }, Qt::QueuedConnection);
    });
}

FormatUsbController::~FormatUsbController()
{
    if (m_monitor) {
        m_monitor->stop();
    }
    // Waits for a format still running, because m_writeHold is a member
    // and is released the moment this body returns. Leaving the page
    // mid-format used to drop the edit lock while the partition was
    // still being rewritten, so something else in the app could start
    // writing to the drive being formatted.
    //
    // Only awaited, not cancelled. Every sibling controller
    // (StickBackup, CloneStick) cancels first and then awaits, and here
    // the token stops nothing but a look at a drive that does not answer
    // (#637), on purpose: a partition rewrite
    // interrupted halfway is the thing a format exists to avoid
    // producing. So the wait is the whole of it, and it is the reason
    // closing this page during a format does not return instantly.
    //
    // awaitQuietly() rather than waitForFinished(): the latter rethrows
    // a stored exception, and a destructor is noexcept.
    m_pageGone.cancel();
    awaitQuietly(m_watcher);
}

void FormatUsbController::refresh()
{
    // A refresh landing mid-format (the monitor's own callback can fire
    // for changes the format operation itself causes, e.g. the target
    // unmounting) would otherwise race runFormatTask()'s own use of the
    // locator/mounter on a background thread -- safe to just skip it,
    // onFormatFinished() already calls refresh() again once the format
    // itself completes.
    if (m_busy) {
        return;
    }
    // The drives are asked on a thread of their own (#285): one that does not answer holds the walk up, and
    // the window must not wait with it (LatestAnswer: asks made while one is out give one more run, and one
    // that hangs does not stop the next).
    m_disksAsk.ask([]() { return walkDrives(); });
}

void FormatUsbController::onDisks(std::vector<application::DetectedStick> &&found)
{
    // A format began while the drives were asked: it has the drives to itself, and asks again when it is
    // done (onFormatFinished()).
    if (m_busy) {
        return;
    }
    applyDisks(found);
    clearListError();
    if (m_listing) {
        m_listing = false;
        emit listingChanged();
    }
}

// A listing that worked takes its own error away, and no other (a format's, a mount's).
void FormatUsbController::clearListError()
{
    if (!m_listError.isEmpty() && m_errorMessage == m_listError) {
        setErrorMessage({});
    }
    m_listError.clear();
}

// The walk of the drives threw: the page stops saying it is looking, and says what happened and what to do.
// Its monitor asks again with the next plug-in or pull.
void FormatUsbController::onDisksFailed(const QString &why)
{
    // A format began while the drives were asked: it has them to itself, and asks again when it is done.
    if (m_busy) {
        return;
    }
    if (m_listing) {
        m_listing = false;
        emit listingChanged();
    }
    // Any other message of the page stays: this one replaces nothing but its own or an empty one.
    if (!m_errorMessage.isEmpty() && m_errorMessage != m_listError) {
        return;
    }
    m_listError = QStringLiteral("The drives could not be listed (%1). Plug the drive in again, or open this page again.")
                      .arg(why);
    setErrorMessage(m_listError);
}

void FormatUsbController::applyDisks(const std::vector<application::DetectedStick> &found)
{
    QVariantList disks;
    // Kept beside the list the page shows, not derived from it: format()
    // hands the use case who this drive was when it was listed, and the
    // use case refuses if someone else is in that port by then. A
    // QVariantMap of identity fields would be the same thing spelled so
    // that QML could edit it.
    m_identities.clear();
    bool chosenStillThere = false;
    QHash<QString, int> rowOfDisk;
    for (const auto &disk : found) {
        // Formatting works on a whole disk. A drive listed without one (an
        // external drive off the USB bus, taken for its library; a card in
        // a built-in reader) is not offered: the format could only fail.
        if (disk.wholeDiskPath.empty()) {
            continue;
        }
        const QString path = QString::fromStdString(disk.wholeDiskPath);
        // One disk is listed once per partition, and they share a
        // wholeDiskPath. A format takes the whole disk, so the page lists
        // it once: the first partition's entry stands for the disk (which
        // of them the identity comes from does not matter to the use case,
        // it compares against every entry for the disk, but overwriting
        // per partition would make this map say something different on
        // each refresh), and the others are folded into it.
        const auto seen = rowOfDisk.constFind(path);
        if (seen == rowOfDisk.constEnd()) {
            m_identities[path] = disk.identity;
            rowOfDisk.insert(path, static_cast<int>(disks.size()));
            disks.push_back(diskToVariant(disk));
        } else {
            mergePartitionInto(disks[seen.value()], disk);
        }
        if (!m_chosenPath.isEmpty() && path == m_chosenPath
            && application::FormatUsbStick::sameDrive(m_chosenIdentity, disk.identity, disk.capacityBytes)) {
            chosenStillThere = true;
        }
    }
    setDisks(std::move(disks));

    // A replug lands the new stick on the same device node and this
    // refresh runs half a second later, so without this the selection
    // quietly follows the port to whatever is in it now -- which is the
    // whole scenario the format's identity check exists for.
    if (!m_chosenPath.isEmpty() && !chosenStillThere) {
        m_chosenPath.clear();
        m_chosenIdentity = {};
        // Through the error channel on purpose: the page paints
        // statusMessage in the success colour, and "something else is in
        // that port now" is the opposite of a success.
        // A format that just failed for it has said more, and stays.
        if (m_errorMessage.isEmpty() || m_errorMessage != m_formatError) {
            setErrorMessage(QStringLiteral("The drive you picked is no longer there, so nothing is selected."));
        }
        emit chosenDriveWentAway();
    }
}

void FormatUsbController::chooseDrive(const QString &wholeDiskPath)
{
    m_chosenPath = wholeDiskPath;
    m_chosenIdentity = m_identities.value(wholeDiskPath);
}

QString FormatUsbController::recommendedFilesystem(qlonglong capacityBytes) const
{
    return filesystemToString(domain::recommendedUsbFilesystem(static_cast<std::uint64_t>(capacityBytes)));
}

void FormatUsbController::format(const QString &wholeDiskPath, const QString &filesystem, const QString &volumeLabel)
{
    if (m_busy) {
        return;
    }
    // Before the lock and before busy, because a refusal here starts no
    // task and nothing would clear either: the page would keep its
    // spinner, refuse to refresh, hold the library's edit lock and not
    // even let the person leave. Reachable by way of the locked-library
    // dialog, whose retry re-enters this with the path it captured while
    // a hotplug refresh had already dropped the selection.
    //
    // Who the drive was when it was PICKED, not when the list was last
    // rebuilt: see chooseDrive(). A format for a path nobody picked is
    // refused rather than checked against a fresh reading of that port,
    // which would be no check at all.
    if (wholeDiskPath != m_chosenPath) {
        setErrorMessage(QStringLiteral("Pick the drive again before formatting it."));
        return;
    }
    const application::StickIdentity chosen = m_chosenIdentity;

    // Formatting is one udisks/Format-Volume call and cannot be cancelled;
    // what the edit lock adds is the refusal while another instance is
    // editing the library on this very drive.
    QString libraryId;
    QStringList mountPoints;
    for (const QVariant &entry : m_disks) {
        const QVariantMap disk = entry.toMap();
        if (disk.value("wholeDiskPath").toString() == wholeDiskPath) {
            libraryId = disk.value("libraryId").toString();
            mountPoints = disk.value("mountPoints").toStringList();
            break;
        }
    }
    // Not while a backup or a restore has the drive (#402): a blank drive
    // being restored to has no library, so no lock would refuse it.
    for (const QString &mountPoint : mountPoints) {
        const QString why = EditSessionRegistry::instance()->formatRefusal(mountPoint);
        if (!why.isEmpty()) {
            setErrorMessage(why);
            emit actionFeedback(why, true);
            return;
        }
    }
    // Its mount points and the whole disk, so Eject and the other tasks see
    // it also on a blank drive with no library and nothing mounted (#371).
    m_writeHold.setActivity(QStringLiteral("format"), QStringList(mountPoints) << wholeDiskPath);
    if (auto refusal = m_writeHold.acquire({libraryId}, volumeLabel, [this, wholeDiskPath, filesystem, volumeLabel] {
            format(wholeDiskPath, filesystem, volumeLabel);
        })) {
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder, m_writeHold.refusedLibraryId());

        }
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    m_formattingDrive = chosen;
    m_formattingStrongIds.clear();
    for (const QString &mountPoint : mountPoints) {
        const QString strongId = EditSessionRegistry::instance()->strongStickIdentityAt(mountPoint);
        if (!strongId.isEmpty()) {
            m_formattingStrongIds << strongId;
        }
    }
    setBusy(true);

    auto reporter = makeMainThreadShared<QtProgressReporter>();
    // Awake for the whole format: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Formatting a USB stick"));
    auto overridden = formatTaskOverride();
    m_watcher.setFuture(
        QtConcurrent::run([keepAwake, wholeDiskPath, chosen, filesystem, volumeLabel, reporter, overridden,
                           pageGone = m_pageGone]() {
            return overridden ? overridden() : runFormatTask(wholeDiskPath, chosen, filesystem, volumeLabel, reporter, pageGone);
        }));
}

void FormatUsbController::onFormatFinished()
{
    QString thrown;
    FormatUsbTaskResult result = takeResult(m_watcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    m_writeHold.release(result.errorMessage.isEmpty());
    setBusy(false);
    const QStringList formatted = std::exchange(m_formattingStrongIds, {});
    if (result.errorMessage.isEmpty() || result.formatState != application::FormatState::Untouched) {
        EditSessionRegistry::instance()->driveFormatted(m_formattingDrive);
    }
    if (!result.errorMessage.isEmpty() && result.formatState != application::FormatState::Untouched) {
        // Half formatted, or busy and maybe half formatted (#232). Nothing
        // carries on by itself, and the drive is picked again: after a pull
        // it may come back with no label or at another device, and the old
        // list may name what is there now.
        QString said;
        if (result.driveGone) {
            said = QStringLiteral("The USB Stick was disconnected while it was being formatted, so it is left half "
                                  "formatted and may not work until it is formatted again. Plug it in, pick it in "
                                  "the list again and format it again.");
        } else if (result.formatState == application::FormatState::Busy) {
            said = QStringLiteral("The USB Stick was busy, so formatting stopped. If its files are still there, "
                                  "nothing was changed; otherwise it is half formatted, and you can pick it in the "
                                  "list again and format it again.");
        } else {
            said = QStringLiteral("The format did not finish (%1), so the drive is left half formatted and may not "
                                  "work until it is formatted again. Pick it in the list again and format it again.")
                       .arg(result.errorMessage);
        }
        m_chosenPath.clear();
        m_chosenIdentity = {};
        m_identities.clear();
        setDisks({});
        emit chosenDriveWentAway();
        if (!m_listing) {
            m_listing = true;
            emit listingChanged();
        }
        setErrorMessage(said);
        emit actionFeedback(said, true);
        m_disksAsk.dropOlder();
        refresh();
        return;
    }
    if (!result.errorMessage.isEmpty()) {
        m_formatError = result.errorMessage;
        setErrorMessage(result.errorMessage);
        emit actionFeedback(result.errorMessage, true);
        // A drive that came or went during the format was not listed
        // (refresh() waits while busy), and the message may ask to pick the
        // drive again (#630).
        m_disksAsk.dropOlder();
        refresh();
        return;
    }
    // Nothing of the half-restored library is left to finish (#232).
    for (const QString &strongId : formatted) {
        UnfinishedRestoreStore().remove(strongId);
        FailedFlushStore().remove(strongId);
    }
    setStatusMessage(QStringLiteral("Drive formatted successfully."));
    emit actionFeedback(QStringLiteral("Your USB stick has been formatted. All the data that once was on it is now gone, gone, gone with the wind..."), false);
    // The drive legitimately is not who it was a moment ago: a new label
    // and a new filesystem UUID are what a format makes. Dropped here so
    // the refresh below does not report it as the drive having gone away,
    // and so the page's next format has to be picked again on purpose.
    m_chosenPath.clear();
    m_chosenIdentity = {};
    emit chosenDriveWentAway();
    m_disksAsk.dropOlder();
    refresh();
}

void FormatUsbController::setBusy(bool busy)
{
    if (m_busy == busy) {
        return;
    }
    m_busy = busy;
    emit busyChanged();
}

void FormatUsbController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

void FormatUsbController::setStatusMessage(const QString &message)
{
    if (m_statusMessage == message) {
        return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
}

void FormatUsbController::setDisks(QVariantList disks)
{
    m_disks = std::move(disks);
    emit disksChanged();
}

}  // namespace seabass::gui
