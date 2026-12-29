// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <QAbstractListModel>
#include <QFutureWatcher>
#include <QHash>
#include <QSet>
#include <QVector>
#include <QObject>
#include <QQmlEngine>
#include <QTimer>
#include <QVariantList>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/removable_media_locator.hpp"
#include "application/ports/removable_media_monitor.hpp"
#include "application/ports/removable_media_mounter.hpp"
#include "domain/stick_trouble.hpp"
#include "gui/latest_answer.hpp"
#include "domain/stick_speed_advice.hpp"
#include "domain/stick_write_speed.hpp"

namespace seabass::gui
{

// Read-only Qt list model over the sticks MediaController last detected.
// One row per DetectedStick.
class DetectedStickListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by MediaController; not constructible from QML")
    Q_PROPERTY(int count READ rowCount NOTIFY countsChanged)
    // Rows that are actual removable media, i.e. not an opened folder or
    // a browsed stick backup. "Is a stick plugged in?" is a different
    // question from "is anything in the list?", and the first page asks
    // the first one: a folder someone opened is not a reason to hide the
    // tools that exist for when no stick is present.
    Q_PROPERTY(int removableCount READ removableCount NOTIFY countsChanged)

public:
    enum Roles {
        LabelRole = Qt::UserRole + 1,
        MountPointRole,
        DevicePathRole,
        MountedRole,
        HasRekordboxRole,
        HasEngineRole,
        RekordboxPathRole,
        EnginePathRole,
        IsSdCardRole,
        // True for a library opened from an ordinary directory rather
        // than found on removable media: the list still shows it, but
        // there is nothing to mount, eject, format or benchmark.
        IsFolderRole,
        // See DetectedStick::isBrowsedBackup: a folder row whose catalogs
        // were extracted from a stick backup. Read-only; the write cards
        // are withheld for it.
        IsBrowsedBackupRole,
        // See application::StickIdentity. libraryId is the key every
        // edit-mode/lock feature uses for "this library"; identityStrength
        // ("hardware"/"filesystem"/"weak"/"none") says how trustworthy
        // "the same stick" answers are.
        LibraryIdRole,
        HardwareSerialRole,
        IdentityStrengthRole,
        // The whole disk's capacity, already carried by DetectedStick for
        // the Format feature, so showing it costs no extra I/O in a model
        // refresh that runs on every replug.
        CapacityBytesRole,
        // Whether pulling the DEVICE out now is safe -- not merely
        // whether this row's own partition is unmounted. Computed across
        // the model because a stick can carry more than one partition
        // (the locator emits a row per partition, utility partitions
        // included) and the card makes an affirmative safety claim: with
        // a sibling partition still mounted and being written, "OK to
        // unplug" on this row would be a lie that costs a save.
        SafeToUnplugRole,
        // Whether OneLibrary's exportLibrary.db sits beside export.pdb, so
        // the stick card can name every catalog on the stick.
        HasOneLibraryRole,
        // Whether a Denon player will offer to import the rekordbox library
        // over the Engine one (export.pdb moved on since the player last
        // imported it; engine_import_state.hpp). Accepting that replaces
        // the Engine side, so the stick card says "Sync Needed": a save on
        // Sync Cue Points levels the two. Read by the stick's engine-update
        // request (see EngineUpdateRole), never in data(), which runs per
        // binding evaluation: 24 bytes of the pdb and one Engine row.
        SyncNeededRole,
        // Whether the filesystem is mounted read-only -- what a stick
        // looks like after the kernel found damage on it (typically an
        // unclean unplug). Every card that writes is greyed out for such
        // a stick and points at Library Health, which can run the repair:
        // offering a save that the kernel will refuse teaches nothing.
        ReadOnlyRole,
        // What Sync after Rekordbox Export would do for this stick, for
        // the stick card's badge: "" (nothing, or not known yet), "cues"
        // (without a record, the player would offer its import) or "library" (rekordbox
        // changed tracks, playlists or ratings Engine has not caught up
        // with). application::summarizeEngineUpdate decides, on the
        // Tracks stage the backup advisor reads on insert anyway, in one
        // request per stick (MediaController::requestEngineUpdate); this
        // model only holds the answer.
        EngineUpdateRole,
        // A library file is on the stick but the system would not let
        // Seabass open it (DetectedStick::libraryAccessDenied):
        // hasRekordbox and hasEngine stay false, and the card says why.
        LibraryAccessDeniedRole,
        // The drive has not answered since it came (#637): what is on it is
        // not known, which is not "no library". One that answered before
        // keeps its row as it was.
        UnansweredRole,
        // "Writes slowly": saves in the port the stick is in now lately
        // write at half that port's usual speed or less
        // (domain::slowWriteWarningFor). A map with nowMBps, wasMBps,
        // untilMonth and, when another port still wrote fast, otherMBps
        // (MediaController::slowWriteBadge); empty for no warning. Read
        // by the stick's slow-write request, never in data().
        SlowWriteRole,
        // What keeps the stick from being written to (#364):
        // "" (nothing, or not known yet), "switch", "filesystem" or "worn"
        // (domain::StickTrouble). Read by the stick's trouble request.
        TroubleRole,
        // The mounted filesystem's own size and free space, for the stick
        // card's free-space line (fs::space on the mount point). Both 0 when not
        // known: unmounted, a folder, the query failed, or no reading has
        // landed yet. Read on a worker thread, once per refresh and after
        // a save (refreshFreeSpace), never in data() and never on the GUI
        // thread: a stick that stopped answering holds the query for as
        // long as the kernel keeps retrying, and the window with it.
        FreeBytesRole,
        TotalBytesRole,
        // Whether readOnly is an answer yet. The flag comes with the same
        // reading as the free space, off the GUI thread; until it lands
        // (and after a reading that failed) readOnly says false and this
        // says false too, and nothing that writes may take that for
        // "writable". An unmounted stick is known at once: nothing to ask.
        ReadOnlyKnownRole,
    };

    // What one stick's engine-update request found: the two roles above.
    struct EngineUpdateStatus
    {
        QString engineUpdate;
        bool syncNeeded = false;
    };

    explicit DetectedStickListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // The whole row as a plain object, for QML call sites that need more
    // than one field for a specific row at once (e.g. "the currently
    // selected stick's rekordboxPath and enginePath together") rather
    // than binding a delegate to individual roles. Empty map for an
    // out-of-range row.
    Q_INVOKABLE QVariantMap get(int row) const;

    void setSticks(std::vector<application::DetectedStick> sticks);
    // Says every row's `role` may read differently now, without a reset:
    // for a role looked up when asked, after what it looks at changed.
    void refreshRole(int role);
    // Asks every mounted stick for its free space and its read-only
    // flag again; the rows where either moved tell the view once their
    // reading lands. After a save.
    void refreshFreeSpace();
    // True while a reading is still out.
    bool readingsPending() const { return !m_readingPending.empty(); }
    // What one reading of a mounted stick's filesystem says: its size,
    // what is free (both 0 for unknown), whether it is mounted
    // read-only, whether that last question got an answer at all (a
    // failing stick answers the first two and not this one: then
    // readOnly says nothing, and the row stays "not known"), and whether
    // the stick carries a OneLibrary export.
    struct StickReading
    {
        qulonglong totalBytes = 0;
        qulonglong freeBytes = 0;
        bool readOnly = false;
        bool readOnlyRead = true;
        bool hasOneLibrary = false;
    };
    // What answers that for a stick, in place of the filesystem's own
    // answer: a test's way to move the numbers, or to hold them. Called
    // on a worker thread.
    using StickReader = std::function<StickReading(const application::DetectedStick &)>;
    void setStickReader(StickReader reader);
    // The request's answer for the stick mounted at `mountPoint`: stored,
    // and that row's two roles say so. forget drops it, for a stick gone.
    void setEngineUpdateStatus(const std::string &mountPoint, EngineUpdateStatus status);
    void forgetEngineUpdateStatus(const std::string &mountPoint);
    bool hasEngineUpdateStatus(const std::string &mountPoint) const { return m_engineUpdate.count(mountPoint) != 0; }
    // The slow-write request's answer for the stick at `mountPoint` (an
    // empty map for none): stored, and that row's SlowWriteRole says so.
    void setSlowWrite(const std::string &mountPoint, QVariantMap badge);
    void forgetSlowWrite(const std::string &mountPoint) { m_slowWrite.erase(mountPoint); }
    bool hasSlowWrite(const std::string &mountPoint) const { return m_slowWrite.count(mountPoint) != 0; }
    // The trouble request's answer, as the slow-write one's.
    void setTrouble(const std::string &mountPoint, const QString &trouble);
    void forgetTrouble(const std::string &mountPoint) { m_trouble.erase(mountPoint); }
    bool hasTrouble(const std::string &mountPoint) const { return m_trouble.count(mountPoint) != 0; }
    const std::vector<application::DetectedStick> &sticks() const { return m_sticks; }
    int removableCount() const;

signals:
    void countsChanged();
    // A reading found the stick there read-only, or writable again.
    void readOnlyRead(const QString &mountPoint);

private:
    std::vector<application::DetectedStick> m_sticks;
    // Parallel to m_sticks: what the row's last reading said, so a
    // delegate reading the role pays no statvfs(), and whether a reading
    // has said it yet for where the stick is mounted now.
    std::vector<bool> m_readOnly;
    std::vector<bool> m_readOnlyKnown;
    // Also parallel: whether the last reading found a OneLibrary export
    // on the stick. Read with the rest, off the GUI thread: data() asks
    // the filesystem nothing.
    std::vector<bool> m_hasOneLibrary;
    // Also parallel to m_sticks: {total, free} bytes, {0, 0} when unknown.
    std::vector<std::pair<qulonglong, qulonglong>> m_space;
    StickReader m_stickReader;
    // The mounts (rowKey and mount point) with a reading out, and
    // whether to ask again when it lands. One reading per mount at a
    // time: a stick that never answers holds one thread, however often
    // it is asked, and does not hold up the same stick mounted elsewhere.
    std::map<std::string, bool> m_readingPending;
    void requestReading(const application::DetectedStick &stick);
    // answered false: the reading failed, and says nothing.
    void applyReading(const std::string &key, const std::string &mountPoint, StickReading reading, bool answered);
    // By mount point, filled by MediaController's requests.
    std::map<std::string, EngineUpdateStatus> m_engineUpdate;
    std::map<std::string, QVariantMap> m_slowWrite;
    std::map<std::string, QString> m_trouble;
};

template <typename Result>
class AsyncRequest;

// What one engine-update request read, built on its worker thread from
// plain paths (MediaController::readEngineUpdate).
struct EngineUpdateReading
{
    QString engineUpdate;  // application::engineUpdateNeedName
    bool syncNeeded = false;
    // Why engineUpdate is "" although it may not be: a damaged baseline,
    // an unreadable catalog. syncNeeded still holds the counter test.
    QString error;
    // Whether the LibraryCatalogCache was asked at all: not for a stick
    // whose baseline is current, which is the answer with nothing to read.
    bool readCatalogs = false;
};

// Wraps RemovableMediaLocator for QML: detects USB sticks (mounted or not),
// exposed as `sticks`, and auto-refreshes on udev hotplug events via
// RemovableMediaMonitor. Source-selection entry point for every other
// controller.
//
// A stick that shows up with a filesystem but no mount point is mounted
// automatically (at startup and on insertion), so what is on it can be
// read and shown right away instead of every page saying "not mounted".
// Every mount Seabass performed itself -- automatic or via the row's
// mount button -- is remembered and unmounted again when the app quits;
// a stick the desktop had already mounted is left alone. A stick the
// user ejected from the list is not re-mounted until it is re-inserted,
// and one whose mount fails is not retried until then either.
// Result of a background mount/unmount task -- see MediaController::
// mountStick()/unmountStick(). Built entirely on a worker thread, no
// access to the controller itself.
struct MediaTaskResult
{
    bool success = false;
    // A mount that Seabass itself performed, as opposed to one that found
    // the stick already mounted: only these are unmounted on quit.
    bool mountedHere = false;
    QString errorMessage;
    // An eject refused because a program holds the stick: which one, and
    // whether it is DJ software that keeps it as long as it runs.
    QString heldBy;
    bool heldByDjSoftware = false;
};

class MediaController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(seabass::gui::DetectedStickListModel *sticks READ sticksModel CONSTANT)
    // True until the drives have been asked once and answered, so a list that is empty only because the
    // first walk is still out (a stick that does not answer, #285) is not shown as "No USB stick".
    Q_PROPERTY(bool listing READ listing NOTIFY listingChanged)
    // The music folders opened (openMusicFolder), in the order they were:
    // {path, name, detail, there}. `detail` is the folder they are in,
    // where two have the same name.
    Q_PROPERTY(QVariantList musicFolders READ musicFolders NOTIFY musicFoldersChanged)
    // The one of them that was opened last when Seabass was closed, once it
    // has answered that it is there; empty until then, and when it was closed
    // or is gone.
    Q_PROPERTY(QString startMusicFolder READ startMusicFolder NOTIFY startMusicFolderChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString busyDevicePath READ busyDevicePath NOTIFY busyChanged)
    // The task in flight is an unmount, for the "still writing" label.
    Q_PROPERTY(bool busyIsUnmount READ busyIsUnmount NOTIFY busyChanged)
    // An eject a program refused, for the dialog that says which program
    // to close: empty heldBy when there is none to show.
    Q_PROPERTY(QString ejectHeldBy READ ejectHeldBy NOTIFY ejectHeldChanged)
    Q_PROPERTY(bool ejectHeldByDjSoftware READ ejectHeldByDjSoftware NOTIFY ejectHeldChanged)
    Q_PROPERTY(QString ejectHeldLabel READ ejectHeldLabel NOTIFY ejectHeldChanged)

public:
    explicit MediaController(QObject *parent = nullptr);
    ~MediaController() override;

    DetectedStickListModel *sticksModel() { return &m_model; }
    QString errorMessage() const { return m_errorMessage; }
    bool busy() const { return m_busy; }
    // Which stick's devicePath mount/unmount is in flight -- lets a row's
    // own delegate show a spinner instead of the eject icon for just the
    // stick actually being acted on, not every row.
    QString busyDevicePath() const { return m_busyTask.devicePath; }
    bool busyIsUnmount() const { return m_busy && !m_busyTask.mount; }

    QString ejectHeldBy() const { return m_ejectHeldBy; }
    bool ejectHeldByDjSoftware() const { return m_ejectHeldByDjSoftware; }
    QString ejectHeldLabel() const { return m_ejectHeldLabel; }
    // Whether `path` is on the stick whose eject was held.
    Q_INVOKABLE bool ejectHeldStickHas(const QString &path) const;
    // The held eject's dialog: ask again, or let it be.
    Q_INVOKABLE void retryHeldEject();
    Q_INVOKABLE void dismissHeldEject();
    // Test seam: runs in place of the real mount or unmount (on the task's
    // thread) while set, so a test can hold a task or count which ran.
    static void setMediaTaskForTesting(std::function<MediaTaskResult(bool mount, const QString &devicePath)> task);
    // Test seam: runs before a stick is asked for its own root, on the thread
    // of that look.
    static std::function<void()> &stickRootAskedForTesting();
    // How long quitting waits for the sticks Seabass mounted to be unmounted
    // (#637). One that takes longer is left mounted, or its unmount goes on
    // without Seabass. Tests change it.
    static inline std::atomic<int> releaseMountsWithinMs{10000};
    // Test seam: as though an eject of `devicePath` was just refused by
    // `holder`.
    Q_INVOKABLE void noteEjectHeldForTesting(const QString &devicePath, const QString &label, const QString &holder,
                                             bool djSoftware);

    // Asks the drives again: on a thread of their own, the answer applied here when it comes (#285), so a
    // stick that does not answer cannot hold the window up. What a plug-in, a pull, a finished mount or
    // eject and a write that changed a stick start. Asks made while one is out give one more run.
    Q_INVOKABLE void detect();
    bool listing() const { return m_listing; }
    void detectInBackground();
    // As detect(), the answer in place before it returns: for what must have the list at once (the
    // constructor, opening and closing a folder) and for tests. It walks the drives on the calling thread.
    Q_INVOKABLE void detectNow();
    // Re-asks every stick row whether the player would offer the rekordbox
    // import (DetectedStickListModel::SyncNeededRole); after a save.
    // Also restarts every stick's engine-update request (EngineUpdateRole):
    // the save may have recorded a baseline or moved either catalog.
    Q_INVOKABLE void refreshSyncNeeded();

    // Where "Writes slowly" comes from: the stick's write speed history in
    // the port it is in now (gui/edit/stick_write_costs.hpp), which needs
    // the edit library, so the edit session registry hands it in. Until
    // then, and for a stick the lookup knows nothing of, no badge. Setting
    // it asks every listed stick.
    using SlowWriteLookup =
        std::function<domain::StickSpeedAnswer(const std::string &stickRoot, const std::string &stickLabel)>;
    void setSlowWriteLookup(SlowWriteLookup lookup);
    // What is wrong with a stick that takes no writes
    // (gui/edit/stick_trouble_notes.hpp), handed in the same way. Called
    // on a worker thread. Asked on insert, after a save, and when the
    // stick turns read-only or back.
    using StickTroubleLookup =
        std::function<domain::StickTrouble(const std::string &stickRoot, const std::string &stickLabel, bool isSdCard)>;
    void setStickTroubleLookup(StickTroubleLookup lookup);
    // The role's word for it. Public for tests.
    static QString troubleWord(domain::StickTrouble trouble);
    // The badge's numbers: MB/s with one decimal place, and the month the
    // stick last wrote at its usual speed in this port ("November", with
    // the year when that is not `currentYear`: "November 2025"). Public
    // for tests.
    static QVariantMap slowWriteBadge(const domain::SlowWriteWarning &warning, int currentYear);
    // The advice's badge (#351): "advice" is "slowStick", "usbTwoStick" or
    // "slowPort", "adviceMBps" what the saves wrote at (one decimal place);
    // empty for none. Public for tests.
    static QVariantMap speedAdviceBadge(domain::StickSpeedAdvice advice, double medianBytesPerSec);
    // How often a listed stick's export.pdb and m.db are stat'ed for a
    // change made outside Seabass while it stays mounted (rekordbox
    // exported onto it, a player wrote m.db): a change restarts that
    // stick's request, as refreshSyncNeeded() does after a save.
    static constexpr int CatalogStampIntervalMs = 5000;
    // How long the constructor waits for the first walk of the drives before it shows the window without it.
    static constexpr std::chrono::milliseconds FirstAnswerWait{300};

    // The engine-update request's work, on a worker thread: the counter
    // test, the baseline's header, and only when that says the record is
    // stale or missing, the baseline and the Tracks stage of the catalogs
    // the summary needs, through LibraryCatalogCache (a hit after the
    // backup advisor's insert read; a pass in flight is waited for). Then
    // application::summarizeEngineUpdate. Public for tests.
    static EngineUpdateReading readEngineUpdate(const std::string &rekordboxPath, const std::string &enginePath,
                                                application::CancellationToken cancel);

    // Opens an ordinary directory as a library, listed alongside any
    // detected sticks. `path` is checked for the same PIONEER/Engine
    // Library signatures a mounted stick root is (scanMountedRoot, the
    // one definition of what makes a root a library), so a restored stick
    // backup, a copy of a library on an internal disk, or a test fixture
    // all open the same way. Returns a message for the page to show, or
    // an empty string on success; opening a folder that is already open
    // is a no-op, not an error.
    //
    // Everything downstream of here already takes plain paths -- this
    // entry point was the only thing missing.
    //
    // `path` may be a file:// URL, which is what a QML FolderDialog hands
    // over; it is converted with QUrl::toLocalFile, never by stripping the
    // scheme, so a Windows path ("file:///C:/...") and a name with '#' or
    // '%' in it both survive.
    //
    // One folder at a time: opening another replaces it.
    Q_INVOKABLE QString openFolder(const QString &path);

    // openFolder() with the row's name given rather than taken from the
    // directory: a browsed backup should say which stick it came from,
    // not the hash its cache directory is named after.
    QString openFolder(const QString &path, const QString &label);

    // Forgets the folder opened with openFolder(). Nothing on disk is
    // touched; the folder is only dropped from the list, and the shared
    // open archive (a browsed backup) is released. The unsaved-changes
    // check lives in StickListPage.qml, which holds the edit registry.
    Q_INVOKABLE void closeFolder(const QString &path);

    // Open Music Folder (#553): a folder with music in it to listen to,
    // kept in the list until it is closed, over a restart too. Several can
    // be open. It needs no library and is no row of `sticks`, so nothing
    // that works on a stick or a library sees it. One that is open already
    // is only looked at again, whether it is there. Returns the path it is
    // listed by, which for a link to one that is open is that one's.
    Q_INVOKABLE QString openMusicFolder(const QString &path);
    // Takes it off the list; nothing on disk is touched.
    Q_INVOKABLE void closeMusicFolder(const QString &path);
    // Whether both name the same music folder.
    Q_INVOKABLE static bool sameMusicFolder(const QString &a, const QString &b);
    QVariantList musicFolders() const;
    QString startMusicFolder() const;
    // Asks again whether each is there, on a thread of its own.
    void askForMusicFolders();
    // Test seam: asked in place of the disk.
    static void setFolderIsThereForTesting(std::function<bool(const std::string &path)> isThere);

    // Opens a full stick backup for browsing, without unpacking it: the
    // catalogs are extracted into a cache directory (about 1% of the
    // archive's metadata; see OpenStickBackup), the analysis files stay
    // in the ZIP and are read per track, and the cache is then opened as
    // a folder library like any other. Returns a message for the page to
    // show, or an empty string on success.
    //
    // Read-only, and enforced: the row is flagged isBrowsedBackup, which
    // withholds every card that writes, and LibraryEditSession refuses to
    // stage a change against a directory carrying the backup marker. The
    // row points at the cache, never at the archive, so even a write that
    // got through could not reach the backup itself. `archivePath` may be
    // a file:// URL, as for openFolder().
    Q_INVOKABLE QString openBackup(const QString &archivePath);

    // Both run the actual mount/unmount (a real syscall/subprocess that
    // can visibly take a moment -- confirmed by this exact freeze once
    // looking like the app had hung or lost the stick) on a background
    // thread rather than blocking the UI thread the way these used to.
    // Queued rather than dropped when another mount/unmount is already
    // running: a click while the app is busy with a *different* stick
    // used to be silently ignored (the row's button was disabled system-
    // wide while anything was in flight, which reads as "does nothing"
    // -- felt often once auto-mount started running in the background).
    // A second click on the same stick before its own queued request
    // has started replaces the first (last click wins); one already
    // running can't be cancelled, so the new request runs right after it.
    Q_INVOKABLE void mountStick(const QString &devicePath);
    Q_INVOKABLE void unmountStick(const QString &devicePath);
    // Asked before an eject: given the stick mount point, why it may not
    // be ejected now (a save writing to it), or empty. The edit-session
    // registry installs it; unmountStick() refuses with its text, through
    // errorMessage, and ejects nothing.
    using EjectGuard = std::function<QString(const QString &mountPoint)>;
    void setEjectGuard(EjectGuard guard) { m_ejectGuard = std::move(guard); }
    // The refusal unmountStick(devicePath) would give now, or empty.
    QString ejectRefusalFor(const QString &devicePath) const;

    // The library id (StickIdentity::libraryId()) of the stick mounted at
    // mountPoint -- or, if no stick is mounted there right now, of the
    // stick that was last seen there. Pages hold library paths, not
    // identities, and must still resolve their session after the stick
    // has been pulled, which is what the last-seen fallback is for. Empty
    // when the mount point was never seen.
    Q_INVOKABLE QString libraryIdForMountPoint(const QString &mountPoint) const;

    // Whether the stick mounted at mountPoint is one the system does not
    // call removable media (DetectedStick::reportedFixed): a page that
    // would overwrite it asks the user to confirm it is a stick first.
    // False when nothing is mounted there.
    Q_INVOKABLE bool reportedFixedForMountPoint(const QString &mountPoint) const;

    // The library id openFolder() gives a directory: derived from the
    // canonical path, because a folder has no serial or filesystem UUID
    // of its own and the path is the only thing that stays the same
    // across restarts. Exposed for tests.
    static std::string folderLibraryId(const std::string &canonicalPath);
    std::optional<application::StickIdentity> lastKnownIdentity(const std::string &mountPoint) const;
    // The listed stick (removable or folder) whose identity has this
    // library id. The one by-id lookup, so the edit registry's call sites
    // cannot drift in what they filter on.
    //
    // A mounted row wins over an unmounted one with the same id: two rows
    // can share a weak identity (libraryId() falls back to label plus
    // capacity when there is no filesystem UUID), and only a mounted row
    // has a mount point to record in a lock cookie.
    std::optional<application::DetectedStick> stickForLibraryId(const QString &libraryId) const;

    // Is `path` still on something this controller can see?
    //
    // For a page that was opened against one stick and has no edit
    // session to notice the stick leaving: it holds a catalog path, the
    // stick it came from is either still in the list or it is not, and
    // every page's answer comes from the same place rather than from
    // each page inventing its own presence test.
    //
    // Prefix match on the mount point, with a separator, so /media/RV2
    // does not answer for /media/RV22. An empty path is "present":
    // nothing was being referenced, so nothing has gone.
    Q_INVOKABLE bool pathIsPresent(const QString &path) const;
    // The label of the stick `path` is on, for naming it in a message.
    Q_INVOKABLE QString stickLabelForPath(const QString &path) const;
    std::string mountPointFor(const application::StickIdentity &identity) const;

signals:
    void listingChanged();
    void musicFoldersChanged();
    void startMusicFolderChanged();
    void errorMessageChanged();
    void busyChanged();
    void ejectHeldChanged();
    // A mounted stick disappeared / the exact same stick (StickIdentity::
    // isSameStick) is back, by library id. identityStrength is
    // StickIdentity::strengthName() of the match, so the UI can say how
    // sure "the same stick" is.
    void stickRemoved(const QString &libraryId, const QString &label);
    // A mounted stick or opened folder that is no longer where it was,
    // by mount point (the form every QString path has). Every such row,
    // announced or not: the catalog cache has already forgotten it, and
    // the backup advisor should too, or a pulled stick stays a peer that
    // can be offered as a clone source.
    void stickGone(const QString &mountPoint);
    // mountPoint is where it is mounted now, which need not be where it
    // was: a stick back at another mount point is still the same stick.
    void stickReturned(const QString &libraryId, const QString &identityStrength, const QString &mountPoint);
    // Every stick newly visible since the last detect(), including one
    // that was already plugged in at startup and one seen for the first
    // time -- neither of which stickReturned() covers, because that only
    // fires for a stick this session watched being removed. Anything that
    // needs to look at a stick when it shows up wants this one.
    void stickAppeared(const QString &libraryId, const QString &mountPoint);
    // The drives answered, and sticksModel() has what is there. After every
    // answer, also one that changed nothing; not after an ask that failed.
    void sticksListed();

public:
    // Unmounts every stick Seabass mounted itself that is still mounted
    // (synchronously, best effort). Runs on QCoreApplication::aboutToQuit
    // and again from the destructor; idempotent.
    void unmountOwnMounts();

    // One requested mount or unmount, waiting its turn -- see
    // enqueue()/processQueue(). `automatic` distinguishes a background
    // auto-mount from a row click only for m_autoMountFailed bookkeeping.
    struct PendingTask
    {
        QString devicePath;
        bool mount = false;
        bool automatic = false;
    };

    void setErrorMessage(const QString &message);
    // Supersedes any queued task for the same device (last request wins;
    // one already running is left to finish) and starts it once nothing
    // else is in flight. `priority`: goes to the front of the queue
    // (a direct row click) rather than the back (an auto-mount).
    void enqueue(const QString &devicePath, bool mount, bool automatic, bool priority);
    void processQueue();
    void startTask(const PendingTask &task);
    void onTaskFinished();
    void queueAutoMounts();
    // Starts the stick's engine-update request when it has both catalogs
    // and is mounted; `restart` supersedes one already running (after a
    // save), else a running one answers.
    void requestEngineUpdate(const application::DetectedStick &stick, bool restart);
    // Starts the stick's slow-write request (SlowWriteRole) for a mounted
    // stick, not an opened folder, once a lookup is set.
    void requestSlowWrite(const application::DetectedStick &stick, bool restart);
    // export.pdb and Database2/m.db as a stat sees them: mtime and size.
    // What a stick's request was started against, so a rewrite outside
    // Seabass (rekordbox, a player) while the stick stays mounted asks it
    // again: checkCatalogStamps() compares, on m_stampTimer, never data().
    struct CatalogStamp
    {
        std::filesystem::file_time_type pdbTime{};
        std::uintmax_t pdbSize = 0;
        std::filesystem::file_time_type dbTime{};
        std::uintmax_t dbSize = 0;
        bool operator==(const CatalogStamp &) const = default;
    };
    // Test seam: the stamp of a stick, in place of the stat of its catalogs, so a test can hold it.
    static void setCatalogStampForTesting(std::function<void()> beforeStat);
    void checkCatalogStampsForTesting() { checkCatalogStamps(); }
    static CatalogStamp catalogStampOf(const application::DetectedStick &stick);
    void checkCatalogStamps();
    using Stamps = std::vector<std::pair<std::string, CatalogStamp>>;
    void onStamps(Stamps &&stamps);
    // What the ask of the drives came to, kept apart from the model so it can be made off this thread.
    struct Detected
    {
        std::vector<application::DetectedStick> sticks;
        std::optional<std::string> openedFolder;  // the folder it was asked with, if any
        bool folderListed = false;
    };
    static Detected gather(const std::optional<application::DetectedStick> &openedFolder);
    struct OpenedFolderLook;
    static void addOpenedFolder(Detected &found, const std::optional<application::DetectedStick> &openedFolder);
    // A folder was opened or closed: the list as it is now, with the folder's row put in or taken out
    // and the drives as they were last seen, here before it returns; the drives are asked again on their
    // own thread. No drive is walked on the calling thread (#285).
    void detectAfterFolderChange();
    void applyDetected(Detected found, bool answersTheDrives = true);
    void onDetected(Detected &&found);
    void onDetectFailed();
    // A walk that throws is logged by LatestAnswer; the list then stops being "looked for" (what it shows is
    // what it had), so a first walk that fails does not leave the page saying so for good (#285).
    LatestAnswer<Detected> m_detected{this, AskKind::Drives, [this](Detected &&found) { onDetected(std::move(found)); },
                                      [this](const QString &) { onDetectFailed(); }};
    LatestAnswer<Stamps> m_stampsAsk{this, AskKind::Stamps, [this](Stamps &&stamps) { onStamps(std::move(stamps)); }};
    // The sticks whose catalogs are watched for a change from outside: asked about, whether their stamp
    // is in m_catalogStamps yet or not.
    std::set<std::string> m_watched;
    bool m_listing = true;

    // The opened folders survive a restart: nothing re-detects them, so
    // forgetting one on quit would mean opening a backup again every time.
    void loadOpenedFolders();
    // stickRemoved/stickReturned for the opened folder's row, so an edit
    // session holding it hears about it the way it would for a stick.
    void announceOpenedFolder(const application::DetectedStick &folder, bool listed);
    // Releases the shared open archive behind a browsed backup's folder.
    static void releaseBrowsedBackup(const std::string &folderPath);
    static std::string folderLabelFor(const std::filesystem::path &dir, const QString &given);


    DetectedStickListModel m_model;
    // One request per stick, by mount point: kept after the stick goes
    // (cancelled then), so going away never waits for a worker.
    std::map<std::string, std::unique_ptr<AsyncRequest<EngineUpdateReading>>> m_engineUpdateRequests;
    SlowWriteLookup m_slowWriteLookup;
    std::map<std::string, std::unique_ptr<AsyncRequest<QVariantMap>>> m_slowWriteRequests;
    StickTroubleLookup m_troubleLookup;
    std::map<std::string, std::unique_ptr<AsyncRequest<QString>>> m_troubleRequests;
    void requestTrouble(const application::DetectedStick &stick, bool restart);
    void onReadOnlyRead(const QString &mountPoint);
    // By mount point, taken when the stick's request starts.
    std::map<std::string, CatalogStamp> m_catalogStamps;
    // Every CatalogStampInterval while a stick with both catalogs is
    // listed: two stats per stick on the GUI thread, no catalog read.
    QTimer m_stampTimer;
    // Every folder opened, by what it was opened as. At most one of them is
    // a library: a local copy of one, looked into now and then. Kept apart
    // from the model because detect() rebuilds that from the locator, and no
    // locator produces this row.
    enum class FolderKind
    {
        Library,  // or a browsed backup, which the folder itself says
        Music,
    };
    struct OpenedFolder
    {
        FolderKind kind = FolderKind::Library;
        application::DetectedStick folder;
        bool there = true;  // a music folder, as last asked
        std::string real;   // and where it really is, past any link; empty until asked
    };
    std::vector<OpenedFolder> m_openedFolders;
    struct StoredFolder;
    // The list of folders in the settings is every running Seabass's: this
    // changes its own entry in what is there now, not in what was there when
    // it started.
    static void changeStoredFolders(const std::function<void(std::vector<StoredFolder> &)> &change);
    static void storeFolder(const OpenedFolder &opened);
    static void forgetFolder(const OpenedFolder &opened);
    std::string m_startFolder;
    bool m_startFolderIsThere = false;
    std::optional<application::DetectedStick> openedLibrary() const;
    void setOpenedLibrary(std::optional<application::DetectedStick> folder);
    static application::DetectedStick folderFor(const std::string &path, const QString &label);
    // Where a music folder really is, nothing for one that is not there. By
    // path, so one on a drive that does not answer holds up no other.
    using FolderAnswer = std::optional<std::string>;
    std::map<std::string, std::unique_ptr<LatestAnswer<FolderAnswer>>> m_folderAsks;
    void onFolderAnswer(const std::string &path, const FolderAnswer &real);
    // Whether the last detect() listed it, so leaving and coming back are
    // each announced once.
    bool m_openedFolderListed = false;
    std::unique_ptr<application::RemovableMediaMonitor> m_monitor;
    QTimer m_debounceTimer;
    QString m_errorMessage;
    QString m_ejectHeldBy;
    bool m_ejectHeldByDjSoftware = false;
    QString m_ejectHeldLabel;
    QString m_ejectHeldDevicePath;
    void setEjectHeld(const QString &devicePath, const QString &label, const QString &holder, bool djSoftware);
    QFutureWatcher<MediaTaskResult> m_watcher;
    bool m_busy = false;
    PendingTask m_busyTask;
    QVector<PendingTask> m_taskQueue;
    std::set<std::string> m_anonymousUnanswered;  // mount points
    QSet<QString> m_mountedByUs;      // devicePaths Seabass mounted, to unmount on quit
    QString labelOf(const QString &devicePath) const;
    // Where that drive is mounted, or empty.
    QString mountPointOf(const QString &devicePath) const;
    EjectGuard m_ejectGuard;

    QSet<QString> m_userUnmounted;    // ejected from the list: leave alone until re-inserted
    // Devices whose automatic mount failed, with the label they carried
    // when it did: do not retry until the stick is re-inserted, or until
    // the filesystem itself changes. A format leaves the same device path
    // with a new filesystem, and that deserves a fresh attempt rather
    // than a stick that sits there unmounted because of a refusal that
    // was about the partition it used to have.
    QHash<QString, QString> m_autoMountFailed;

    bool m_ownMountsReleased = false;
    // Every mounted stick ever seen this session, by mount point, kept
    // after the stick is gone (see libraryIdForMountPoint()).
    std::map<std::string, application::StickIdentity> m_lastKnownByMountPoint;
    // Presence by identity (see application/stick_presence_diff.hpp):
    // what was mounted at the last detect(), and every stick pulled since
    // that has not come back, for stickRemoved()/stickReturned().
    std::vector<application::StickIdentity> m_presentIdentities;
    std::vector<application::StickIdentity> m_awaitedIdentities;
};

}  // namespace seabass::gui
