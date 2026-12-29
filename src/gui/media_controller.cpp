// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "media_controller.hpp"
#include "gui/product_names.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "library_access.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"

#include "application/path_key.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLockFile>
#include <QSettings>

#include <QDateTime>
#include <QLocale>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <set>
#include <thread>
#include <filesystem>
#include <iterator>
#include <system_error>
#include <utility>

#include "application/mount_unless_mounted.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/use_cases/summarize_engine_update.hpp"
#include "domain/engine_update_planning.hpp"
#include "gui/async_request.hpp"
#include "gui/unsupported_schema.hpp"
#include "infrastructure/local/engine_update_stick_facts.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "application/stick_presence_diff.hpp"
#include "application/use_cases/open_stick_backup.hpp"
#include "gui/seabass_settings.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "gui/local_file_url.hpp"
#include "application/library_file_name.hpp"
#include "infrastructure/media/drive_looks.hpp"
#include "infrastructure/media/filesystem_health.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/media/stick_root_scan.hpp"
#include "gui/drive_walk.hpp"
#include "gui/future_result.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_events.hpp"
#include "application/prefetch_registry.hpp"
#include "gui/qt_path.hpp"
#include "storageprobe/disk_space.hpp"

namespace seabass::gui
{

namespace
{

struct StandInMediaTask
{
    std::mutex mutex;
    std::function<MediaTaskResult(bool, const QString &)> task;
};

StandInMediaTask &standInMediaTask()
{
    // Never destroyed: a task on a worker may outlive main().
    static StandInMediaTask *standIn = new StandInMediaTask();
    return *standIn;
}

// Runs entirely on a background thread (see MediaController::startTask())
// -- no access to the controller itself.
MediaTaskResult runMediaTask(bool mount, QString devicePath)
{
    std::function<MediaTaskResult(bool, const QString &)> standIn;
    {
        std::lock_guard<std::mutex> lock(standInMediaTask().mutex);
        standIn = standInMediaTask().task;
    }
    if (standIn) {
        return standIn(mount, devicePath);
    }
    MediaTaskResult result;
    auto mounter = infrastructure::media::createRemovableMediaMounter();
    std::string error;
    if (mount) {
        // A stick already mounted is not ours: see mountUnlessMounted.
        auto locator = infrastructure::media::createRemovableMediaLocator();
        const auto outcome = application::mountUnlessMounted(*locator, *mounter, devicePath.toStdString());
        result.success = outcome.success;
        result.mountedHere = outcome.mountedHere;
        error = outcome.errorMessage;
    } else {
        // Tried for a few seconds before it is called a failure: see
        // unmountPersistently().
        result.success = application::unmountPersistently(*mounter, devicePath.toStdString(), error);
        if (!result.success) {
            result.heldBy = QString::fromStdString(mounter->lastRefusalHolder());
            result.heldByDjSoftware = mounter->lastRefusalIsLasting();
        }
    }
    if (!result.success) {
        result.errorMessage = QString::fromStdString(error);
    }
    return result;
}

// Unmounts one that Seabass mounted, at the end: once, with nobody left to
// tell of a refusal.
void releaseOwnMount(const QString &devicePath)
{
    // Only what is still mounted: the user may have ejected it meanwhile.
    const auto stick = infrastructure::media::createRemovableMediaLocator()->onDevice(devicePath.toStdString());
    if (!stick || !stick->mounted) {
        return;
    }
    std::function<MediaTaskResult(bool, const QString &)> standIn;
    {
        std::lock_guard<std::mutex> lock(standInMediaTask().mutex);
        standIn = standInMediaTask().task;
    }
    if (standIn) {
        standIn(false, devicePath);
        return;
    }
    std::string error;
    infrastructure::media::createRemovableMediaMounter()->unmount(devicePath.toStdString(), error);
}

// How long an eject waits for the prefetches it stopped.
constexpr std::chrono::milliseconds EjectWaitsForReads{3000};

// An eject stops what Seabass reads there on its own (#371): the catalog
// and count prefetches end and let go of their files, as for a save, and
// none starts meanwhile. One that hangs is waited for only so long; the
// unmount then says who holds the stick. An eject that fails has them run
// again; after one that worked they wait for the stick to come back. A
// stick pulled meanwhile is not waited for: it need not come back.
MediaTaskResult runEject(const std::string &mountPoint, const QString &devicePath)
{
    if (mountPoint.empty()) {
        return runMediaTask(false, devicePath);
    }
    auto &prefetches = application::PrefetchRegistry::instance();
    application::PrefetchRegistry::WaitOptions options;
    options.waitingShownAfter = EjectWaitsForReads;
    options.onWaiting = [enough = options.cancel](const std::string &) mutable { enough.cancel(); };
    options.onStickGone = [enough = options.cancel]() mutable { enough.cancel(); };
    const auto scope = prefetches.beginWrite(mountPoint, options);
    MediaTaskResult result = runMediaTask(false, devicePath);
    if (result.success) {
        prefetches.stickGone(mountPoint);
    }
    return result;
}

}  // namespace

DetectedStickListModel::DetectedStickListModel(QObject *parent) : QAbstractListModel(parent) {}

int DetectedStickListModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(m_sticks.size());
}

QVariant DetectedStickListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_sticks.size()) {
        return {};
    }
    const auto &stick = m_sticks[static_cast<size_t>(index.row())];
    switch (role) {
    case LabelRole:
        return QString::fromStdString(stick.label);
    case MountPointRole:
        return qtPathFromUtf8(stick.mountPoint);
    case DevicePathRole:
        return QString::fromStdString(stick.devicePath);
    case MountedRole:
        return stick.mounted;
    case HasRekordboxRole:
        return stick.rekordboxPath.has_value();
    case HasEngineRole:
        return stick.enginePath.has_value();
    case RekordboxPathRole:
        return stick.rekordboxPath ? qtPathFromUtf8(*stick.rekordboxPath) : QString();
    case EnginePathRole:
        return stick.enginePath ? qtPathFromUtf8(*stick.enginePath) : QString();
    case IsSdCardRole:
        return stick.isSdCard;
    case IsFolderRole:
        return stick.isFolder;
    case IsBrowsedBackupRole:
        return stick.isBrowsedBackup;
    case LibraryAccessDeniedRole:
        return stick.libraryAccessDenied;
    case UnansweredRole:
        return stick.unanswered;
    case TroubleRole: {
        const auto it = m_trouble.find(stick.mountPoint);
        return stick.mounted && it != m_trouble.end() ? it->second : QString();
    }
    case SlowWriteRole: {
        const auto it = m_slowWrite.find(stick.mountPoint);
        return stick.mounted && it != m_slowWrite.end() ? it->second : QVariantMap();
    }
    case LibraryIdRole:
        return QString::fromStdString(stick.identity.libraryId());
    case HardwareSerialRole:
        return QString::fromStdString(stick.identity.hardwareSerial);
    case IdentityStrengthRole:
        return QString::fromLatin1(application::StickIdentity::strengthName(stick.identity.strength()));
    case CapacityBytesRole:
        return QVariant::fromValue(static_cast<qulonglong>(stick.capacityBytes));
    case HasOneLibraryRole:
        // What the stick's last reading found. Not looked up here: this
        // runs on the GUI thread, for every role of a row at every
        // change, and a file test on a stick that stopped answering
        // would hold the window.
        return static_cast<size_t>(index.row()) < m_hasOneLibrary.size()
               && m_hasOneLibrary[static_cast<size_t>(index.row())];
    case SyncNeededRole:
    case EngineUpdateRole: {
        // The request's answer (MediaController::requestEngineUpdate);
        // nothing is read here.
        const auto it = m_engineUpdate.find(stick.mountPoint);
        const bool known = it != m_engineUpdate.end() && stick.mounted && stick.rekordboxPath.has_value()
            && stick.enginePath.has_value();
        if (role == SyncNeededRole) {
            return known && it->second.syncNeeded;
        }
        return known ? it->second.engineUpdate : QString();
    }
    case ReadOnlyRole:
        return static_cast<size_t>(index.row()) < m_readOnly.size()
               && m_readOnly[static_cast<size_t>(index.row())];
    case ReadOnlyKnownRole:
        return static_cast<size_t>(index.row()) < m_readOnlyKnown.size()
               && m_readOnlyKnown[static_cast<size_t>(index.row())];
    case SafeToUnplugRole: {
        if (stick.mounted) {
            return false;
        }
        // A folder library is not a device and nothing can be pulled.
        if (stick.isFolder) {
            return false;
        }
        // Without a device to compare against there is no way to prove no
        // sibling is mounted, and an unproven safety claim is not one
        // worth making: the row falls back to describing its own state.
        if (stick.wholeDiskPath.empty()) {
            return false;
        }
        for (const application::DetectedStick &other : m_sticks) {
            if (other.mounted && other.wholeDiskPath == stick.wholeDiskPath) {
                return false;
            }
        }
        return true;
    }
    case FreeBytesRole:
        return static_cast<size_t>(index.row()) < m_space.size() ? m_space[static_cast<size_t>(index.row())].second : 0;
    case TotalBytesRole:
        return static_cast<size_t>(index.row()) < m_space.size() ? m_space[static_cast<size_t>(index.row())].first : 0;
    default:
        return {};
    }
}

QHash<int, QByteArray> DetectedStickListModel::roleNames() const
{
    return {
        {LabelRole, "label"},
        {CapacityBytesRole, "capacityBytes"},
        {MountPointRole, "mountPoint"},
        {DevicePathRole, "devicePath"},
        {MountedRole, "mounted"},
        {HasRekordboxRole, "hasRekordbox"},
        {HasEngineRole, "hasEngine"},
        {RekordboxPathRole, "rekordboxPath"},
        {EnginePathRole, "enginePath"},
        {IsSdCardRole, "isSdCard"},
        {IsFolderRole, "isFolder"},
        {IsBrowsedBackupRole, "isBrowsedBackup"},
        {LibraryIdRole, "libraryId"},
        {HardwareSerialRole, "hardwareSerial"},
        {IdentityStrengthRole, "identityStrength"},
        {SafeToUnplugRole, "safeToUnplug"},
        {HasOneLibraryRole, "hasOneLibrary"},
        {SyncNeededRole, "syncNeeded"},
        {EngineUpdateRole, "engineUpdate"},
        {LibraryAccessDeniedRole, "libraryAccessDenied"},
        {UnansweredRole, "unanswered"},
        {SlowWriteRole, "slowWrite"},
        {TroubleRole, "trouble"},
        {ReadOnlyRole, "readOnly"},
        {ReadOnlyKnownRole, "readOnlyKnown"},
        {FreeBytesRole, "freeBytes"},
        {TotalBytesRole, "totalBytes"},
    };
}

int DetectedStickListModel::removableCount() const
{
    int count = 0;
    for (const auto &stick : m_sticks) {
        if (!stick.isFolder) {
            count++;
        }
    }
    return count;
}

QVariantMap DetectedStickListModel::get(int row) const
{
    QVariantMap result;
    if (row < 0 || static_cast<size_t>(row) >= m_sticks.size()) {
        return result;
    }
    const auto roles = roleNames();
    for (auto it = roles.constBegin(); it != roles.constEnd(); ++it) {
        result.insert(QString::fromUtf8(it.value()), data(index(row), it.key()));
    }
    return result;
}

namespace
{

// What makes a row the same row across refreshes. A partition node is
// stable while a stick stays plugged in, which is the span that matters
// here; a folder library has no device, so it is its own path.
std::string rowKey(const application::DetectedStick &stick)
{
    return !stick.devicePath.empty() ? stick.devicePath : stick.mountPoint;
}

// {total, free} of the filesystem a mounted stick is on, {0, 0} when that
// is not known: not mounted, a folder library (not a stick), or the query
// failed. Unknown must not read as "a disk with nothing free".
std::pair<qulonglong, qulonglong> spaceFor(const application::DetectedStick &stick)
{
    if (!stick.mounted || stick.isFolder || stick.mountPoint.empty()) {
        return {0, 0};
    }
    std::error_code ec;
    const auto info = storageprobe::diskSpace(pathFromUtf8(stick.mountPoint), ec);
    if (ec || info.capacity == 0 || info.capacity == static_cast<std::uintmax_t>(-1)
        || info.available == static_cast<std::uintmax_t>(-1)) {
        return {0, 0};
    }
    return {static_cast<qulonglong>(info.capacity), static_cast<qulonglong>(std::min(info.available, info.capacity))};
}

}  // namespace

// Has free space of its own to show: a mounted stick, not a folder.
static bool hasSpaceToRead(const application::DetectedStick &stick)
{
    return stick.mounted && !stick.isFolder && !stick.mountPoint.empty();
}

// Has a filesystem to ask at all: anything mounted, a folder included
// (a folder on a read-only filesystem cannot be written to either).
static bool hasFilesystemToRead(const application::DetectedStick &stick)
{
    return stick.mounted && !stick.mountPoint.empty();
}

// One reading is out per mount, not per stick: see m_readingPending.
static std::string pendingKey(const std::string &key, const std::string &mountPoint)
{
    return key + '\n' + mountPoint;
}

void DetectedStickListModel::requestReading(const application::DetectedStick &stick)
{
    const std::string key = rowKey(stick);
    if (!hasFilesystemToRead(stick)) {
        applyReading(key, stick.mountPoint, {}, true);  // nothing is read for it
        return;
    }
    const std::string out = pendingKey(key, stick.mountPoint);
    if (const auto pending = m_readingPending.find(out); pending != m_readingPending.end()) {
        // Its reading is still out. Not a second thread on a stick that
        // may never answer: it is asked again when this one lands.
        pending->second = true;
        return;
    }
    m_readingPending[out] = false;
    auto *watcher = new QFutureWatcher<StickReading>(this);
    connect(watcher, &QFutureWatcher<StickReading>::finished, this,
            [this, watcher, key, out, mountPoint = stick.mountPoint] {
        // A reader that threw, or a read that was refused, has no
        // answer: unknown, not a crash and not "writable".
        QString thrown;
        const StickReading reading = takeResult(*watcher, &thrown);
        if (!thrown.isEmpty()) {
            qInfo("Stick reading: no answer for %s: %s", mountPoint.c_str(), qUtf8Printable(thrown));
        }
        watcher->deleteLater();
        const auto pending = m_readingPending.find(out);
        const bool again = pending != m_readingPending.end() && pending->second;
        if (pending != m_readingPending.end()) {
            m_readingPending.erase(pending);
        }
        applyReading(key, mountPoint, reading, thrown.isEmpty());
        if (again) {
            // Asked meanwhile (a save landed, the stick came back): this
            // reading may be from before that.
            for (const application::DetectedStick &known : m_sticks) {
                if (rowKey(known) == key && known.mountPoint == mountPoint) {
                    requestReading(application::DetectedStick(known));
                    break;
                }
            }
        }
    });
    // Nothing of the model goes to the worker: it may outlive the row
    // and, on a stick that stopped answering, the model. A thread of its
    // own (runRead), never the global pool: that one is for writes, and
    // the end of the process waits for it without limit.
    watcher->setFuture(runRead([reader = m_stickReader, stick]() -> StickReading {
        if (reader) {
            return reader(stick);
        }
        const auto space = spaceFor(stick);
        // No answer is not "writable": the row stays not known.
        const std::optional<bool> readOnly = infrastructure::media::mountedReadOnly(stick.mountPoint);
        const bool oneLibrary = stick.rekordboxPath.has_value()
                                && infrastructure::onelibrary::OneLibraryCueWriter::existsFor(*stick.rekordboxPath);
        return {space.first, space.second, readOnly.value_or(false), readOnly.has_value(), oneLibrary};
    }));
}

// A reading landed, or there is none to make. It counts only for the row
// it was asked for, still on the mount point it was asked at: a stick
// pulled, or mounted elsewhere, meanwhile gets nothing from it.
void DetectedStickListModel::applyReading(const std::string &key, const std::string &mountPoint, StickReading reading,
                                          bool answered)
{
    for (size_t row = 0; row < m_sticks.size() && row < m_space.size() && row < m_readOnly.size(); ++row) {
        const application::DetectedStick &stick = m_sticks[row];
        if (rowKey(stick) != key || stick.mountPoint != mountPoint) {
            continue;
        }
        const QModelIndex at = index(static_cast<int>(row));
        std::pair<qulonglong, qulonglong> space{reading.totalBytes, reading.freeBytes};
        if (!hasSpaceToRead(stick) || !answered) {
            space = {0, 0};
        }
        if (m_space[row] != space) {
            m_space[row] = space;
            // Free space moves on nearly every write. It is not the
            // stick changing: the row says so for its two roles only,
            // and the read copies of its databases stay.
            emit dataChanged(at, at, {FreeBytesRole, TotalBytesRole});
        }
        if (!answered) {
            // Only the read-only answer stays as the row knew it: the
            // space went to {0, 0} above, both 0 when the query failed
            // as the header says, which hides the stick card's line. The
            // next refresh asks again.
            return;
        }
        // The reading's OneLibrary answer is only right because setSticks
        // always reads again (its last act is refreshFreeSpace): a library
        // copied on by hand is not in this reading, and shows at the next
        // detect or save.
        const bool oneLibrary = hasFilesystemToRead(stick) && reading.hasOneLibrary;
        if (row < m_hasOneLibrary.size() && m_hasOneLibrary[row] != oneLibrary) {
            m_hasOneLibrary[row] = oneLibrary;
            emit dataChanged(at, at, {HasOneLibraryRole});
        }
        if (hasFilesystemToRead(stick) && !reading.readOnlyRead) {
            // The filesystem did not say (a failing stick, a mount that
            // went away). That is not "writable": as a reading that
            // failed, it leaves the row where it was. The limit of that:
            // a stick once read as writable whose statvfs later starts
            // failing keeps its old known state; it fails toward the last
            // real answer, and the next successful reading corrects it.
            qInfo("Stick reading: %s did not say whether it is read-only", mountPoint.c_str());
            return;
        }
        const bool readOnly = hasFilesystemToRead(stick) && reading.readOnly;
        const bool wasKnown = m_readOnlyKnown[row];
        if (wasKnown && m_readOnly[row] == readOnly) {
            return;
        }
        m_readOnly[row] = readOnly;
        m_readOnlyKnown[row] = true;
        if (wasKnown) {
            // The flag turned over under a mounted stick (the kernel
            // remounts a damaged filesystem read-only): that IS the
            // stick changing, said for the whole row as a refresh says
            // it, and no read copy of its databases is kept past it.
            emit dataChanged(at, at);
            infrastructure::StickReadSnapshots::instance().forget();
            infrastructure::removeStaleReadCopies();
        } else {
            emit dataChanged(at, at, {ReadOnlyRole, ReadOnlyKnownRole});
        }
        if (wasKnown || readOnly) {
            emit readOnlyRead(qtPathFromUtf8(mountPoint));
        }
        return;
    }
}

void DetectedStickListModel::setStickReader(StickReader reader)
{
    m_stickReader = std::move(reader);
}

void DetectedStickListModel::refreshFreeSpace()
{
    const std::vector<application::DetectedStick> sticks = m_sticks;
    for (const application::DetectedStick &stick : sticks) {
        requestReading(stick);
    }
}

void DetectedStickListModel::refreshRole(int role)
{
    if (rowCount() == 0) {
        return;
    }
    emit dataChanged(index(0), index(rowCount() - 1), {role});
}

void DetectedStickListModel::setEngineUpdateStatus(const std::string &mountPoint, EngineUpdateStatus status)
{
    m_engineUpdate[mountPoint] = std::move(status);
    for (size_t row = 0; row < m_sticks.size(); ++row) {
        if (m_sticks[row].mountPoint == mountPoint) {
            const QModelIndex at = index(static_cast<int>(row));
            emit dataChanged(at, at, {EngineUpdateRole, SyncNeededRole});
        }
    }
}

void DetectedStickListModel::setTrouble(const std::string &mountPoint, const QString &trouble)
{
    m_trouble[mountPoint] = trouble;
    for (size_t row = 0; row < m_sticks.size(); ++row) {
        if (m_sticks[row].mountPoint == mountPoint) {
            const QModelIndex at = index(static_cast<int>(row));
            emit dataChanged(at, at, {TroubleRole});
        }
    }
}

void DetectedStickListModel::setSlowWrite(const std::string &mountPoint, QVariantMap badge)
{
    m_slowWrite[mountPoint] = std::move(badge);
    for (size_t row = 0; row < m_sticks.size(); ++row) {
        if (m_sticks[row].mountPoint == mountPoint) {
            const QModelIndex at = index(static_cast<int>(row));
            emit dataChanged(at, at, {SlowWriteRole});
        }
    }
}

void DetectedStickListModel::forgetEngineUpdateStatus(const std::string &mountPoint)
{
    // No dataChanged: the row is gone or no longer mounted, and data()
    // answers "" and false for such a row already.
    m_engineUpdate.erase(mountPoint);
}

void DetectedStickListModel::setSticks(std::vector<application::DetectedStick> sticks)
{
    // Sticks with a DJ library Seabass can actually do something with are
    // what the user opened this page for -- put those first (per
    // BRAINSTORM.md's "List sticks / SD cards with DJ libraries first,
    // those without second") rather than making them scroll past plain
    // storage devices. stable_sort so unmounted sticks (whose library
    // status is unknown until mounted) keep udev's own enumeration order
    // relative to each other, not a second, arbitrary reshuffle.
    auto hasKnownLibrary = [](const application::DetectedStick &s) {
        return s.mounted && (s.rekordboxPath.has_value() || s.enginePath.has_value());
    };
    std::stable_sort(sticks.begin(), sticks.end(), [&](const auto &a, const auto &b) {
        return hasKnownLibrary(a) && !hasKnownLibrary(b);
    });

    // That order decides where a row FIRST appears, and nothing after
    // that moves it.
    //
    // This used to reset the whole model on every refresh, which had two
    // costs. A reset re-sorted every row, so unmounting a stick -- which
    // makes its library unknowable, and hasKnownLibrary false -- sent it
    // to the bottom of the list while the user was looking at it; the
    // card they had just acted on jumped somewhere else. And a reset
    // tells a view only that everything changed, so a view can neither
    // animate an arrival nor keep anything that was on screen: every
    // delegate is destroyed and rebuilt, four times a second's worth of
    // udev chatter included.
    //
    // So: rows that are gone are removed, rows that remain keep their
    // place and are updated where their data moved, and a row that is new
    // is inserted where the sort above says it belongs. The view is told
    // which is which, so it can show the difference.
    std::set<std::string> incoming;
    for (const application::DetectedStick &stick : sticks) {
        incoming.insert(rowKey(stick));
    }
    bool sticksChanged = false;
    for (int row = static_cast<int>(m_sticks.size()) - 1; row >= 0; --row) {
        if (incoming.count(rowKey(m_sticks[static_cast<size_t>(row)])) == 0) {
            beginRemoveRows(QModelIndex(), row, row);
            m_sticks.erase(m_sticks.begin() + row);
            m_readOnly.erase(m_readOnly.begin() + row);
            m_readOnlyKnown.erase(m_readOnlyKnown.begin() + row);
            m_hasOneLibrary.erase(m_hasOneLibrary.begin() + row);
            m_space.erase(m_space.begin() + row);
            endRemoveRows();
            sticksChanged = true;
        }
    }

    int after = -1;  // the row the next newcomer follows
    for (const application::DetectedStick &stick : sticks) {
        const std::string key = rowKey(stick);
        auto existing = std::find_if(m_sticks.begin(), m_sticks.end(),
                                      [&key](const application::DetectedStick &have) { return rowKey(have) == key; });
        if (existing != m_sticks.end()) {
            const int row = static_cast<int>(std::distance(m_sticks.begin(), existing));
            // Mounting, unmounting, gaining a library: the same row,
            // saying something different. Compared field by field rather
            // than by an operator== on DetectedStick, because that type
            // belongs to the application layer and would be carrying a
            // comparison for one view's benefit.
            const application::DetectedStick &have = *existing;
            const bool sameRow = have.mountPoint == stick.mountPoint && have.label == stick.label
                && have.mounted == stick.mounted && have.isSdCard == stick.isSdCard
                && have.isFolder == stick.isFolder && have.isBrowsedBackup == stick.isBrowsedBackup
                && have.rekordboxPath == stick.rekordboxPath && have.enginePath == stick.enginePath
                && have.libraryAccessDenied == stick.libraryAccessDenied && have.reportedFixed == stick.reportedFixed
                && have.capacityBytes == stick.capacityBytes
                && have.hasNoFilesystem == stick.hasNoFilesystem && have.rootEntries == stick.rootEntries
                && have.rootUnlisted == stick.rootUnlisted && have.unanswered == stick.unanswered
                && have.identity.libraryId() == stick.identity.libraryId()
                // Exact copies have the same library id (#626).
                && have.identity.hardwareSerial == stick.identity.hardwareSerial;
            if (have.mountPoint != stick.mountPoint || have.mounted != stick.mounted) {
                // Another filesystem now, or none: the old numbers are
                // not its numbers. Unknown until its own reading lands;
                // the row says so below, as a changed stick.
                m_space[static_cast<size_t>(row)] = {0, 0};
                // Nor is the old flag its flag. Nothing mounted is known
                // at once; anything else waits for its reading, which is
                // made off this thread (a statvfs on a stick that
                // stopped answering would hold the window).
                m_readOnly[static_cast<size_t>(row)] = false;
                m_readOnlyKnown[static_cast<size_t>(row)] = !hasFilesystemToRead(stick);
                m_hasOneLibrary[static_cast<size_t>(row)] = false;
            }
            if (!sameRow) {
                *existing = stick;
                emit dataChanged(index(row), index(row));
                sticksChanged = true;
            }
            existing->silent = stick.silent;  // no role shows it
            after = row;
            continue;
        }
        const int row = after + 1;
        beginInsertRows(QModelIndex(), row, row);
        m_sticks.insert(m_sticks.begin() + row, stick);
        // Not known until its reading lands, and not "writable" either.
        m_readOnly.insert(m_readOnly.begin() + row, false);
        m_readOnlyKnown.insert(m_readOnlyKnown.begin() + row, !hasFilesystemToRead(stick));
        m_hasOneLibrary.insert(m_hasOneLibrary.begin() + row, false);
        // Unknown, no line, until its reading lands: never "nothing free".
        m_space.insert(m_space.begin() + row, {0, 0});
        endInsertRows();
        sticksChanged = true;
        after = row;
    }
    if (sticksChanged) {
        // A stick gone, come or remounted: no read copy of its databases
        // is kept past it, and any a crashed Seabass left go too (#110).
        infrastructure::StickReadSnapshots::instance().forget();
        infrastructure::removeStaleReadCopies();
    }

    // Insertions and removals tell a view its rows changed; they do not
    // re-evaluate a binding on a property of this object, so the counts
    // have to say so themselves.
    emit countsChanged();

    // Last: a row with nothing to read is answered at once, and says so.
    refreshFreeSpace();
}

MediaController::MediaController(QObject *parent) : QObject(parent)
{
    m_debounceTimer.setSingleShot(true);
    m_debounceTimer.setInterval(500);
    connect(&m_debounceTimer, &QTimer::timeout, this, &MediaController::detectInBackground);
    // A write finished after its page had gone (see StickEvents).
    connect(&StickEvents::instance(), &StickEvents::stickContentsChanged, this, &MediaController::detect,
            Qt::QueuedConnection);

    m_stampTimer.setInterval(CatalogStampIntervalMs);
    connect(&m_stampTimer, &QTimer::timeout, this, &MediaController::checkCatalogStamps);

    loadOpenedFolders();
    // The first list: asked on a thread of its own, and given a moment to answer so a list that comes at
    // once is not shown empty; a stick that does not answer holds the window up for that moment and no
    // longer (#285).
    detectInBackground();
    m_detected.applyIfAnsweredWithin(FirstAnswerWait);

    m_monitor = infrastructure::media::createRemovableMediaMonitor();
    m_monitor->start([this]() {
        QMetaObject::invokeMethod(this, [this]() { m_debounceTimer.start(); }, Qt::QueuedConnection);
    });

    connect(&m_watcher, &QFutureWatcher<MediaTaskResult>::finished, this, &MediaController::onTaskFinished);
    if (QCoreApplication *app = QCoreApplication::instance()) {
        connect(app, &QCoreApplication::aboutToQuit, this, &MediaController::unmountOwnMounts);
    }
}

MediaController::~MediaController()
{
    application::PrefetchRegistry::instance().forgetOwner(this);
    if (m_monitor) {
        m_monitor->stop();
    }
    unmountOwnMounts();
}

// Where a just-detected stick is mounted right now.
std::string MediaController::mountPointFor(const application::StickIdentity &identity) const
{
    for (const application::DetectedStick &stick : m_model.sticks()) {
        if (stick.mounted && stick.identity.libraryId() == identity.libraryId()) {
            return stick.mountPoint;
        }
    }
    return {};
}

namespace
{

// Every catalog cached from a stick that is no longer mounted where it
// was, dropped along with any background read queued for it. A stick
// pulled and plugged back in can come back with its cues changed on a
// player and export.pdb's mtime untouched; the catalog cache's stamp
// (database, -wal, -journal) can still miss such a change within FAT's
// 2-second step, so without this the re-inserted stick could be served
// from RAM as it was before. Keyed on the mount point and the library
// id together, so a different stick mounted at the same place in
// between two refreshes counts as the first one gone. Every row counts:
// a stick too anonymous to be announced by stickRemoved has its catalogs
// cached all the same, and an opened folder that went away (an
// unmounted share, a disk pulled) or was closed or replaced is the same
// case as a pulled stick.
// Returns the mount points that are gone, for the advisor to forget too.
std::vector<std::string> forgetCatalogsOfSticksGone(const std::vector<application::DetectedStick> &before,
                                                    const std::vector<application::DetectedStick> &after)
{
    std::vector<std::string> gone;
    for (const application::DetectedStick &was : before) {
        if (!was.mounted || was.mountPoint.empty()) {
            continue;
        }
        const bool stillThere = std::any_of(after.begin(), after.end(), [&](const application::DetectedStick &is) {
            return is.mounted && is.mountPoint == was.mountPoint
                && is.identity.libraryId() == was.identity.libraryId();
        });
        if (!stillThere) {
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(was.mountPoint);
            gone.push_back(was.mountPoint);
        }
    }
    return gone;
}

}  // namespace

// Any save may have levelled the player's import record with export.pdb
// (save_loop.cpp), recorded a rekordbox baseline or moved a catalog, so
// every stick's badge is asked again. The edit session registry calls
// this after every landed save. The old answer stays until the new one
// lands, so the badge does not blink.
void MediaController::refreshSyncNeeded()
{
    // The same moment moves the free space too (the stick card's line).
    m_model.refreshFreeSpace();
    for (const application::DetectedStick &stick : m_model.sticks()) {
        requestEngineUpdate(stick, true);
        // The save measured the stick's writing too.
        requestSlowWrite(stick, true);
        requestTrouble(stick, true);
    }
}

void MediaController::setSlowWriteLookup(SlowWriteLookup lookup)
{
    m_slowWriteLookup = std::move(lookup);
    for (const application::DetectedStick &stick : m_model.sticks()) {
        requestSlowWrite(stick, true);
    }
}

void MediaController::setStickTroubleLookup(StickTroubleLookup lookup)
{
    m_troubleLookup = std::move(lookup);
    connect(&m_model, &DetectedStickListModel::readOnlyRead, this, &MediaController::onReadOnlyRead,
            Qt::UniqueConnection);
    for (const application::DetectedStick &stick : m_model.sticks()) {
        requestTrouble(stick, true);
    }
}

void MediaController::onReadOnlyRead(const QString &mountPoint)
{
    for (const application::DetectedStick &stick : m_model.sticks()) {
        if (qtPathFromUtf8(stick.mountPoint) == mountPoint) {
            requestTrouble(stick, true);
        }
    }
}

QString MediaController::troubleWord(domain::StickTrouble trouble)
{
    switch (trouble) {
    case domain::StickTrouble::WriteProtectSwitch:
        return QStringLiteral("switch");
    case domain::StickTrouble::CheckFileSystem:
        return QStringLiteral("filesystem");
    case domain::StickTrouble::ProbablyWornOut:
        return QStringLiteral("worn");
    case domain::StickTrouble::None:
        break;
    }
    return {};
}

void MediaController::requestTrouble(const application::DetectedStick &stick, bool restart)
{
    if (!m_troubleLookup || !stick.mounted || stick.isFolder || stick.mountPoint.empty()) {
        return;
    }
    auto &request = m_troubleRequests[stick.mountPoint];
    if (!request) {
        request = std::make_unique<AsyncRequest<QString>>(this, std::function<void()>());
    }
    const QString key = qtPathFromUtf8(stick.mountPoint);
    const std::string mountPoint = stick.mountPoint;
    auto work = [lookup = m_troubleLookup, mountPoint, label = stick.label,
                 isSdCard = stick.isSdCard](application::CancellationToken) {
        return troubleWord(lookup(mountPoint, label, isSdCard));
    };
    AsyncRequest<QString>::Ending ending{
        [this, mountPoint](QString &&trouble) { m_model.setTrouble(mountPoint, trouble); },
        [mountPoint](const QString &error) {
            qInfo("Stick trouble: no answer for %s: %s", mountPoint.c_str(), qUtf8Printable(error));
        },
        {}};
    if (restart) {
        request->restart(key, key, std::move(work), std::move(ending));
    } else {
        request->start(key, key, std::move(work), std::move(ending));
    }
}

QVariantMap MediaController::slowWriteBadge(const domain::SlowWriteWarning &warning, int currentYear)
{
    const auto mbps = [](double bytesPerSec) { return std::round(bytesPerSec / 1e5) / 10.0; };
    QVariantMap badge;
    badge.insert(QStringLiteral("nowMBps"), mbps(warning.nowBytesPerSec));
    badge.insert(QStringLiteral("wasMBps"), mbps(warning.baselineBytesPerSec));
    // baselineUntilUtc is ISO 8601 ("2026-11-03T21:14:05Z"); a month name
    // in English, as every other text in the app.
    const QDateTime until = QDateTime::fromString(QString::fromStdString(warning.baselineUntilUtc), Qt::ISODate);
    QString month;
    if (until.isValid()) {
        const QDate date = until.toUTC().date();
        month = QLocale(QLocale::English).standaloneMonthName(date.month());
        if (date.year() != currentYear) {
            month += QLatin1Char(' ') + QString::number(date.year());
        }
    }
    badge.insert(QStringLiteral("untilMonth"), month);
    if (warning.otherPortBytesPerSec) {
        badge.insert(QStringLiteral("otherMBps"), mbps(*warning.otherPortBytesPerSec));
    }
    return badge;
}

QVariantMap MediaController::speedAdviceBadge(domain::StickSpeedAdvice advice, double medianBytesPerSec)
{
    QString kind;
    switch (advice) {
    case domain::StickSpeedAdvice::SlowStick:
        kind = QStringLiteral("slowStick");
        break;
    case domain::StickSpeedAdvice::UsbTwoStick:
        kind = QStringLiteral("usbTwoStick");
        break;
    case domain::StickSpeedAdvice::SlowPort:
        kind = QStringLiteral("slowPort");
        break;
    case domain::StickSpeedAdvice::None:
        return {};
    }
    QVariantMap badge;
    badge.insert(QStringLiteral("advice"), kind);
    badge.insert(QStringLiteral("adviceMBps"), std::round(medianBytesPerSec / 1e5) / 10.0);
    return badge;
}

void MediaController::requestSlowWrite(const application::DetectedStick &stick, bool restart)
{
    if (!m_slowWriteLookup || !stick.mounted || stick.isFolder || stick.mountPoint.empty()) {
        return;
    }
    auto &request = m_slowWriteRequests[stick.mountPoint];
    if (!request) {
        request = std::make_unique<AsyncRequest<QVariantMap>>(this, std::function<void()>());
    }
    const QString key = qtPathFromUtf8(stick.mountPoint);
    const std::string mountPoint = stick.mountPoint;
    // Off the GUI thread: the stick's hardware is read from sysfs and the
    // history from a local file.
    auto work = [lookup = m_slowWriteLookup, mountPoint, label = stick.label](application::CancellationToken) {
        const domain::StickSpeedAnswer answer = lookup(mountPoint, label);
        return answer.warning ? slowWriteBadge(*answer.warning, QDate::currentDate().year())
                              : speedAdviceBadge(answer.advice, answer.medianBytesPerSec);
    };
    AsyncRequest<QVariantMap>::Ending ending{
        [this, mountPoint](QVariantMap &&badge) { m_model.setSlowWrite(mountPoint, std::move(badge)); },
        [mountPoint](const QString &error) {
            qInfo("Writes slowly: no answer for %s: %s", mountPoint.c_str(), qUtf8Printable(error));
        },
        {}};
    if (restart) {
        request->restart(key, key, std::move(work), std::move(ending));
    } else {
        request->start(key, key, std::move(work), std::move(ending));
    }
}

EngineUpdateReading MediaController::readEngineUpdate(const std::string &rekordboxPath, const std::string &enginePath,
                                                      application::CancellationToken cancel)
{
    EngineUpdateReading reading;
    const auto importState = infrastructure::engine::readRekordboxImportState(enginePath, rekordboxPath);
    reading.syncNeeded = importState.playerWillOfferImport();
    if (!importState.error.empty() || !importState.hasRekordboxLibrary || !importState.hasEngineLibrary) {
        reading.error = QString::fromStdString(importState.error.empty() ? std::string("export.pdb's sequence could not be read")
                                                                         : importState.error);
        return reading;
    }
    const std::string stickRoot = infrastructure::paths::stickRootForCatalogPath(enginePath);
    std::string error;
    const auto recordedSequence = infrastructure::local::readRekordboxBaselineSequence(pathFromUtf8(stickRoot), &error);
    if (!error.empty()) {
        // A record that exists and cannot be read is not "no record": the
        // page refuses it, and the badge does not guess either.
        reading.error = QString::fromStdString(error);
        return reading;
    }
    if (recordedSequence && *recordedSequence == importState.librarySequence) {
        // Current: rekordbox has not exported since Seabass recorded the
        // stick, so there is nothing for Engine to catch up with, and no
        // catalog to read to say so.
        return reading;
    }
    // The page's own plan over the Tracks stage (no cues), from the facts
    // the page reads: the badge says "library" only where the page has a
    // library item to show.
    application::EngineUpdateStickFacts facts;
    reading.readCatalogs = true;
    std::vector<domain::Track> rekordbox;
    std::vector<domain::Track> engine;
    try {
        facts = infrastructure::local::readEngineUpdateStickFacts(rekordboxPath, enginePath);
        cancel.throwIfCancelled();
        LibraryCatalogCache &cache = LibraryCatalogCache::instance();
        rekordbox = cache.stagedTracksFor("rekordbox", rekordboxPath, LibraryCatalogCache::Detail::Tracks,
                                          application::NullProgressReporter::instance(), cancel)
                        .tracks;
        LibraryCatalogCache::StagedTracks engineRead =
            cache.stagedTracksFor("engine", enginePath, LibraryCatalogCache::Detail::Tracks,
                                  application::NullProgressReporter::instance(), cancel);
        // The page stops there too (#643).
        if (!engineRead.enginePlaylistsUnread.empty()) {
            reading.error = enginePlaylistsUnreadMessage(
                engineRead.enginePlaylistsUnread,
                QStringLiteral("Seabass cannot tell whether Engine has all of rekordbox's export"));
            return reading;
        }
        engine = std::move(engineRead.tracks);
    } catch (const application::OperationCancelled &) {
        throw;
    } catch (const std::exception &e) {
        reading.error = userFacingReadError(QString::fromStdString(e.what()));
        return reading;
    }
    const domain::EngineUpdateProposal plan = domain::EngineUpdatePlanner::plan(
        application::buildEngineUpdateInput(std::move(rekordbox), std::move(engine), std::move(facts)));
    const application::EngineUpdateNeed need = application::summarizeEngineUpdate(plan, importState.engineCounter);
    reading.engineUpdate = QString::fromStdString(application::engineUpdateNeedName(need));
    return reading;
}

static std::function<void()> &stampStandIn()
{
    static std::function<void()> standIn;
    return standIn;
}

void MediaController::setCatalogStampForTesting(std::function<void()> beforeStat)
{
    stampStandIn() = std::move(beforeStat);
}

MediaController::CatalogStamp MediaController::catalogStampOf(const application::DetectedStick &stick)
{
    if (const auto &beforeStat = stampStandIn()) {
        beforeStat();
    }
    CatalogStamp stamp;
    std::error_code ec;
    if (stick.rekordboxPath) {
        const std::filesystem::path pdb = pathFromUtf8(*stick.rekordboxPath) / "rekordbox" / "export.pdb";
        stamp.pdbTime = seabass::infrastructure::lastWriteTime(pdb, ec);
        stamp.pdbSize = ec ? 0 : std::filesystem::file_size(pdb, ec);
    }
    if (stick.enginePath) {
        const std::filesystem::path db = pathFromUtf8(*stick.enginePath) / "Database2" / "m.db";
        stamp.dbTime = seabass::infrastructure::lastWriteTime(db, ec);
        stamp.dbSize = ec ? 0 : std::filesystem::file_size(db, ec);
    }
    return stamp;
}

// A catalog rewritten outside Seabass while its stick stays mounted asks
// the stick's request again; a save of Seabass's own is answered by
// refreshSyncNeeded(), which takes a new stamp with it.
void MediaController::checkCatalogStamps()
{
    // Asked of the stick on a thread of its own: a catalog that does not answer holds the stat up, and the
    // window must not wait with it (#285).
    std::vector<application::DetectedStick> sticks;
    for (const application::DetectedStick &stick : m_model.sticks()) {
        if (m_watched.count(stick.mountPoint) != 0) {
            sticks.push_back(stick);
        }
    }
    m_stampsAsk.ask([sticks = std::move(sticks)]() {
        Stamps stamps;
        for (const application::DetectedStick &stick : sticks) {
            stamps.emplace_back(stick.mountPoint, catalogStampOf(stick));
        }
        return stamps;
    });
}

void MediaController::onStamps(Stamps &&stamps)
{
    for (const application::DetectedStick &stick : m_model.sticks()) {
        const auto known = m_catalogStamps.find(stick.mountPoint);
        if (known == m_catalogStamps.end()) {
            continue;  // its first read is out and takes the stamp
        }
        const auto request = m_engineUpdateRequests.find(stick.mountPoint);
        if (request != m_engineUpdateRequests.end() && request->second && request->second->busy()) {
            // A read is out: the stamp it took when it started replaces this one when it
            // ends, and a write since then shows on the next tick. Restarting it here
            // threw its half-done pass away and read the catalog again. A read that hangs
            // holds later changes back until it ends (a stat of that stick hangs as well).
            continue;
        }
        const auto now = std::find_if(stamps.begin(), stamps.end(),
                                      [&](const auto &entry) { return entry.first == stick.mountPoint; });
        if (now != stamps.end() && known->second != now->second) {
            requestEngineUpdate(stick, true);
        }
    }
}

void MediaController::requestEngineUpdate(const application::DetectedStick &stick, bool restart)
{
    if (!stick.mounted || stick.mountPoint.empty() || !stick.rekordboxPath || !stick.enginePath) {
        m_catalogStamps.erase(stick.mountPoint);  // nothing to watch
        m_watched.erase(stick.mountPoint);
        return;
    }
    // The stamp is taken by the read's own thread, before it reads (a write during the read shows on the
    // next tick), and put in m_catalogStamps when the read ends: not statted here, on the GUI thread (#285).
    m_watched.insert(stick.mountPoint);
    if (!m_stampTimer.isActive()) {
        m_stampTimer.start();
    }
    auto &request = m_engineUpdateRequests[stick.mountPoint];
    if (!request) {
        request = std::make_unique<AsyncRequest<EngineUpdateReading>>(this, std::function<void()>());
    }
    // The spelling every other reader of these catalogs hands the cache
    // (the role's QString, as the backup advisor passes it), so a read
    // already made on insert is the one this request is served.
    const std::string rekordboxPath = qtPathFromUtf8(*stick.rekordboxPath).toStdString();
    const std::string enginePath = qtPathFromUtf8(*stick.enginePath).toStdString();
    const QString key = qtPathFromUtf8(stick.mountPoint);
    const std::string mountPoint = stick.mountPoint;
    // A read nobody asked for (a stick appeared, a save landed, a catalog
    // changed), so a prefetch: a save, an undo or a restore of the stick
    // stops it, it does not start while one runs, and it is asked again
    // once that is over (#229). The rerun comes on the thread the task
    // ends on, so it is posted here.
    application::CancellationToken yield;
    auto ticket = std::make_shared<application::PrefetchRegistry::Ticket>(application::PrefetchRegistry::instance().begin(
        rekordboxPath, yield, this, "engine-update\n" + mountPoint, [this, mountPoint] {
            QMetaObject::invokeMethod(
                this,
                [this, mountPoint] {
                    for (const application::DetectedStick &known : m_model.sticks()) {
                        if (known.mountPoint == mountPoint) {
                            requestEngineUpdate(known, true);
                        }
                    }
                },
                Qt::QueuedConnection);
        }));
    if (!ticket->admitted()) {
        return;
    }
    auto stamp = std::make_shared<std::optional<CatalogStamp>>();
    auto work = [rekordboxPath, enginePath, ticket, yield, stamp, stickCopy = stick](application::CancellationToken cancel) {
        ticket->workingHere();
        *stamp = catalogStampOf(stickCopy);
        return readEngineUpdate(rekordboxPath, enginePath, application::CancellationToken::either(cancel, yield));
    };
    AsyncRequest<EngineUpdateReading>::Ending ending{
        [this, mountPoint, stamp](EngineUpdateReading &&reading) {
            if (m_watched.count(mountPoint) != 0 && *stamp) {
                m_catalogStamps[mountPoint] = **stamp;
            }
            if (!reading.error.isEmpty()) {
                qInfo("Sync after %s Export: no badge answer for %s: %s", productName(domain::product_names::kRekordbox).toUtf8().constData(),
                      mountPoint.c_str(), qUtf8Printable(reading.error));
            }
            m_model.setEngineUpdateStatus(mountPoint, {reading.engineUpdate, reading.syncNeeded});
        },
        [this, mountPoint, stamp](const QString &error) {
            // The baseline all the same (when it was taken): a catalog busy for a moment (rekordbox
            // exporting to the stick) is read again when it changes, which needs a stamp to compare.
            if (m_watched.count(mountPoint) != 0 && *stamp) {
                m_catalogStamps[mountPoint] = **stamp;
            }
            // A stick pulled mid-read lands here too; its status is
            // forgotten by detect().
            qInfo("Sync after %s Export: no badge answer for %s: %s", productName(domain::product_names::kRekordbox).toUtf8().constData(),
                  mountPoint.c_str(), qUtf8Printable(error));
        },
        {}};
    if (restart) {
        request->restart(key, key, std::move(work), std::move(ending));
    } else {
        request->start(key, key, std::move(work), std::move(ending));
    }
}

// What detect() asks the stick's drive about: the locator's walk of the drives, and the opened folder's
// scan. Nothing here touches the controller, so it may run on a thread of its own: a stick that does not
// answer holds this up, and must not hold the window up with it (#285).
MediaController::Detected MediaController::gather(const std::optional<application::DetectedStick> &openedFolder)
{
    Detected found;
    found.sticks = walkDrives();
    addOpenedFolder(found, openedFolder);
    return found;
}

std::function<void()> &MediaController::stickRootAskedForTesting()
{
    static std::function<void()> hook;
    return hook;
}

namespace
{

// The drive in `sticks` whose own root is `root` (canonical), or the end. Each
// is asked for no longer than the list of drives waits for one, and one that is
// silent not at all (#637): that one is compared by the path it is mounted at.
std::vector<application::DetectedStick>::const_iterator
stickWithRoot(const std::vector<application::DetectedStick> &sticks, const std::filesystem::path &root)
{
    if (root.empty()) {
        return sticks.end();
    }
    using Looks = infrastructure::media::DriveLooks<std::filesystem::path>;
    static Looks *looks = new Looks();  // never destroyed: a look may outlive main()
    std::vector<Looks::Question> questions;
    std::vector<std::vector<application::DetectedStick>::const_iterator> asked;
    for (auto stick = sticks.begin(); stick != sticks.end(); ++stick) {
        if (stick->isFolder || !stick->mounted || stick->mountPoint.empty()) {
            continue;
        }
        asked.push_back(stick);
        questions.push_back({stick->mountPoint + '\n' + stick->devicePath,
                             [mountPoint = pathFromUtf8(stick->mountPoint), hook = MediaController::stickRootAskedForTesting()] {
                                 if (hook) {
                                     hook();
                                 }
                                 // Empty when it could not be told, which is no
                                 // stick's root.
                                 std::error_code ec;
                                 const std::filesystem::path canonical = std::filesystem::weakly_canonical(mountPoint, ec);
                                 return ec ? std::filesystem::path() : canonical;
                             },
                             stick->silent});
    }
    const std::vector<Looks::Reply> replies = looks->ask(std::move(questions));
    for (std::size_t i = 0; i < replies.size(); ++i) {
        const std::filesystem::path itsRoot =
            replies[i].answer ? *replies[i].answer : pathFromUtf8(asked[i]->mountPoint).lexically_normal();
        if (itsRoot == root) {
            return asked[i];
        }
    }
    return sticks.end();
}

}  // namespace

struct MediaController::OpenedFolderLook
{
    application::DetectedStick folder;
    std::filesystem::path root;  // canonical; empty when it could not be told
};

// The opened folder's row, put in `found` after the drives (#285: split from gather() so a folder opened
// or closed does not walk the drives again on the GUI thread).
void MediaController::addOpenedFolder(Detected &found, const std::optional<application::DetectedStick> &openedFolder)
{
    std::vector<application::DetectedStick> &sticks = found.sticks;
    // The opened folder is listed only while it is there with a library in
    // it -- a card with nothing to open is clutter -- and re-scanned every
    // refresh rather than cached from openFolder(), because its catalogs
    // can change underneath us exactly like a stick's. Nor while a mounted
    // stick sits at its path: that is the stick, already listed with the
    // identity it really has, and a second row would put a second
    // edit-lock id on one export.pdb.
    bool folderListed = false;
    if (openedFolder) {
        found.openedFolder = openedFolder->mountPoint;
        application::DetectedStick folder = *openedFolder;
        folder.rekordboxPath.reset();
        folder.enginePath.reset();
        folder.libraryAccessDenied = false;
        // Bounded as a look into a drive is (#637): the folder may be on one
        // that does not answer. It is then listed as it last was.
        using Looks = infrastructure::media::DriveLooks<OpenedFolderLook>;
        static Looks *looks = new Looks();  // never destroyed: a look may outlive main()
        const auto seen = looks->ask({{folder.mountPoint, [folder]() mutable {
            OpenedFolderLook look;
            const std::filesystem::path dir = pathFromUtf8(folder.mountPoint);
            std::error_code dirEc;
            if (std::filesystem::is_directory(dir, dirEc) && !dirEc) {
                infrastructure::media::scanMountedRoot(folder.mountPoint, folder);
            }
            std::error_code rootEc;
            look.root = std::filesystem::weakly_canonical(dir, rootEc);
            if (rootEc) {
                look.root.clear();
            }
            // Decided from disk every time: the marker is what makes the
            // browse cache self-describing, and it survives a restart. See
            // isBrowsedBackupRoot for why a stray marker elsewhere is not.
            folder.isBrowsedBackup = infrastructure::local::isBrowsedBackupRoot(dir);
            look.folder = std::move(folder);
            return look;
        }}});
        std::filesystem::path folderRoot;
        if (seen.front().answer) {
            folder = seen.front().answer->folder;
            folderRoot = seen.front().answer->root;
        }
        // Only paths that actually canonicalised are compared: on failure
        // weakly_canonical returns an empty path, and two failures would
        // compare equal.
        const bool isAMountedStick = stickWithRoot(sticks, folderRoot) != sticks.end();
        folderListed = (folder.rekordboxPath.has_value() || folder.enginePath.has_value()) && !isAMountedStick;
        if (folderListed) {
            sticks.push_back(std::move(folder));
        }
    }
    found.folderListed = folderListed;
}

void MediaController::detect()
{
    ++infrastructure::media::stickContentsChanges;
    detectInBackground();
}

void MediaController::detectAfterFolderChange()
{
    // What was asked before is out of date once this is in place.
    m_detected.dropOlder();
    Detected found;
    for (const application::DetectedStick &stick : m_model.sticks()) {
        if (!stick.isFolder) {
            found.sticks.push_back(stick);
        }
    }
    addOpenedFolder(found, openedLibrary());
    // Not the drives' answer: "listing" ends with the walk's answer, not with a folder.
    applyDetected(std::move(found), false);
    detectInBackground();
}

void MediaController::detectNow()
{
    // What was asked before is out of date once this is in place.
    m_detected.dropOlder();
    applyDetected(gather(openedLibrary()));
}

// What the refresh after a plug-in or a pull is: the drives are asked on a thread of their own, and the
// answer applied here when it comes (LatestAnswer: asks made while one is out give one more run, one that
// hangs does not stop the next).
void MediaController::detectInBackground()
{
    m_detected.ask([folder = openedLibrary()]() { return gather(folder); });
    askForMusicFolders();  // a drive that came or went may hold one
}

void MediaController::onDetectFailed()
{
    if (m_listing) {
        m_listing = false;
        emit listingChanged();
    }
}

void MediaController::onDetected(Detected &&found)
{
    // A folder opened or closed while the drives were asked: this answer is of the folder before it, and
    // the drives are asked again with the folder now (not with the work that made this answer, which holds
    // the old one).
    const std::optional<application::DetectedStick> library = openedLibrary();
    const std::optional<std::string> now = library ? std::optional<std::string>(library->mountPoint) : std::nullopt;
    if (found.openedFolder != now) {
        detectInBackground();
        return;
    }
    applyDetected(std::move(found));
}

void MediaController::applyDetected(Detected found, bool answersTheDrives)
{
    if (answersTheDrives && m_listing) {
        m_listing = false;
        emit listingChanged();
    }
    std::vector<application::DetectedStick> sticks = std::move(found.sticks);
    const bool folderListed = found.folderListed;
    if (const auto library = openedLibrary(); library && folderListed != m_openedFolderListed) {
        announceOpenedFolder(*library, folderListed);
    }
    m_openedFolderListed = folderListed;
    // A stick with no identity at all (no serial, no UUID, no label) is
    // in none of the bookkeeping below, so its arrival is told here: a
    // task that waited for the stick at that place cannot trust it and
    // ends, rather than waiting on (#229).
    std::vector<std::string> anonymousArrived;
    for (const application::DetectedStick &stick : sticks) {
        if (stick.isFolder || !stick.mounted || stick.mountPoint.empty()
            || stick.identity.strength() != application::StickIdentity::Strength::None) {
            continue;
        }
        const auto &before = m_model.sticks();
        if (!stick.unanswered
            && (m_anonymousUnanswered.count(stick.mountPoint) != 0
                || std::none_of(before.begin(), before.end(), [&](const application::DetectedStick &known) {
                       return known.mounted && known.mountPoint == stick.mountPoint;
                   }))) {
            anonymousArrived.push_back(stick.mountPoint);
        }
    }
    // One that did not answer yet is told when it does (#637): a task that
    // waited for a stick would only hang on it.
    std::set<std::string> anonymousUnanswered;
    for (const application::DetectedStick &stick : sticks) {
        if (stick.mounted && stick.unanswered && !stick.mountPoint.empty()
            && stick.identity.strength() == application::StickIdentity::Strength::None) {
            anonymousUnanswered.insert(stick.mountPoint);
        }
    }
    m_anonymousUnanswered = std::move(anonymousUnanswered);
    for (const std::string &mountPoint : forgetCatalogsOfSticksGone(m_model.sticks(), sticks)) {
        m_model.forgetEngineUpdateStatus(mountPoint);
        m_model.forgetSlowWrite(mountPoint);
        m_model.forgetTrouble(mountPoint);
        m_catalogStamps.erase(mountPoint);
        m_watched.erase(mountPoint);
        if (const auto request = m_engineUpdateRequests.find(mountPoint); request != m_engineUpdateRequests.end()) {
            request->second->cancel();
        }
        if (const auto request = m_slowWriteRequests.find(mountPoint); request != m_slowWriteRequests.end()) {
            request->second->cancel();
        }
        if (const auto request = m_troubleRequests.find(mountPoint); request != m_troubleRequests.end()) {
            request->second->cancel();
        }
        emit stickGone(qtPathFromUtf8(mountPoint));
        // Every page still reading it ends that read (AsyncRequest).
        StickEvents::instance().announceStickGone(qtPathFromUtf8(mountPoint));
    }
    m_model.setSticks(std::move(sticks));
    // A stick with both catalogs that has no badge answer yet: one that
    // appeared, got mounted or gained its second catalog.
    for (const application::DetectedStick &stick : m_model.sticks()) {
        if (stick.silent) {
            continue;  // when it answers
        }
        if (!m_model.hasEngineUpdateStatus(stick.mountPoint)) {
            requestEngineUpdate(stick, false);
        }
        if (!m_model.hasSlowWrite(stick.mountPoint)) {
            requestSlowWrite(stick, false);
        }
        if (!m_model.hasTrouble(stick.mountPoint)) {
            requestTrouble(stick, false);
        }
    }
    if (m_watched.empty()) {
        m_stampTimer.stop();  // no stick with both catalogs to watch
    }
    std::vector<application::StickIdentity> present;
    for (const application::DetectedStick &stick : m_model.sticks()) {
        // Folder rows are not physical: nothing pulls them, nothing
        // re-inserts them, and closing one is a deliberate act -- so they
        // take no part in the removed/returned bookkeeping below. Without
        // this, closing a folder raised the "USB stick removed" dialog
        // for a directory still on disk, and a folder opened at a mounted
        // stick's own root overwrote that stick's last-known identity.
        if (stick.isFolder) {
            continue;
        }
        if (stick.mounted && !stick.mountPoint.empty()) {
            m_lastKnownByMountPoint[stick.mountPoint] = stick.identity;
            // One that came and has not answered is told of when it does
            // (#637). One that was here stays here: silent is not pulled.
            if (stick.silent && !application::containsSameStick(m_presentIdentities, stick.identity)) {
                continue;
            }
            if (stick.identity.strength() != application::StickIdentity::Strength::None) {
                present.push_back(stick.identity);
            }
        }
    }
    // Pulled and returned sticks, by identity. A pulled stick stays
    // awaited until the very same one is back, however long that takes;
    // a different stick on the same mount point in the meantime is just
    // a new stick.
    auto diff = application::diffStickPresence(m_presentIdentities, present);
    m_presentIdentities = std::move(present);
    for (const application::StickIdentity &identity : diff.gone) {
        if (!application::containsSameStick(m_awaitedIdentities, identity)) {
            m_awaitedIdentities.push_back(identity);
        }
        emit stickRemoved(QString::fromStdString(identity.libraryId()), QString::fromStdString(identity.label));
    }
    for (const application::StickIdentity &identity : diff.appeared) {
        emit stickAppeared(QString::fromStdString(identity.libraryId()),
                           qtPathFromUtf8(mountPointFor(identity)));
        auto awaited = application::findAwaited(m_awaitedIdentities, identity);
        if (!awaited) {
            // Not one that went: a task that waited for the stick at this
            // place does not write to this one (#229).
            StickEvents::instance().announceStickBack(qtPathFromUtf8(mountPointFor(identity)), QString(),
                                                      QString::fromStdString(identity.strongId()),
                                                      QString::fromStdString(identity.hardwareSerial));
            continue;
        }
        m_awaitedIdentities.erase(std::remove_if(m_awaitedIdentities.begin(), m_awaitedIdentities.end(),
                                                 [&](const application::StickIdentity &a) { return a.isSameStick(identity); }),
                                  m_awaitedIdentities.end());
        const QString strength = QString::fromUtf8(
            application::StickIdentity::strengthName(application::matchStrength(*awaited, identity)));
        // Before stickReturned: a save waiting for this stick has carried
        // on by the time the edit session hears it is back.
        StickEvents::instance().announceStickBack(qtPathFromUtf8(mountPointFor(identity)), strength,
                                                  QString::fromStdString(identity.strongId()),
                                                  QString::fromStdString(identity.hardwareSerial));
        emit stickReturned(QString::fromStdString(awaited->libraryId()), strength, qtPathFromUtf8(mountPointFor(identity)));
    }
    for (const std::string &mountPoint : anonymousArrived) {
        StickEvents::instance().announceStickBack(qtPathFromUtf8(mountPoint), QString(), QString());
    }
    if (answersTheDrives) {
        emit sticksListed();
    }
    queueAutoMounts();
}

std::string MediaController::folderLibraryId(const std::string &canonicalPath)
{
    // Hashed rather than sanitized: the id becomes a lock-cookie filename
    // (see application::libraryFileStem) and a full path is both too
    // long for that and lossy once the separators are stripped -- two
    // different folders could sanitize to the same name.
    return "folder-" + application::shortSha256Hex(canonicalPath);
}

QString MediaController::openFolder(const QString &path)
{
    return openFolder(path, QString());
}

QString MediaController::openFolder(const QString &path, const QString &label)
{
    std::error_code ec;
    const std::filesystem::path dir =
        std::filesystem::canonical(pathFromQString(localPathFromUrl(path)), ec);
    if (ec) {
        return tr("That folder could not be opened: %1").arg(QString::fromStdString(ec.message()));
    }
    if (!std::filesystem::is_directory(dir, ec) || ec) {
        return tr("That is not a folder.");
    }
    const std::string canonical = pathToUtf8(dir);

    // A mounted stick's own root is already listed, with the identity the
    // stick actually has. Listing it a second time as a folder would put
    // two rows on one library and let the folder's synthetic id shadow
    // the real one in the pulled-stick lookup.
    const std::vector<application::DetectedStick> &listed = m_model.sticks();
    if (const auto stick = stickWithRoot(listed, dir); stick != listed.end()) {
        return tr("That is the USB stick \"%1\", which is already in the list.").arg(QString::fromStdString(stick->label));
    }

    application::DetectedStick folder;
    folder.mountPoint = canonical;
    folder.mounted = true;  // there is nothing to mount; the library is readable now
    folder.isFolder = true;
    folder.label = folderLabelFor(dir, label);
    infrastructure::media::scanMountedRoot(canonical, folder);
    if (!folder.rekordboxPath.has_value() && !folder.enginePath.has_value() && folder.libraryAccessDenied) {
        return LibraryAccess::deniedFolderMessage();
    }
    if (!folder.rekordboxPath.has_value() && !folder.enginePath.has_value()) {
        return tr("No rekordbox or Engine DJ library in that folder. Open the folder that holds "
                  "\"PIONEER\" or \"Engine Library\", not one of those itself.");
    }
    folder.identity.label = folder.label;
    folder.identity.explicitLibraryId = folderLibraryId(canonical);

    // One folder at a time. The one it replaces leaves the list the way a
    // pulled stick does, so a session still holding it hears about it.
    if (const auto before = openedLibrary(); before && before->mountPoint != canonical) {
        if (m_openedFolderListed) {
            announceOpenedFolder(*before, false);
        }
        releaseBrowsedBackup(before->mountPoint);
        m_openedFolderListed = false;
    }
    if (const auto archive = infrastructure::local::browsedBackupArchive(dir)) {
        infrastructure::rekordbox::archiveSourceOpened(pathToUtf8(*archive));
    }
    setOpenedLibrary(std::move(folder));
    storeFolder(m_openedFolders.back());
    detectAfterFolderChange();
    return {};
}

QString MediaController::openBackup(const QString &archivePath)
{
    const std::filesystem::path archive = pathFromQString(localPathFromUrl(archivePath));
    // One cache directory per archive, named after its path rather than
    // its label: two backups of differently-named sticks must not land on
    // top of each other, and re-opening the same archive should reuse (and
    // refresh) the same directory instead of accumulating copies. Keyed on
    // the canonical path, so the same ZIP reached through a symlinked
    // directory or a ".." spelling is one backup, one cache, one row.
    const std::filesystem::path archiveKey = infrastructure::local::canonicalOrAbsolute(archive);
    const std::filesystem::path cacheRoot =
        infrastructure::paths::localBrowsedBackupsDir() / folderLibraryId(pathToUtf8(archiveKey));

    const application::OpenedStickBackup opened = application::OpenStickBackup::execute(archiveKey, cacheRoot);
    if (!opened.error.empty()) {
        return QString::fromStdString(opened.error);
    }
    // The label is the stick the backup was taken from, when the manifest
    // says; the cache directory's own name is a hash and would tell the
    // user nothing.
    return openFolder(pathToQString(opened.libraryRoot),
                      QString::fromStdString(opened.stickLabel));
}

// The row's name: the one given (a browsed backup's stick label), else
// the directory's own name, else -- for a path ending in a separator, or
// a root like "/" -- the whole path, so the row is never blank.
std::string MediaController::folderLabelFor(const std::filesystem::path &dir, const QString &given)
{
    if (!given.isEmpty()) {
        return given.toStdString();
    }
    return dir.filename().empty() ? pathToUtf8(dir) : pathToUtf8(dir.filename());
}

void MediaController::closeFolder(const QString &path)
{
    // Compared as paths: the folder is kept by its native canonical path
    // and a page hands back the forward-slash one, so on Windows the
    // strings never matched and Close Folder did nothing.
    const auto library = openedLibrary();
    if (!library || !application::samePath(library->mountPoint, localPathFromUrl(path).toStdString())) {
        return;
    }
    // Unsaved edits are the page's business, not this controller's: the
    // stick list already holds the edit registry (or a fake in tests)
    // and refuses the close there while a session on this row is dirty.
    // Depending on EditSessionRegistry from here would invert the one
    // direction that already exists (the registry watches this controller).
    // A task waiting to write the folder ends: it is not coming back.
    StickEvents::instance().announceLibraryClosed(qtPathFromUtf8(library->mountPoint));
    releaseBrowsedBackup(library->mountPoint);
    forgetFolder({FolderKind::Library, *library, true, {}});
    setOpenedLibrary(std::nullopt);
    m_openedFolderListed = false;
    detectAfterFolderChange();
}

void MediaController::announceOpenedFolder(const application::DetectedStick &folder, bool listed)
{
    // Both halves, always. stickRemoved puts StickRemovedDialog up for a
    // session holding this library, and only stickReturned re-enables its
    // "Understood": a folder announced gone and never back would leave
    // Discard Changes as the one button that works.
    if (listed) {
        // A folder's identity is its path, so one that is back is
        // necessarily the same one: Strength::Folder, not a re-match.
        // Before stickReturned, as for a stick: a save that waited for it
        // carries on (#229).
        StickEvents::instance().announceStickBack(
            qtPathFromUtf8(folder.mountPoint),
            QString::fromUtf8(application::StickIdentity::strengthName(application::StickIdentity::Strength::Folder)),
            QString::fromStdString(folder.identity.strongId()));
        emit stickReturned(QString::fromStdString(folder.identity.libraryId()),
                           QString::fromUtf8(application::StickIdentity::strengthName(
                               application::StickIdentity::Strength::Folder)),
                           qtPathFromUtf8(folder.mountPoint));
    } else {
        emit stickRemoved(QString::fromStdString(folder.identity.libraryId()),
                          QString::fromStdString(folder.label));
    }
}

void MediaController::releaseBrowsedBackup(const std::string &folderPath)
{
    // An open handle otherwise stays held until quit, and on Windows
    // blocks replacing that archive with a newer generation. The player
    // first, which would read it again (#621).
    if (auto archive = infrastructure::local::browsedBackupArchive(pathFromUtf8(folderPath))) {
        StickEvents::instance().announceBrowsedBackupClosing(qtPathFromUtf8(folderPath));
        infrastructure::rekordbox::forgetArchiveSource(pathToUtf8(*archive));
    }
}

std::optional<application::DetectedStick> MediaController::openedLibrary() const
{
    for (const OpenedFolder &opened : m_openedFolders) {
        if (opened.kind == FolderKind::Library) {
            return opened.folder;
        }
    }
    return std::nullopt;
}

void MediaController::setOpenedLibrary(std::optional<application::DetectedStick> folder)
{
    std::erase_if(m_openedFolders, [](const OpenedFolder &opened) { return opened.kind == FolderKind::Library; });
    if (folder) {
        m_openedFolders.push_back({FolderKind::Library, std::move(*folder), true, {}});
    }
}

application::DetectedStick MediaController::folderFor(const std::string &path, const QString &label)
{
    application::DetectedStick folder;
    folder.mountPoint = path;
    folder.mounted = true;
    folder.isFolder = true;
    // The label matters because a browsed backup's directory is named
    // after a hash; its label is the stick the backup came from.
    folder.label = folderLabelFor(pathFromUtf8(path), label);
    folder.identity.label = folder.label;
    folder.identity.explicitLibraryId = folderLibraryId(path);
    return folder;
}

namespace
{

const QString FoldersKey = QStringLiteral("openedFolders");
const QString OldLibraryKey = QStringLiteral("openedFolder");
const QString OldMusicKey = QStringLiteral("lastMusicFolder");
const QString LastMusicKey = QStringLiteral("musicFolderOpenedLast");
const QString MusicKind = QStringLiteral("music");
const QString LibraryKind = QStringLiteral("library");
// More than anybody opens: a damaged list is not gone through without end.
constexpr int MostFolders = 1000;

std::function<bool(const std::string &)> &folderIsThereForTesting()
{
    static std::function<bool(const std::string &)> isThere;
    return isThere;
}

// As the person wrote it, without what makes one folder look like two.
QString musicFolderPath(const QString &path)
{
    const QString local = localPathFromUrl(path);
    return local.isEmpty() ? QString() : QDir::cleanPath(local);
}

}  // namespace

namespace
{

// Where a folder really is, or nothing when it is not there.
std::optional<std::string> realFolder(const std::string &path)
{
    std::error_code ec;
    const std::filesystem::path real = std::filesystem::canonical(pathFromUtf8(path), ec);
    if (ec || !std::filesystem::is_directory(real, ec) || ec) {
        return std::nullopt;
    }
    return pathToUtf8(real);
}

// Whether two spellings are one folder. Written the same they are, and
// nothing is asked. Otherwise the disk says: "Techno" and "techno" are two
// folders on Linux and one on a Mac.
bool oneFolder(const std::string &a, const std::string &b)
{
    if (a.empty() || b.empty() || a == b) {
        return !a.empty() && a == b;
    }
    std::error_code ec;
    return application::samePath(a, b) && std::filesystem::equivalent(pathFromUtf8(a), pathFromUtf8(b), ec) && !ec;
}

}  // namespace

// An entry of the list in the settings, with all it holds: one of a kind
// only a newer Seabass knows is kept as it is.
struct MediaController::StoredFolder
{
    QVariantMap values;

    QString path() const { return values.value(QStringLiteral("path")).toString(); }
    QString label() const { return values.value(QStringLiteral("label")).toString(); }
    bool is(const QString &kind) const { return values.value(QStringLiteral("kind")).toString() == kind; }
    bool is(const OpenedFolder &opened) const
    {
        return is(opened.kind == FolderKind::Music ? MusicKind : LibraryKind)
            && path() == QString::fromStdString(opened.folder.mountPoint);
    }
    bool operator==(const StoredFolder &) const = default;

    static std::vector<StoredFolder> read(QSettings &settings)
    {
        std::vector<StoredFolder> stored;
        const int count = std::min(settings.beginReadArray(FoldersKey), MostFolders);
        for (int i = 0; i < count; ++i) {
            settings.setArrayIndex(i);
            StoredFolder folder;
            for (const QString &key : settings.childKeys()) {
                folder.values.insert(key, settings.value(key));
            }
            if (!folder.path().isEmpty()) {
                stored.push_back(std::move(folder));
            }
        }
        settings.endArray();
        return stored;
    }
};

void MediaController::setFolderIsThereForTesting(std::function<bool(const std::string &path)> isThere)
{
    folderIsThereForTesting() = std::move(isThere);
}

bool MediaController::sameMusicFolder(const QString &a, const QString &b)
{
    const QString first = musicFolderPath(a);
    const QString second = musicFolderPath(b);
    return !first.isEmpty() && !second.isEmpty() && oneFolder(first.toStdString(), second.toStdString());
}

QVariantList MediaController::musicFolders() const
{
    std::map<QString, int> named;
    for (const OpenedFolder &opened : m_openedFolders) {
        if (opened.kind == FolderKind::Music) {
            ++named[QString::fromStdString(opened.folder.label).toCaseFolded()];
        }
    }
    QVariantList folders;
    for (const OpenedFolder &opened : m_openedFolders) {
        if (opened.kind != FolderKind::Music) {
            continue;
        }
        const QString name = QString::fromStdString(opened.folder.label);
        const std::filesystem::path parent = pathFromUtf8(opened.folder.mountPoint).parent_path();
        const bool twin = named[name.toCaseFolded()] > 1;
        folders << QVariantMap{{QStringLiteral("path"), qtPathFromUtf8(opened.folder.mountPoint)},
                               {QStringLiteral("name"), name},
                               {QStringLiteral("detail"), twin ? QString::fromStdString(folderLabelFor(parent, {})) : QString()},
                               {QStringLiteral("there"), opened.there}};
    }
    return folders;
}

QString MediaController::startMusicFolder() const
{
    return m_startFolderIsThere ? qtPathFromUtf8(m_startFolder) : QString();
}

QString MediaController::openMusicFolder(const QString &path)
{
    const QString wanted = musicFolderPath(path);
    if (wanted.isEmpty()) {
        return {};
    }
    const std::string folder = wanted.toStdString();
    const auto find = [this](auto same) {
        return std::find_if(m_openedFolders.begin(), m_openedFolders.end(), [&](const OpenedFolder &opened) {
            return opened.kind == FolderKind::Music && same(opened);
        });
    };
    auto known = find([&](const OpenedFolder &opened) { return opened.folder.mountPoint == folder; });
    if (known == m_openedFolders.end()) {
        // A folder just chosen, so it answers: one that is listed already
        // is not asked here.
        const std::string real = realFolder(folder).value_or(std::string());
        known = find([&](const OpenedFolder &opened) {
            return oneFolder(opened.folder.mountPoint, folder) || oneFolder(opened.real, real);
        });
        if (known == m_openedFolders.end()) {
            m_openedFolders.push_back({FolderKind::Music, folderFor(folder, {}), true, real});
            known = std::prev(m_openedFolders.end());
            emit musicFoldersChanged();
        }
    }
    storeFolder(*known);
    openSeabassSettings().setValue(LastMusicKey, QString::fromStdString(known->folder.mountPoint));
    askForMusicFolders();
    return qtPathFromUtf8(known->folder.mountPoint);
}

void MediaController::closeMusicFolder(const QString &path)
{
    const std::string folder = musicFolderPath(path).toStdString();
    const auto closed = std::find_if(m_openedFolders.begin(), m_openedFolders.end(), [&](const OpenedFolder &opened) {
        return opened.kind == FolderKind::Music && oneFolder(opened.folder.mountPoint, folder);
    });
    if (closed != m_openedFolders.end()) {
        forgetFolder(*closed);
        if (closed->folder.mountPoint == m_startFolder) {
            m_startFolder.clear();
            m_startFolderIsThere = false;
            emit startMusicFolderChanged();
        }
        m_openedFolders.erase(closed);
        emit musicFoldersChanged();
    }
}

void MediaController::askForMusicFolders()
{
    for (const OpenedFolder &opened : m_openedFolders) {
        if (opened.kind != FolderKind::Music) {
            continue;
        }
        const std::string path = opened.folder.mountPoint;
        auto &asks = m_folderAsks[path];
        if (!asks) {
            asks = std::make_unique<LatestAnswer<FolderAnswer>>(
                this, AskKind::Folders, [this, path](FolderAnswer &&real) { onFolderAnswer(path, real); });
        }
        // Never on this thread: a network drive that does not answer takes
        // its time, and neither the window nor closing it waits for that.
        asks->ask([path, forTesting = folderIsThereForTesting()]() -> FolderAnswer {
            if (forTesting) {
                return forTesting(path) ? FolderAnswer(path) : std::nullopt;
            }
            return realFolder(path);
        });
    }
}

void MediaController::onFolderAnswer(const std::string &path, const FolderAnswer &real)
{
    for (OpenedFolder &opened : m_openedFolders) {
        if (opened.kind != FolderKind::Music || opened.folder.mountPoint != path) {
            continue;
        }
        if (real) {
            opened.real = *real;
        }
        if (path == m_startFolder && m_startFolderIsThere != real.has_value()) {
            m_startFolderIsThere = real.has_value();
            emit startMusicFolderChanged();
        }
        if (opened.there != real.has_value()) {
            opened.there = real.has_value();
            emit musicFoldersChanged();
        }
        return;
    }
}

void MediaController::loadOpenedFolders()
{
    // openSeabassSettings, never a default-constructed QSettings: this app
    // sets no organizationName/applicationName, so that would be a
    // different store than every other setting here, and the opened folders
    // would silently fail to persist.
    // Nothing is scanned or existence-checked here: that is asked on
    // threads of their own, and a folder on a share that is slow or absent
    // at startup must not hold up construction.
    QSettings settings = openSeabassSettings();
    // What was kept before there was a list: the one folder with a library,
    // which Seabass 1.0 still writes, and the last folder with music.
    const QString library = settings.value(OldLibraryKey + QStringLiteral("/path")).toString();
    if (!library.isEmpty()) {
        storeFolder({FolderKind::Library,
                     folderFor(library.toStdString(), settings.value(OldLibraryKey + QStringLiteral("/label")).toString()),
                     true,
                     {}});
    }
    const QString music = musicFolderPath(settings.value(OldMusicKey).toString());
    if (!music.isEmpty()) {
        storeFolder({FolderKind::Music, folderFor(music.toStdString(), {}), true, {}});
        settings.setValue(LastMusicKey, music);
        settings.remove(OldMusicKey);  // only now, with the list written
    }
    for (const StoredFolder &stored : StoredFolder::read(settings)) {
        application::DetectedStick folder = folderFor(stored.path().toStdString(), stored.label());
        if (stored.is(LibraryKind)) {
            setOpenedLibrary(std::move(folder));
        } else if (stored.is(MusicKind)
                   && std::none_of(m_openedFolders.begin(), m_openedFolders.end(),
                                   [&](const OpenedFolder &opened) { return stored.is(opened); })) {
            m_openedFolders.push_back({FolderKind::Music, std::move(folder), true, {}});
        }
    }
    const std::string last = settings.value(LastMusicKey).toString().toStdString();
    if (std::any_of(m_openedFolders.begin(), m_openedFolders.end(), [&](const OpenedFolder &opened) {
            return opened.kind == FolderKind::Music && opened.folder.mountPoint == last;
        })) {
        m_startFolder = last;  // whether it is there is asked with the others
    }
}

void MediaController::changeStoredFolders(const std::function<void(std::vector<StoredFolder> &)> &change)
{
    // Another Seabass has its turn first. It takes moments: past that, what
    // it writes just now may be lost, and this window is not held up.
    const QString lockFile = pathToQString(infrastructure::local::appDataDirectory() / "music-folders.lock");
    QDir().mkpath(QFileInfo(lockFile).absolutePath());
    QLockFile lock(lockFile);
    if (!lock.tryLock(1000)) {
        qWarning("The list of open folders is held by another Seabass, and is changed all the same.");
    }
    QSettings settings = openSeabassSettings();  // see loadOpenedFolders()
    settings.sync();
    const std::vector<StoredFolder> before = StoredFolder::read(settings);
    std::vector<StoredFolder> stored = before;
    change(stored);
    if (stored == before) {
        return;
    }
    settings.remove(FoldersKey);
    settings.beginWriteArray(FoldersKey, static_cast<int>(stored.size()));
    for (std::size_t i = 0; i < stored.size(); ++i) {
        settings.setArrayIndex(static_cast<int>(i));
        for (auto value = stored[i].values.cbegin(); value != stored[i].values.cend(); ++value) {
            settings.setValue(value.key(), value.value());
        }
    }
    settings.endArray();
    settings.sync();  // before the lock goes
}

void MediaController::storeFolder(const OpenedFolder &opened)
{
    changeStoredFolders([&](std::vector<StoredFolder> &stored) {
        const bool library = opened.kind == FolderKind::Library;
        if (library) {
            // One at a time.
            std::erase_if(stored, [&](const StoredFolder &folder) { return folder.is(LibraryKind) && !folder.is(opened); });
        }
        auto entry = std::find_if(stored.begin(), stored.end(), [&](const StoredFolder &folder) { return folder.is(opened); });
        if (entry == stored.end()) {
            entry = stored.insert(stored.end(), StoredFolder{});
        }
        entry->values.insert(QStringLiteral("kind"), library ? LibraryKind : MusicKind);
        entry->values.insert(QStringLiteral("path"), QString::fromStdString(opened.folder.mountPoint));
        entry->values.insert(QStringLiteral("label"), QString::fromStdString(opened.folder.label));
    });
    if (opened.kind == FolderKind::Library) {
        openSeabassSettings().remove(OldLibraryKey);  // it would win at the next start
    }
}

void MediaController::forgetFolder(const OpenedFolder &opened)
{
    changeStoredFolders([&](std::vector<StoredFolder> &stored) {
        std::erase_if(stored, [&](const StoredFolder &folder) { return folder.is(opened); });
    });
}

QString MediaController::libraryIdForMountPoint(const QString &mountPoint) const
{
    auto identity = lastKnownIdentity(mountPoint.toStdString());
    return identity ? QString::fromStdString(identity->libraryId()) : QString();
}

bool MediaController::reportedFixedForMountPoint(const QString &mountPoint) const
{
    if (mountPoint.isEmpty()) {
        return false;
    }
    // Compared as paths: a page's mount point is forward-slash, the
    // stick's native, and on Windows the two are different strings.
    const auto wanted = pathFromUtf8(mountPoint.toStdString()).lexically_normal();
    for (const auto &stick : m_model.sticks()) {
        if (!stick.mountPoint.empty() && pathFromUtf8(stick.mountPoint).lexically_normal() == wanted) {
            return stick.reportedFixed;
        }
    }
    return false;
}

bool MediaController::pathIsPresent(const QString &path) const
{
    if (path.isEmpty()) {
        return true;  // nothing referenced, so nothing missing
    }
    // Paths, not strings: a page's path is forward-slash and a mount point
    // is native, which on Windows are different strings for one drive.
    const std::string wanted = path.toStdString();
    for (const auto &stick : m_model.sticks()) {
        if (application::pathIsAtOrUnder(wanted, stick.mountPoint)) {
            return true;
        }
    }
    return false;
}

QString MediaController::stickLabelForPath(const QString &path) const
{
    const std::string wanted = path.toStdString();  // compared as in pathIsPresent()
    for (const auto &stick : m_model.sticks()) {
        if (application::pathIsAtOrUnder(wanted, stick.mountPoint)) {
            return QString::fromStdString(stick.label);
        }
    }
    return {};
}

std::optional<application::DetectedStick> MediaController::stickForLibraryId(const QString &libraryId) const
{
    const std::string id = libraryId.toStdString();
    const application::DetectedStick *unmounted = nullptr;
    for (const application::DetectedStick &stick : m_model.sticks()) {
        if (stick.identity.libraryId() != id) {
            continue;
        }
        if (stick.mounted) {
            return stick;
        }
        if (!unmounted) {
            unmounted = &stick;
        }
    }
    if (unmounted) {
        return *unmounted;
    }
    return std::nullopt;
}

std::optional<application::StickIdentity> MediaController::lastKnownIdentity(const std::string &mountPoint) const
{
    // The mount point asked about is usually a page's forward-slash one
    // and the list keeps the native spelling, so they are compared as
    // paths. The exact spelling still wins first: samePath also folds
    // case, and two sticks labelled "usb" and "USB" can both be mounted
    // on Linux.
    for (const bool exact : {true, false}) {
        for (const application::DetectedStick &stick : m_model.sticks()) {
            if (stick.mounted
                && (exact ? stick.mountPoint == mountPoint : application::samePath(stick.mountPoint, mountPoint))) {
                return stick.identity;
            }
        }
    }
    for (const bool exact : {true, false}) {
        for (const auto &[known, identity] : m_lastKnownByMountPoint) {
            if (exact ? known == mountPoint : application::samePath(known, mountPoint)) {
                return identity;
            }
        }
    }
    return std::nullopt;
}

// Every stick with a filesystem and no mount point becomes a candidate
// (except on macOS, which mounts sticks itself; see below), except one the
// user ejected here or one that already failed; both
// forget their exemption once the stick is gone, so re-inserting it
// mounts it again.
void MediaController::queueAutoMounts()
{
    QSet<QString> present;
    QSet<QString> queuedOrBusy;
    for (const PendingTask &task : m_taskQueue) {
        queuedOrBusy.insert(task.devicePath);
    }
    if (m_busy) {
        queuedOrBusy.insert(m_busyTask.devicePath);
    }
    for (const application::DetectedStick &stick : m_model.sticks()) {
        const QString devicePath = QString::fromStdString(stick.devicePath);
        if (devicePath.isEmpty()) {
            continue;
        }
        present.insert(devicePath);
        const QString label = QString::fromStdString(stick.label);
        const auto failedWith = m_autoMountFailed.constFind(devicePath);
        if (failedWith != m_autoMountFailed.constEnd()) {
            if (failedWith.value() == label) {
                continue;  // the same filesystem that would not mount
            }
            // A different label on the same path is a different
            // filesystem: a format, or a swap. Worth one more try.
            m_autoMountFailed.remove(devicePath);
        }
        if (stick.mounted || stick.hasNoFilesystem || queuedOrBusy.contains(devicePath)
            || m_userUnmounted.contains(devicePath)) {
            continue;
        }
        // macOS mounts a removable stick by itself, a second or so after it
        // appears -- after a filesystem check, when the stick was pulled out of
        // a player without ejecting, which can take much longer. An automatic
        // mount of our own could only race that one, and "diskutil mount" says
        // yes to a volume the system mounted meanwhile, so the stick was
        // counted as Seabass's and ejected when Seabass quit. A stick that
        // stays unmounted (one ejected here, or unmounted in Disk Utility) is
        // mounted from its row, as ever.
        // Only the mount is skipped: forgetting sticks that are gone, below,
        // still runs.
#ifndef Q_OS_MACOS
        enqueue(devicePath, true, true, false);
#endif
    }
    for (QSet<QString> *set : {&m_userUnmounted, &m_mountedByUs}) {
        for (auto it = set->begin(); it != set->end();) {
            it = present.contains(*it) ? std::next(it) : set->erase(it);
        }
    }
    for (auto it = m_autoMountFailed.begin(); it != m_autoMountFailed.end();) {
        it = present.contains(it.key()) ? std::next(it) : m_autoMountFailed.erase(it);
    }
    m_taskQueue.erase(std::remove_if(m_taskQueue.begin(), m_taskQueue.end(),
                                     [&](const PendingTask &t) { return !present.contains(t.devicePath); }),
                      m_taskQueue.end());
}

QString MediaController::labelOf(const QString &devicePath) const
{
    for (const application::DetectedStick &stick : m_model.sticks()) {
        if (QString::fromStdString(stick.devicePath) == devicePath) {
            return QString::fromStdString(stick.label);
        }
    }
    return {};
}

void MediaController::mountStick(const QString &devicePath)
{
    m_userUnmounted.remove(devicePath);
    m_autoMountFailed.remove(devicePath);
    enqueue(devicePath, true, false, true);
}

QString MediaController::mountPointOf(const QString &devicePath) const
{
    const std::string device = devicePath.toStdString();
    for (const application::DetectedStick &stick : m_model.sticks()) {
        if (stick.devicePath == device) {
            return QString::fromStdString(stick.mountPoint);
        }
    }
    return {};
}

QString MediaController::ejectRefusalFor(const QString &devicePath) const
{
    const QString mountPoint = m_ejectGuard ? mountPointOf(devicePath) : QString();
    return mountPoint.isEmpty() ? QString() : m_ejectGuard(mountPoint);
}

void MediaController::unmountStick(const QString &devicePath)
{
    // A stick Seabass is writing to stays: unmounting it would cut the
    // write off halfway (the registry's guard says which write and what to
    // do). Before anything is queued or remembered as asked for.
    if (const QString refusal = ejectRefusalFor(devicePath); !refusal.isEmpty()) {
        setErrorMessage(refusal);
        return;
    }
    m_userUnmounted.insert(devicePath);
    enqueue(devicePath, false, false, true);
}

void MediaController::enqueue(const QString &devicePath, bool mount, bool automatic, bool priority)
{
    m_taskQueue.erase(std::remove_if(m_taskQueue.begin(), m_taskQueue.end(),
                                     [&](const PendingTask &t) { return t.devicePath == devicePath; }),
                      m_taskQueue.end());
    const PendingTask task{devicePath, mount, automatic};
    if (priority) {
        m_taskQueue.prepend(task);
    } else {
        m_taskQueue.append(task);
    }
    processQueue();
}

void MediaController::processQueue()
{
    QString refused;
    while (!m_busy && !m_taskQueue.isEmpty()) {
        const PendingTask task = m_taskQueue.takeFirst();
        // An eject that waited its turn: a save may have started on its
        // stick meanwhile. Refused then as unmountStick() refuses it, and
        // the queue goes on.
        if (!task.mount) {
            if (const QString refusal = ejectRefusalFor(task.devicePath); !refusal.isEmpty()) {
                m_userUnmounted.remove(task.devicePath);
                refused = refusal;
                continue;
            }
        }
        startTask(task);
    }
    // After startTask(), which clears the last task's words.
    if (!refused.isEmpty()) {
        setErrorMessage(refused);
    }
}

void MediaController::startTask(const PendingTask &task)
{
    setErrorMessage({});
    m_busy = true;
    m_busyTask = task;
    emit busyChanged();
    // Not on the global pool, whose threads the end of the process waits for
    // without a limit: a drive that does not answer would hold it (#637).
    if (task.mount) {
        m_watcher.setFuture(runRead([devicePath = task.devicePath] { return runMediaTask(true, devicePath); }));
    } else {
        m_watcher.setFuture(runRead([mountPoint = mountPointOf(task.devicePath).toStdString(), devicePath = task.devicePath] {
            return runEject(mountPoint, devicePath);
        }));
    }
}

void MediaController::onTaskFinished()
{
    QString thrown;
    MediaTaskResult result = takeResult(m_watcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    const PendingTask task = m_busyTask;
    m_busy = false;
    m_busyTask = {};
    if (task.mount) {
        if (result.success && result.mountedHere) {
            m_mountedByUs.insert(task.devicePath);
        } else if (!result.success && task.automatic) {
            m_autoMountFailed.insert(task.devicePath, labelOf(task.devicePath));
        }
    } else if (result.success) {
        m_mountedByUs.remove(task.devicePath);
    }
    // An automatic mount is Seabass being helpful, not something the user
    // asked for, so its failure is not the user's problem to read. It is
    // also the one that loses a race with a format: while mkfs is running
    // the partition is briefly not a mountable filesystem, and udisks says
    // so in words that land on screen as though something were wrong with
    // the stick. The failure is still remembered, and the row still shows
    // the stick as unmounted with a Mount button that reports properly.
    // An eject a named program refused gets a dialog saying which program
    // to close (EjectHeldDialog), not a line of the system's own words.
    const bool held = !task.mount && !result.success && !result.heldBy.isEmpty();
    if (held) {
        setEjectHeld(task.devicePath, labelOf(task.devicePath), result.heldBy, result.heldByDjSoftware);
    } else if (!task.automatic || result.success) {
        setErrorMessage(result.errorMessage);
    }
    emit busyChanged();
    detect();
    processQueue();
}

void MediaController::setEjectHeld(const QString &devicePath, const QString &label, const QString &holder,
                                   bool djSoftware)
{
    m_ejectHeldDevicePath = devicePath;
    m_ejectHeldLabel = label;
    m_ejectHeldBy = holder;
    m_ejectHeldByDjSoftware = djSoftware;
    emit ejectHeldChanged();
}

bool MediaController::ejectHeldStickHas(const QString &path) const
{
    const QString mountPoint = mountPointOf(m_ejectHeldDevicePath);
    return !mountPoint.isEmpty() && application::pathIsAtOrUnder(path.toStdString(), mountPoint.toStdString());
}

void MediaController::retryHeldEject()
{
    const QString devicePath = m_ejectHeldDevicePath;
    setEjectHeld({}, {}, {}, false);
    if (!devicePath.isEmpty()) {
        unmountStick(devicePath);
    }
}

void MediaController::dismissHeldEject()
{
    setEjectHeld({}, {}, {}, false);
}

void MediaController::setMediaTaskForTesting(std::function<MediaTaskResult(bool, const QString &)> task)
{
    std::lock_guard<std::mutex> lock(standInMediaTask().mutex);
    standInMediaTask().task = std::move(task);
}

void MediaController::noteEjectHeldForTesting(const QString &devicePath, const QString &label, const QString &holder,
                                              bool djSoftware)
{
    setEjectHeld(devicePath, label, holder, djSoftware);
}

void MediaController::unmountOwnMounts()
{
    if (m_ownMountsReleased) {
        return;
    }
    m_ownMountsReleased = true;
    m_taskQueue.clear();
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(releaseMountsWithinMs.load());
    const auto ended = [until](const auto &future) {
        while (!future.isFinished()) {
            if (std::chrono::steady_clock::now() >= until) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    };
    if (!ended(m_watcher.future())) {
        qWarning("Quitting: a mount or an eject that does not end is left to itself.");
    }
    // Each on a thread of its own, so that one that hangs keeps no other
    // mounted. No drive but these is asked anything (#637).
    std::vector<QFuture<bool>> releases;
    for (const QString &devicePath : std::as_const(m_mountedByUs)) {
        releases.push_back(runRead([devicePath] {
            releaseOwnMount(devicePath);
            return true;
        }));
    }
    for (const QFuture<bool> &release : releases) {
        if (!ended(release)) {
            qWarning("Quitting: a stick Seabass mounted did not answer and may stay mounted.");
            break;
        }
    }
    m_mountedByUs.clear();
}

void MediaController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

}  // namespace seabass::gui
