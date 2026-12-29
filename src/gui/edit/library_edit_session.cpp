// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/question_pace.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_activity.hpp"
#include "gui/edit/stick_full.hpp"

#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"

#include <QDir>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QtConcurrent>

#include <filesystem>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "application/path_key.hpp"
#include "application/prefetch_registry.hpp"
#include "gui/edit/carry_on_check.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/stick_trouble_notes.hpp"
#include "gui/edit/stick_write_costs.hpp"
#include "gui/qt_path.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/stick_catalog_stamps.hpp"
#include "infrastructure/stick_layout.hpp"

namespace seabass::gui
{

namespace
{
// Set once by a test harness before any session opens; read on the main
// thread only (the measure itself is copied into the worker's lambda).
LibraryEditSession::StickSpaceMeasure &stickSpaceMeasureForTesting()
{
    static LibraryEditSession::StickSpaceMeasure measure;
    return measure;
}

// Set and cleared by a test while no save runs; read on the save's worker.
std::function<void(LibraryEditSession::FollowUpPoint)> &followUpHookForTesting()
{
    static std::function<void(LibraryEditSession::FollowUpPoint)> hook;
    return hook;
}
}  // namespace

void LibraryEditSession::setStickSpaceMeasureForTesting(StickSpaceMeasure measure)
{
    stickSpaceMeasureForTesting() = std::move(measure);
}

void LibraryEditSession::setFollowUpHookForTesting(std::function<void(FollowUpPoint)> hook)
{
    followUpHookForTesting() = std::move(hook);
}

namespace
{
// Set by a test while no save runs; read on the main thread.
int &carryOnCheckLimit()
{
    static int milliseconds = 60000;
    return milliseconds;
}

// Set by a test while no save runs; copied into the check's worker.
LibraryEditSession::CarryOnCheck &carryOnCheckForTesting()
{
    static LibraryEditSession::CarryOnCheck check;
    return check;
}

std::function<void()> &carryOnNoteRead()
{
    static std::function<void()> hook;
    return hook;
}
}  // namespace

void LibraryEditSession::setCarryOnCheckLimitForTesting(int milliseconds)
{
    carryOnCheckLimit() = milliseconds;
}

void LibraryEditSession::setCarryOnCheckForTesting(CarryOnCheck check)
{
    carryOnCheckForTesting() = std::move(check);
}

void LibraryEditSession::setCarryOnNoteReadForTesting(std::function<void()> hook)
{
    carryOnNoteRead() = std::move(hook);
}

namespace
{

// Bridges the worker's progress and status lines to the session on the
// GUI thread (same lifetime rule as QtProgressReporter: owned by the
// task via shared_ptr, connected with the session as context object).
class SaveProgressBridge : public QtProgressReporter
{
public:
    using QtProgressReporter::QtProgressReporter;
};

}  // namespace

LibraryEditSession::LibraryEditSession(EditSessionRegistry *registry, QString libraryId, QString stickLabel,
                                       QString mountPoint, QObject *parent)
    : QObject(parent),
      m_registry(registry),
      m_libraryId(std::move(libraryId)),
      m_stickLabel(std::move(stickLabel)),
      m_mountPoint(std::move(mountPoint))
{
    connect(&m_watcher, &QFutureWatcher<SaveLoopResult>::finished, this, &LibraryEditSession::onSaveFinished);
    connect(&m_stickSpaceWatcher, &QFutureWatcherBase::finished, this, [this] {
        // takeResult(), not result(): an exception from the pool thread
        // rethrown in a slot reaches nobody and terminates the process.
        // gui/future_result.hpp exists because that already happened once
        // here, from a real crash dump. A measurement that threw reports
        // zeros, which every reader of these numbers already treats as
        // "not measured" and stays silent about.
        m_stickSpace = gui::takeResult(m_stickSpaceWatcher);
        m_stickSpaceMeasured = true;
        emit stickSpaceChanged();
    });
    connect(&m_undoCopyWatcher, &QFutureWatcherBase::finished, this, [this] {
        // One that threw knows nothing, and says nothing.
        m_undoCopyLeftOut = gui::takeResult(m_undoCopyWatcher);
        emit undoCopyLeftOutChanged();
    });
    adoptInterruptedSave();
}

void LibraryEditSession::lookAtRoomForUndoCopy()
{
    m_undoCopyWatcher.setFuture(runRead([changes = m_changes, rekordboxPath = m_rekordboxPath, enginePath = m_enginePath] {
        SaveContext ctx(application::CancellationToken(), application::NullProgressReporter::instance(), nullptr,
                        rekordboxPath, enginePath);
        return wouldLeaveOutUndoCopy(changes, ctx);
    }));
}

// The stick's backups folder, from the catalog paths once known, else from
// the mount point: the same folder SaveContext writes its records to.
std::string LibraryEditSession::stickRootString() const
{
    const QString &catalog = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    return catalog.isEmpty() ? m_mountPoint.toStdString()
                             : infrastructure::backup::stickRootForCatalogPath(catalog.toStdString());
}

std::string LibraryEditSession::stickBackupDir() const
{
    const std::string root = stickRootString();
    return root.empty() ? std::string() : infrastructure::backup::backupDirForStickRoot(root);
}

bool LibraryEditSession::savedOverElsewhere(const std::string &backupDir, const std::vector<UndoableBackup> &backups)
{
    std::set<std::string> ours;
    for (const UndoableBackup &backup : backups) {
        ours.insert(backup.id.toStdString());
    }
    if (infrastructure::backup::whatTheNoteNames(backupDir, ours) != infrastructure::backup::NoteNames::Another) {
        return false;
    }
    // Another stick in this one's place has none of these backups, or one
    // of the same name that is not the same.
    return std::any_of(backups.begin(), backups.end(), [](const UndoableBackup &backup) {
        const infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        const std::string id = backup.id.toStdString();
        return store.isRestorable(id)
            && (backup.identity.isEmpty() || store.identityOf(id) == backup.identity.toStdString());
    });
}

void LibraryEditSession::forgetSaveSavedOverElsewhere()
{
    // What Carry On can put back stays with it: it looks at the note itself,
    // and says what became of that save.
    if (m_writing || !m_interruptedSave || m_cutOff || m_lastBackups.empty()) {
        return;
    }
    const std::string backupDir = stickBackupDir();
    if (backupDir.empty() || !savedOverElsewhere(backupDir, m_lastBackups)) {
        return;
    }
    qCInfo(lcSave) << "session: the save that did not finish was saved over elsewhere, its undo is not offered any more";
    m_lastBackups.clear();
    m_undoFingerprints.clear();
    m_cutOffWrites = {};
    m_undoWasCutOff = false;
    m_interruptedSave = false;
    emit canUndoChanged();
}

void LibraryEditSession::adoptInterruptedSave()
{
    if (m_writing || !m_lastBackups.empty()) {
        return;
    }
    const std::string backupDir = stickBackupDir();
    if (backupDir.empty()) {
        return;
    }
    if (adoptKeptSave(backupDir)) {
        return;
    }
    // The note names a record only once its manifest is written
    // (SaveContext::noteSaveInProgress() runs after backup() returns), so
    // a record it names and that is not there went since: kept in the
    // list, Undo Last Save refuses and says so, rather than taking back
    // the rest and calling it done. None there at all: nothing to offer.
    std::vector<UndoableBackup> found;
    bool anyThere = false;
    infrastructure::backup::FilesystemBackupStore store(backupDir);
    const auto note = infrastructure::backup::readInterruptedSaveNote(backupDir);
    if (note.unreadable) {
        qCWarning(lcSave) << "session: the note of an unfinished save cannot be read, no undo is offered for it";
    }
    for (const std::string &id : note.ids) {
        anyThere = anyThere || store.isRestorable(id);
        // Taken up as it is now: what Undo then restores is this record.
        found.push_back({QString::fromStdString(backupDir), QString::fromStdString(id),
                         QString::fromStdString(stickRootString()), QString::fromStdString(store.identityOf(id))});
    }
    if (!anyThere) {
        return;
    }
    m_lastBackups = std::move(found);
    m_undoFingerprints.clear();
    m_cutOffWrites = {};
    m_interruptedSave = true;
    emit canUndoChanged();
}

bool LibraryEditSession::adoptKeptSave(const std::string &backupDir)
{
    auto kept = m_registry->takeKeptSave(m_libraryId, QString::fromStdString(backupDir));
    if (!kept) {
        return false;
    }
    // Every record kept, also one gone since (released, pruned, deleted by
    // Free Up Space): Undo Last Save then refuses and says so, rather than
    // taking back the rest and calling it done. None there at all: nothing
    // to offer.
    const bool anyThere = std::any_of(kept->backups.begin(), kept->backups.end(), [](const UndoableBackup &backup) {
        return infrastructure::backup::FilesystemBackupStore(backup.backupDir.toStdString())
            .isRestorable(backup.id.toStdString());
    });
    if (!anyThere) {
        return false;
    }
    if (kept->interrupted && savedOverElsewhere(backupDir, kept->backups)) {
        qCInfo(lcSave) << "session: the kept save that did not finish was saved over elsewhere, no undo is offered for it";
        return false;
    }
    m_lastBackups = std::move(kept->backups);
    m_undoFingerprints = std::move(kept->fingerprints);
    m_cutOffWrites = {};
    m_interruptedSave = kept->interrupted;
    emit canUndoChanged();
    return true;
}

LibraryEditSession::~LibraryEditSession()
{
    // A save still running keeps its own copies of everything; the
    // process-exit thread-pool wait in main() lets it finish its item.
    if (m_lockHeld && !m_writing) {
        releaseLock();
    }
}

QString LibraryEditSession::state() const
{
    if (m_writing) {
        return QStringLiteral("writing");
    }
    return m_changes.empty() ? QStringLiteral("idle") : QStringLiteral("editing");
}

QStringList LibraryEditSession::pendingDescriptions() const
{
    QStringList lines;
    for (const auto &change : m_changes) {
        lines << change->description();
    }
    return lines;
}

QStringList LibraryEditSession::pendingIds() const
{
    QStringList ids;
    for (const auto &change : m_changes) {
        ids << change->id();
    }
    return ids;
}

int LibraryEditSession::playlistsEdited() const
{
    std::set<QString> playlists;
    for (const auto &change : m_changes) {
        const QString playlist = change->playlistEdited();
        if (playlist.isEmpty()) {
            return 0;
        }
        playlists.insert(playlist);
    }
    return static_cast<int>(playlists.size());
}

void LibraryEditSession::setStickLabel(const QString &label)
{
    if (m_stickLabel == label) {
        return;
    }
    m_stickLabel = label;
    emit stickLabelChanged();
}

void LibraryEditSession::setLibraryPaths(const QString &rekordboxPath, const QString &enginePath)
{
    if (!rekordboxPath.isEmpty()) {
        m_rekordboxPath = rekordboxPath;
    }
    if (!enginePath.isEmpty()) {
        m_enginePath = enginePath;
    }
    // Both catalogs, whichever page opened the session. A page that edits
    // one catalog names only that one -- Clean Up, Add Cue and Settings
    // pass just their own path -- but a save's closing step belongs to both:
    // after export.pdb moves, Engine's record of the rekordbox import is
    // brought level (see keepImportLevel in save_loop.cpp), and that step
    // needs the Engine path. Without it, a save from Clean Up opened
    // straight from the stick list left Engine behind, and the next time
    // the stick went into a Denon player it offered to import the
    // rekordbox library over the Engine one -- issue #42's symptom, back
    // by a second route, found by shakedown round 8 (W5) on Linux and
    // macOS alike. Whether it happened depended on which page the user
    // had happened to open first.
    //
    // catalogPathFor() only answers for a catalog that is really on this
    // stick, so a stick carrying one format still gets a one-format session.
    if (m_enginePath.isEmpty() && !m_rekordboxPath.isEmpty()) {
        m_enginePath = QString::fromStdString(infrastructure::catalogPathFor("engine", m_rekordboxPath.toStdString()));
    }
    if (m_rekordboxPath.isEmpty() && !m_enginePath.isEmpty()) {
        m_rekordboxPath = QString::fromStdString(infrastructure::catalogPathFor("rekordbox", m_enginePath.toStdString()));
    }
    // Which stick this is, as found at its root when that became known:
    // every save checks the stick there is still this one. And a root set
    // again (the stick opened again where it now is) clears a return that
    // could not be trusted, once the stick there verifies.
    noteStick();
    reverifyReturn();
    adoptInterruptedSave();

    // Measured once here rather than per save: this is where the stick
    // root becomes known, and the answer is shown when an edit page opens
    // so the user can back out before staging anything.
    //
    // On a worker thread, because the measurement walks the whole
    // analysis tree -- one directory per track, so thousands of stats on
    // removable media -- and this runs inside the page's construction,
    // from EditSessionHost's Component.onCompleted. QML completes
    // children before the root, so it happened before the page's own
    // busy overlay existed: clicking Browse Library froze the window for
    // seconds with no spinner and nothing to say why. The answer still
    // arrives well before anything can be staged (the library is
    // read-only until a cue is), which is all the question needs.
    //
    // Nothing here decides where a backup is actually written --
    // save_context.cpp measures that for itself, unremembered, at save
    // time. This number only asks the user a question.
    const QString &any = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    if (!any.isEmpty()) {
        const std::filesystem::path root =
            pathFromUtf8(infrastructure::backup::stickRootForCatalogPath(any.toStdString()));
        StickSpaceMeasure measure = stickSpaceMeasureForTesting();
        if (!measure) {
            measure = &infrastructure::backup::measureStickSpace;
        }
        m_stickSpaceMeasured = false;
        m_stickSpaceWatcher.setFuture(runRead([root, measure] { return measure(root); }));
    }
}

bool LibraryEditSession::acquireLock()
{
    if (m_lockHeld) {
        return true;
    }
    application::LibraryEditLock lock = m_registry->lockTemplate(m_libraryId, m_stickLabel, m_mountPoint);
    if (m_registry->lockStore().tryAcquire(lock)) {
        m_lockHeld = true;
        emit stateChanged();
        m_registry->sessionStateChanged();
        return true;
    }
    auto probe = m_registry->lockStore().probe(m_libraryId.toStdString(), m_registry->instanceId());
    emit lockRefused(EditSessionRegistry::holderToVariant(probe.holder));
    return false;
}

void LibraryEditSession::releaseLock()
{
    if (!m_lockHeld) {
        return;
    }
    // The cookie stays while a direct hold of this process still needs it
    // (a recording being kept, #231): it goes with that hold.
    if (!m_registry->hasDirectHold(m_libraryId)) {
        m_registry->lockStore().release(m_libraryId.toStdString(), m_registry->instanceId());
    }
    m_lockHeld = false;
    emit stateChanged();
    m_registry->sessionStateChanged();
}

bool LibraryEditSession::releaseLockIfUnneeded()
{
    if (m_lockHeld && m_refs == 0 && m_changes.empty() && !m_writing) {
        releaseLock();
        return true;
    }
    return false;
}

void LibraryEditSession::heartbeat()
{
    if (m_lockHeld) {
        m_registry->lockStore().heartbeat(m_libraryId.toStdString(), m_registry->instanceId());
    }
}

void LibraryEditSession::release()
{
    if (m_refs > 0) {
        --m_refs;
    }
    releaseLockIfUnneeded();
}

// The batch is owned by one page only while it has changes in it; once it
// is empty any page may start a new batch. Free Up Space's ticks stage
// beside another page's changes (#471), so the owner is the other page
// while it has any, else Free Up Space.
void LibraryEditSession::updateOwner()
{
    m_editorOwner.clear();
    for (const auto &change : m_changes) {
        const QString owner = change->owner();
        if (owner != FreeUpSpaceOwner) {
            m_editorOwner = owner;
            return;
        }
        m_editorOwner = owner;
    }
}

// Whether a change of this page's would be refused, as one library is
// edited by one page at a time. Free Up Space is the exception (#471): its
// ticks remove files no change reads and write no library, so they stage
// beside another page's changes, and another page's beside them, each
// saved and discarded as a part of its own. Never beside Undo Last Save,
// which is staged alone.
bool LibraryEditSession::ownerRefused(const QString &owner) const
{
    if (m_changes.empty() || m_editorOwner.isEmpty() || owner == m_editorOwner) {
        return false;
    }
    const QString undo = QStringLiteral("undo");
    if (owner == FreeUpSpaceOwner) {
        return m_editorOwner == undo;
    }
    return m_editorOwner != FreeUpSpaceOwner || owner == undo;
}

bool LibraryEditSession::editsBrowsedBackup() const
{
    for (const QString &libraryPath : {m_rekordboxPath, m_enginePath}) {
        if (libraryPath.isEmpty()) {
            continue;
        }
        if (infrastructure::local::isBrowsedBackupRoot(
                pathFromUtf8(infrastructure::backup::stickRootForCatalogPath(libraryPath.toStdString())))) {
            return true;
        }
    }
    return false;
}

namespace
{
// A playlist's path, and whether what is inside it is meant too. Only then
// is another path inside it: a name may hold a "/" itself (#324).
struct NamedPlaylist
{
    QString path;
    bool withInside = false;
};
using NamedPlaylists = std::vector<NamedPlaylist>;

NamedPlaylists namedIn(const PendingChange &change, const QStringList &paths)
{
    NamedPlaylists named;
    for (const QString &path : paths) {
        named.push_back({path, change.takesPlaylistsInsideAlong()});
    }
    return named;
}

// Playlists to look another one up in: the same one, or one inside the
// other where what is inside is meant.
class PlaylistSet
{
public:
    void add(const NamedPlaylists &named)
    {
        for (const NamedPlaylist &one : named) {
            if (one.withInside) {
                m_withInside.insert(one.path);
            }
            if (!m_paths.contains(one.path)) {
                m_paths.insert(one.path);
                forEachAbove(one.path, [this](const QString &above) {
                    m_above.insert(above);
                    return false;
                });
            }
        }
    }
    bool shares(const NamedPlaylists &named) const
    {
        return std::any_of(named.begin(), named.end(), [this](const NamedPlaylist &one) {
            return m_paths.contains(one.path) || (one.withInside && m_above.contains(one.path))
                || (!m_withInside.isEmpty()
                    && forEachAbove(one.path, [this](const QString &above) { return m_withInside.contains(above); }));
        });
    }

private:
    // Each path this one may lie in, until `visit` says true.
    template <typename Visit> static bool forEachAbove(const QString &path, Visit visit)
    {
        for (qsizetype at = 0; (at = path.indexOf(QLatin1Char('/'), at)) >= 0; ++at) {  // path-ok: only a folder's change is held against these
            if (visit(path.left(at))) {
                return true;
            }
        }
        return false;
    }
    QSet<QString> m_paths;
    QSet<QString> m_withInside;
    QSet<QString> m_above;
};

// A change on its way to its place among the staged ones. What it names is
// read once, as a change makes its id, its keys and its names anew each
// time it is asked.
struct Placed
{
    std::shared_ptr<PendingChange> change;
    // Its place in the batch being staged; none for one staged before.
    std::optional<std::size_t> inBatch;
    // Staged before, and to go last now (PendingChange::restagedGoesLast).
    bool again = false;

    QString id;
    QStringList keys;
    // Not written among the others, so its place says nothing.
    bool apart = false;
    NamedPlaylists removed;
    NamedPlaylists made;
    NamedPlaylists all;

    void read()
    {
        id = change->id();
        keys = change->unitKeys();
        apart = change->reshapesPlaylistTree() || change->appliesLast();
        removed = namedIn(*change, change->playlistNamesRemoved());
        made = namedIn(*change, change->playlistNamesMade());
        all = removed;
        all.insert(all.end(), made.begin(), made.end());
        if (const QString edited = change->playlistEdited(); !edited.isEmpty()) {
            all.push_back({edited, false});
        }
    }
};

bool sharesAKey(const QStringList &keys, const QSet<QString> &units)
{
    return std::any_of(keys.begin(), keys.end(), [&units](const QString &key) { return units.contains(key); });
}

// `again` is staged again and goes last. Taken out of `changes` from
// `from` on, to go behind it: what takes away the playlist it edits (a
// delete, a rename), as that would leave it nothing to edit, and what then
// has to stay behind those, each unit whole
// (PendingChange::unitKeys()): a cancel lets the rest of a unit land, and
// it must not need what the cancel stops. In the order they are in.
std::vector<Placed> takeWhatFollows(std::vector<Placed> &changes, std::size_t from, const Placed &again)
{
    std::vector<Placed> taken;
    if (again.apart) {
        return taken;
    }
    PlaylistSet edited;
    edited.add(again.all);
    // A removal's own add stays ahead of it, and so does what makes the
    // playlist that add goes into.
    QStringList ownPlaylists;
    for (std::size_t i = from; i < changes.size(); ++i) {
        if (again.keys.contains(changes[i].id)) {
            ownPlaylists << changes[i].change->playlistEdited();
        }
    }
    const auto staysAhead = [&](const Placed &c) {
        return again.keys.contains(c.id)
            || (c.removed.empty() && std::any_of(c.made.begin(), c.made.end(), [&](const NamedPlaylist &one) {
                    return ownPlaylists.contains(one.path);
                }));
    };
    std::vector<bool> goes(changes.size(), false);
    QSet<QString> units;
    // Grown until nothing more joins: the first half of a unit stands
    // before the second, and brings what stands behind it.
    for (bool grew = true; grew;) {
        grew = false;
        PlaylistSet named;
        named.add(again.made);
        for (std::size_t i = from; i < changes.size(); ++i) {
            const Placed &c = changes[i];
            if (c.apart || staysAhead(c)) {
                continue;
            }
            if (!goes[i] && (edited.shares(c.removed) || named.shares(c.all) || sharesAKey(c.keys, units))) {
                goes[i] = true;
                grew = true;
                units.unite(QSet<QString>(c.keys.begin(), c.keys.end()));
            }
            if (goes[i]) {
                named.add(c.all);
            }
        }
    }
    std::vector<Placed> left;
    for (std::size_t i = 0; i < changes.size(); ++i) {
        (goes[i] ? taken : left).push_back(std::move(changes[i]));
    }
    changes = std::move(left);
    return taken;
}

// The changes staged before, then the batch in its order.
std::vector<Placed> batchLast(std::vector<Placed> changes)
{
    const auto batch = std::stable_partition(changes.begin(), changes.end(), [](const Placed &c) { return !c.inBatch; });
    std::stable_sort(batch, changes.end(), [](const Placed &a, const Placed &b) { return *a.inBatch < *b.inBatch; });
    return changes;
}

// The batch one change after the other, each looking at all the others.
std::vector<Placed> oneByOne(std::vector<Placed> changes)
{
    std::vector<Placed> placed;
    std::vector<Placed> batch;
    for (Placed &c : changes) {
        if (c.again) {
            placed.push_back(c);  // its old place, until its turn
        }
        (c.inBatch ? batch : placed).push_back(std::move(c));
    }
    for (Placed &c : batchLast(std::move(batch))) {
        std::vector<Placed> behind;
        if (c.again) {
            const auto old = std::find_if(placed.begin(), placed.end(), [&c](const Placed &p) { return p.id == c.id; });
            const auto from = static_cast<std::size_t>(old - placed.begin());
            placed.erase(old);
            behind = takeWhatFollows(placed, from, c);
        }
        placed.push_back(std::move(c));
        placed.insert(placed.end(), std::make_move_iterator(behind.begin()), std::make_move_iterator(behind.end()));
    }
    return placed;
}

// Which of `changes` go behind the ones staged again, by the rule of
// takeWhatFollows() for all of those at once. Each stands at its old place
// here: one that edits a playlist by a name it got before then goes behind
// what gives it that name.
std::vector<bool> whatFollows(const std::vector<Placed> &changes)
{
    std::vector<bool> goes(changes.size(), false);
    QSet<QString> units;
    const auto first = static_cast<std::size_t>(
        std::find_if(changes.begin(), changes.end(), [](const Placed &c) { return c.again; }) - changes.begin());
    for (bool grew = true; grew;) {
        grew = false;
        PlaylistSet edited;
        PlaylistSet named;
        for (std::size_t i = first; i < changes.size(); ++i) {
            const Placed &c = changes[i];
            if (c.apart) {
                continue;
            }
            if (!goes[i] && (edited.shares(c.removed) || named.shares(c.all) || sharesAKey(c.keys, units))) {
                goes[i] = true;
                grew = true;
                units.unite(QSet<QString>(c.keys.begin(), c.keys.end()));
            }
            if (goes[i]) {
                named.add(c.all);
            } else if (c.again) {
                edited.add(c.all);
                named.add(c.made);
            }
        }
    }
    return goes;
}

// In the order Save is to write them: what was staged before, then the
// batch, then what follows it. Of the batch, some may be among what
// follows; the same goes for those, until none is left.
std::vector<Placed> inSaveOrder(std::vector<Placed> changes)
{
    std::vector<Placed> placed;
    const auto append = [&placed](std::vector<Placed> more) {
        placed.insert(placed.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
    };
    while (std::any_of(changes.begin(), changes.end(), [](const Placed &c) { return c.again; })) {
        const std::vector<bool> goes = whatFollows(changes);
        std::vector<Placed> stay;
        std::vector<Placed> behind;
        for (std::size_t i = 0; i < changes.size(); ++i) {
            (goes[i] ? behind : stay).push_back(changes[i]);
        }
        // All of them would follow, a removal with its own add: only one
        // by one says what is ahead of which.
        if (std::none_of(stay.begin(), stay.end(), [](const Placed &c) { return c.again; })) {
            append(oneByOne(std::move(changes)));
            return placed;
        }
        append(batchLast(std::move(stay)));
        changes = std::move(behind);
    }
    append(batchLast(std::move(changes)));
    return placed;
}

// Puts `batch` among the staged changes, where Save is to write them.
// None of it is null.
void place(std::vector<std::shared_ptr<PendingChange>> &staged, std::vector<std::shared_ptr<PendingChange>> batch)
{
    std::vector<Placed> changes;
    changes.reserve(staged.size() + batch.size());
    std::map<QString, std::size_t> indexById;
    for (auto &change : staged) {
        indexById.emplace(change->id(), changes.size());
        changes.emplace_back().change = std::move(change);
    }
    const std::size_t before = changes.size();
    bool again = false;
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const auto [at, isNew] = indexById.emplace(batch[i]->id(), changes.size());
        if (isNew) {
            Placed &added = changes.emplace_back();
            added.change = std::move(batch[i]);
            added.inBatch = i;
            continue;
        }
        // A change staged again under the same id replaces the old one
        // whole: one of a folder's delete must carry its FolderDeleteGuard
        // again, or the save writes it unchecked.
        Placed &old = changes[at->second];
        old.change = std::move(batch[i]);
        if (old.change->restagedGoesLast()) {
            old.inBatch = i;
            old.again = at->second < before;
            again = again || old.again;
        }
    }
    // Only a playlist that goes or is made can have something follow.
    const bool follows = again && std::any_of(changes.begin(), changes.end(), [](const Placed &c) {
        return !c.change->playlistNamesRemoved().isEmpty()
            || (c.change->restagedGoesLast() && !c.change->playlistNamesMade().isEmpty());
    });
    if (follows) {
        for (Placed &c : changes) {
            c.read();
        }
        changes = inSaveOrder(std::move(changes));
    } else {
        changes = batchLast(std::move(changes));
    }
    // The changes that are written last (PendingChange::appliesLast) stay
    // at the end, in the order they were staged.
    std::stable_partition(changes.begin(), changes.end(), [](const Placed &c) { return !c.change->appliesLast(); });
    staged.clear();
    for (Placed &c : changes) {
        staged.push_back(std::move(c.change));
    }
}

// One change; most are new, and need no look at the others.
void place(std::vector<std::shared_ptr<PendingChange>> &staged, std::shared_ptr<PendingChange> change)
{
    const QString id = change->id();
    const auto existing = std::find_if(staged.begin(), staged.end(), [&id](const auto &c) { return c->id() == id; });
    if (existing != staged.end()) {
        if (change->restagedGoesLast()) {
            place(staged, std::vector<std::shared_ptr<PendingChange>>{std::move(change)});
        } else {
            *existing = std::move(change);
        }
        return;
    }
    const auto last = change->appliesLast()
        ? staged.end()
        : std::find_if(staged.begin(), staged.end(), [](const auto &c) { return c->appliesLast(); });
    staged.insert(last, std::move(change));
}
}  // namespace

bool LibraryEditSession::stage(std::unique_ptr<PendingChange> change, bool announceRefusal)
{
    if (!change) {
        return false;
    }
    if (m_writing) {
        // Said once, here, for every caller the user just asked: a page
        // whose edit is refused while a save runs would otherwise do
        // nothing visible. A stage made in the background is quiet.
        if (announceRefusal) {
            emit writeRefused(writeRefusalText());
        }
        return false;
    }
    // Before anything else, including the lock: a browsed backup is
    // read-only by construction (see MediaController::openBackup), and a
    // refused attempt must leave no trace.
    if (editsBrowsedBackup()) {
        m_registry->reportReadOnlyRefusal(m_libraryId, m_stickLabel);
        return false;
    }
    // Checked before the lock is taken, so a refused attempt leaves no
    // trace: one library is edited by one page at a time, full stop.
    const QString owner = change->owner();
    if (ownerRefused(owner)) {
        emit editorConflict(m_editorOwner, owner);
        return false;
    }
    if (!acquireLock()) {
        return false;
    }
    // Not known when the root was (the stick list had not listed it yet):
    // the stick a page just read and staged from is this one.
    noteStick();
    const QString id = change->id();
    m_stagedAgainIds.erase(id);
    bool wasDirty = dirty();
    place(m_changes, std::move(change));
    updateOwner();
    emit pendingChanged();
    checkOwedFreeUp();
    if (!wasDirty) {
        emit stateChanged();
        m_registry->sessionStateChanged();
    }
    return true;
}

bool LibraryEditSession::stageAgain(std::unique_ptr<PendingChange> change)
{
    // Another page's edits, or this one's staged by the user since, stay.
    if (!change || hasChange(change->id()) || ownerRefused(change->owner())) {
        return false;
    }
    const QString id = change->id();
    if (!stage(std::move(change), false)) {
        return false;
    }
    m_stagedAgainIds.insert(id);
    return true;
}

bool LibraryEditSession::stageAll(std::vector<std::unique_ptr<PendingChange>> changes, bool announceRefusal)
{
    std::vector<std::shared_ptr<PendingChange>> shared;
    shared.reserve(changes.size());
    for (auto &change : changes) {
        shared.push_back(std::shared_ptr<PendingChange>(std::move(change)));
    }
    return stageAll(std::move(shared), announceRefusal);
}

bool LibraryEditSession::stageAll(std::vector<std::shared_ptr<PendingChange>> changes, bool announceRefusal)
{
    if (changes.empty()) {
        return false;
    }
    // The owner comes from the first change there actually is. stage()
    // refuses a null change outright, and this has to refuse the same
    // way: fronting the batch with a null one used to dereference it, and
    // a batch of nothing but nulls used to take the stick's edit lock,
    // set an owner, emit as though something had been staged, and return
    // true with an empty change list.
    auto first = std::find_if(changes.begin(), changes.end(), [](const auto &c) { return c != nullptr; });
    if (first == changes.end()) {
        return false;
    }
    if (!prepareToStage((*first)->owner(), announceRefusal)) {
        return false;
    }
    const bool wasDirty = dirty();
    std::erase(changes, nullptr);
    for (const auto &change : changes) {
        m_stagedAgainIds.erase(change->id());
    }
    place(m_changes, std::move(changes));
    updateOwner();
    emit pendingChanged();
    checkOwedFreeUp();
    if (!wasDirty) {
        emit stateChanged();
        m_registry->sessionStateChanged();
    }
    return true;
}

bool LibraryEditSession::prepareToStage(const QString &owner, bool announceRefusal)
{
    if (m_writing) {
        if (announceRefusal) {
            emit writeRefused(writeRefusalText());
        }
        return false;
    }
    if (editsBrowsedBackup()) {
        m_registry->reportReadOnlyRefusal(m_libraryId, m_stickLabel);
        return false;
    }
    if (ownerRefused(owner)) {
        emit editorConflict(m_editorOwner, owner);
        return false;
    }
    if (!acquireLock()) {
        return false;
    }
    // As in stage(): the stick the page just read is this one.
    noteStick();
    return true;
}

bool LibraryEditSession::replaceAll(const QString &owner, std::vector<std::unique_ptr<PendingChange>> changes)
{
    std::erase(changes, nullptr);
    const auto owned = [&owner](const auto &c) { return c->owner() == owner; };
    if (changes.empty() && std::none_of(m_changes.begin(), m_changes.end(), owned)) {
        releaseLockIfUnneeded();
        return true;
    }
    if (!prepareToStage(owner)) {
        return false;
    }
    const bool wasDirty = dirty();
    std::erase_if(m_changes, owned);
    if (!changes.empty()) {
        std::vector<std::shared_ptr<PendingChange>> placed;
        placed.reserve(changes.size());
        for (auto &change : changes) {
            m_stagedAgainIds.erase(change->id());
            placed.push_back(std::move(change));
        }
        place(m_changes, std::move(placed));
    }
    updateOwner();
    emit pendingChanged();
    checkOwedFreeUp();
    if (dirty() != wasDirty) {
        emit stateChanged();
        m_registry->sessionStateChanged();
    }
    releaseLockIfUnneeded();
    return true;
}

void LibraryEditSession::unstageAll(const QStringList &changeIds)
{
    if (m_writing || changeIds.isEmpty()) {
        return;
    }
    const std::set<QString> wanted(changeIds.begin(), changeIds.end());
    auto it = std::remove_if(m_changes.begin(), m_changes.end(),
                             [&](const auto &c) { return wanted.count(c->id()) > 0; });
    if (it == m_changes.end()) {
        return;
    }
    m_changes.erase(it, m_changes.end());
    updateOwner();
    emit pendingChanged();
    checkOwedFreeUp();
    if (m_changes.empty()) {
        emit stateChanged();
        m_registry->sessionStateChanged();
        releaseLockIfUnneeded();
    }
}

void LibraryEditSession::unstage(const QString &changeId)
{
    if (m_writing) {
        return;
    }
    auto it = std::remove_if(m_changes.begin(), m_changes.end(), [&](const auto &c) { return c->id() == changeId; });
    if (it == m_changes.end()) {
        return;
    }
    m_changes.erase(it, m_changes.end());
    updateOwner();
    emit pendingChanged();
    checkOwedFreeUp();
    if (m_changes.empty()) {
        emit stateChanged();
        m_registry->sessionStateChanged();
        releaseLockIfUnneeded();
    }
}

bool LibraryEditSession::hasChange(const QString &changeId) const
{
    return std::any_of(m_changes.begin(), m_changes.end(), [&](const auto &c) { return c->id() == changeId; });
}

namespace
{

// The rekordbox analysis files (under PIONEER/USBANLZ) the changes will
// overwrite, as far as each can say before it runs (filesToBackup). A
// change that cannot say, or fails to, adds none. Every file they will
// overwrite, of those there are now, goes into `declared`.
std::vector<std::string> analysisFilesWrittenBy(const std::vector<std::shared_ptr<PendingChange>> &changes,
                                                SaveContext &ctx, const QString &rekordboxPath,
                                                std::vector<std::string> &declared)
{
    std::vector<std::string> files;
    const std::string analysisRoot =
        rekordboxPath.isEmpty() ? std::string() : pathToUtf8(pathFromUtf8(rekordboxPath.toStdString()) / "USBANLZ");
    for (const auto &change : changes) {
        try {
            for (const BackupTarget &target : change->filesToBackup(ctx)) {
                declared.push_back(target.file);
                if (!analysisRoot.empty() && application::pathIsAtOrUnder(target.file, analysisRoot)) {
                    files.push_back(target.file);
                }
            }
            for (const std::string &file : change->otherFilesReplaced()) {
                declared.push_back(file);
            }
        } catch (const std::exception &) {
        }
    }
    std::sort(declared.begin(), declared.end());
    declared.erase(std::unique(declared.begin(), declared.end()), declared.end());
    std::erase_if(declared, [](const std::string &file) {
        std::error_code ec;
        return !std::filesystem::exists(pathFromUtf8(file), ec);
    });
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());
    return files;
}

// What a save leaves for the catalog cache to do.
struct CacheFollowUp
{
    // Every format a change wrote, or may have.
    std::set<QString> formats;
    // The part some change other than a playlist edit wrote: re-read
    // whole. The rest only had playlists edited, and get their playlists
    // re-read onto the tracks already held (refreshPlaylists()).
    std::set<QString> rowsWritten;
};

CacheFollowUp cacheFollowUpOf(const std::vector<std::shared_ptr<PendingChange>> &changes,
                              const SaveLoopResult &result)
{
    CacheFollowUp followUp;
    const std::set<QString> applied(result.appliedIds.begin(), result.appliedIds.end());
    for (const auto &change : changes) {
        // A skip still counts: it counts no repair, but a track deleted
        // since the scan has had its image copied in and an AlbumArt row
        // written before the missing row was noticed. And a failed save
        // reports none of its changes in appliedIds: one that could not go
        // back whole left part of them on the stick, and one that did go
        // back put files back in place, so whatever they touched counts.
        if (!applied.count(change->id()) && result.error.isEmpty()) {
            continue;
        }
        // Only a playlist edit that says it wrote no other row: one that
        // edited a playlist AND wrote rows is read whole like any other.
        const bool playlistOnly = !change->playlistEdited().isEmpty() && !change->writesRows();
        for (const QString &format : change->formatsTouched()) {
            followUp.formats.insert(format);
            if (!playlistOnly) {
                followUp.rowsWritten.insert(format);
            }
        }
    }
    // A save that did not finish is re-read whole, whatever it held. And
    // rekordbox and OneLibrary go together, as the mirror invalidates.
    if (!result.error.isEmpty()) {
        followUp.rowsWritten = followUp.formats;
    }
    if (followUp.rowsWritten.count(QStringLiteral("rekordbox")) || followUp.rowsWritten.count(QStringLiteral("onelibrary"))) {
        for (const char *mirrored : {"rekordbox", "onelibrary"}) {
            if (followUp.formats.count(QString::fromLatin1(mirrored))) {
                followUp.rowsWritten.insert(QString::fromLatin1(mirrored));
            }
        }
    }
    return followUp;
}

// Brings the catalog cache up to what the save wrote. Called by the save
// worker with the background reads of the stick still held off: the
// formats written whole are invalidated and the ones whose playlists
// alone were edited are claimed for a refresh (claimRefresh()) before
// `reads` lets go, so a prefetch the save kept out, which runs again
// then, waits for the refresh instead of reading the catalog whole for the
// refresh to throw away. Then the refreshes start. On a throw, invalidates
// every format the save touched before the reads go, and throws on.
void followUpCatalogCache(const CacheFollowUp &followUp, const QString &rekordboxPath, const QString &enginePath,
                          const std::map<std::string, LibraryCatalogCache::HeldStamp> &heldBefore,
                          application::PrefetchRegistry::WriteScope &reads)
{
    LibraryCatalogCache &cache = LibraryCatalogCache::instance();
    struct Refresh
    {
        std::string format;
        std::string path;
        LibraryCatalogCache::HeldStamp stamp;
    };
    std::vector<Refresh> refreshes;
    refreshes.reserve(followUp.formats.size());
    bool readsLeft = false;
    try {
        for (const QString &format : followUp.formats) {
            const QString path = format == "engine" ? enginePath : rekordboxPath;
            if (path.isEmpty()) {
                continue;
            }
            if (followUp.rowsWritten.count(format)) {
                cache.invalidateWithOneLibraryMirror(format.toStdString(), path.toStdString());
                continue;
            }
            Refresh refresh{format.toStdString(), path.toStdString(), {}};
            const auto found = heldBefore.find(refresh.format);
            if (found != heldBefore.end()) {
                refresh.stamp = found->second;
            }
            // Listed before it is claimed, so a throw from here on finds
            // every claim in the list. The claim's answer is not needed:
            // refused, it leaves stamp.claimed false, and refreshPlaylists()
            // below checks the entry again in full for an unclaimed stamp,
            // invalidating it and saying why when it does not match.
            refreshes.push_back(std::move(refresh));
            (void)cache.claimRefresh(refreshes.back().format, refreshes.back().path, refreshes.back().stamp);
        }
        if (const auto &hook = followUpHookForTesting()) {
            hook(LibraryEditSession::FollowUpPoint::ClaimsTaken);
        }
        reads.leave();
        readsLeft = true;
        if (const auto &hook = followUpHookForTesting()) {
            hook(LibraryEditSession::FollowUpPoint::ReadsLeft);
        }
        for (const Refresh &refresh : refreshes) {
            // Only playlists edited: their memberships re-read onto the
            // tracks held, not the whole catalog (most of a second on a
            // stick), on the cache's own thread. Falls back to a whole
            // re-read by itself, and says why here.
            std::string whyNot;
            if (!cache.refreshPlaylists(refresh.format, refresh.path, refresh.stamp, &whyNot)) {
                qCDebug(lcSave) << "worker:" << QString::fromStdString(refresh.format)
                                << "playlists not refreshed, read again in full:" << QString::fromStdString(whyNot);
            }
        }
    } catch (...) {
        // A claim left standing would keep every reader of it waiting, and
        // a throw partway through the claim loop leaves the later formats
        // untold. So every format the save touched is invalidated, which
        // drops its claim with its entry, before the reads go, so no reader
        // parks on a claim or reads an entry the save left stale.
        for (const QString &format : followUp.formats) {
            const QString path = format == "engine" ? enginePath : rekordboxPath;
            if (!path.isEmpty()) {
                cache.invalidateWithOneLibraryMirror(format.toStdString(), path.toStdString());
            }
        }
        if (!readsLeft) {
            reads.leave();
        }
        throw;
    }
}

}  // namespace

QString LibraryEditSession::stickName() const
{
    return m_stickLabel.isEmpty() ? QStringLiteral("the stick") : "USB Stick " + m_stickLabel;
}

QString LibraryEditSession::writeRefusalText() const
{
    if (m_writingPassively && m_savingTag == QLatin1String("dedup")) {
        return QStringLiteral("Not changed: Seabass is cleaning up duplicates on %1 and does one clean-up at a time. "
                              "Try again when it is done, or press Cancel on the bar at the bottom of the window.")
            .arg(stickName());
    }
    if (const QString doing = m_writingPassively ? EditSessionRegistry::backgroundSaveDoing(m_savingTag) : QString();
        !doing.isEmpty()) {
        return QStringLiteral("Not changed: Seabass is %1 %2 and writes one change at a time. Try again when it is "
                              "done, or press Cancel on the bar at the bottom of the window.")
            .arg(doing, stickName());
    }
    if (m_writingPassively) {
        return QStringLiteral("Not changed: Seabass is copying tracks to %1 and writes one change at a time. Try "
                              "again when the copy is done, or cancel the copy.")
            .arg(stickName());
    }
    return QStringLiteral("Not changed: Seabass is saving changes to %1 and writes one change at a time. Try again "
                          "when the save is done, or cancel the save.")
        .arg(stickName());
}

void LibraryEditSession::saveInBackground(const QString &part)
{
    // Set before save() so that the first stateChanged already says how
    // the save shows: the panel on the page, not the modal dialog. A save
    // refused before it starts never set writing, and leaves no flag. A
    // save already writing stays the save it is, and a yes to Carry On
    // given meanwhile is used up here, as save() would (#232).
    // The tag is the press's (SaveOverlayButton sets it just before): taken
    // here, whatever comes of it, so no tag outlives the press and a later
    // save from a page that sets none runs untagged (#371). The part is the
    // call's own, and goes nowhere when the call does (#471).
    QString tag = std::exchange(m_backgroundTag, QString());
    if (m_writing) {
        m_carryOnConfirmed = false;
        return;
    }
    m_writingPassively = true;
    m_savingTag = std::move(tag);
    m_savingStrongId = m_savingTag.isEmpty() ? QString() : m_registry->strongStickIdentityAt(stickRoot());
    save(part);
    if (!m_writing) {
        m_writingPassively = false;
        m_savingTag.clear();
        m_savingStrongId.clear();
        m_heldStickLocks.reset();
    }
}

void LibraryEditSession::save(const QString &requested)
{
    // Before anything is decided: a page with an edit still open in a
    // field stages it now, so the save writes what is on the screen. Not
    // for Undo Last Save, which is staged alone and must stay alone.
    const bool undoing = !m_changes.empty() && m_changes.front()->id() == QLatin1String("undo:last-save");
    if (!m_writing && !undoing) {
        emit aboutToSave();
    }
    // Used up by this call, whatever comes of it.
    const bool carryOnConfirmed = std::exchange(m_carryOnConfirmed, false);
    if (m_writing || m_changes.empty()) {
        return;
    }
    if (m_saveHandledBy) {
        // Owed until the handler's caller saves or says it will not, for
        // the part pressed (#471); a second page's Save pressed meanwhile
        // makes it a save of everything.
        const QString part = m_saveOwed && m_owedPart != requested ? QString() : requested;
        const bool partMoved = m_saveOwed && m_owedPart != part;
        m_owedPart = part;
        const auto freeUp = freeUpChanges();
        m_owedFreeUp.assign(freeUp.begin(), freeUp.end());
        setSaveOwed(true);
        if (partMoved) {
            emit stateChanged();
            m_registry->sessionStateChanged();
        }
        // A copy of it: the handler may unset itself.
        const std::function<void()> handler = m_saveHandledBy;
        handler();
        return;
    }
    // Free Up Space's changes beside another page's: the part of the page
    // whose Save it is (#471). The other part stays staged, and is no part
    // of this save's refusals, reads or summary. Set here and kept to the
    // save's end. Only what the call names: the handler's caller running
    // the Save it took names owedPart(), and a save naming none (Undo Last
    // Save, Save on quit) saves everything, owed or not.
    m_savingPart = requested;
    const std::vector<std::shared_ptr<PendingChange>> inPart = changesInSavingPart();
    if (inPart.empty()) {
        // That page has nothing staged: nothing is saved, and a Save owed
        // for it is owed no longer.
        m_savingPart.clear();
        if (m_saveOwed && requested == m_owedPart) {
            setSaveOwed(false);
        }
        return;
    }
    const auto refuse = [this, undoing, inPart](const QString &error) {
        const bool wasOwed = std::exchange(m_saveOwed, false);
        m_owedSaveDropped.clear();
        m_savingPart.clear();
        int units = 0;
        for (const auto &change : inPart) {
            units += change->unitsWritten();
        }
        // Same shape as the summary a real save produces: units, and the
        // change's own verb. Without the verb OperationSummaryDialog
        // falls back to "written", which is the wording this file's
        // header exists to reject. The part's own, as its save's would be.
        m_lastSummary = {{"written", 0},
                         {"total", units},
                         {"unit", inPart.front()->unit()},
                         {"verb", inPart.front()->verb()},
                         {"owner", inPart.front()->owner()},
                         {"undo", undoing},
                         {"cancelled", false},
                         {"error", error}};
        if (undoing) {
            noteDroppedForUndo(m_lastSummary, false);
            // Offered again by its button, as one that failed is: no edit
            // left to save or discard.
            m_changes.clear();
            updateOwner();
            emit pendingChanged();
            emit stateChanged();
            m_registry->sessionStateChanged();
        }
        m_heldStickLocks.reset();
        emit saveFinished(m_lastSummary);
        // After it: Save All goes on by the save's end.
        if (wasOwed) {
            emit stateChanged();
            m_registry->sessionStateChanged();
        }
        if (undoing) {
            releaseLockIfUnneeded();
        }
    };
    if (m_rekordboxPath.isEmpty() && m_enginePath.isEmpty()) {
        refuse(QStringLiteral("no library path is known for this session"));
        return;
    }
    if (const QString refusal = saveRefusal(inPart); !refusal.isEmpty()) {
        refuse(refusal);
        return;
    }
    // The last save was cut off (a pulled stick) and could not go back:
    // part of it is on the stick, all of it is still staged. Saved on top,
    // the changes would land twice where they had landed, and the formats
    // would disagree (#232). So first back to before it, then a check of
    // the stick, then the changes (startCarryOn()). Only once the user
    // said yes to it (confirmCarryOn()): a save nobody asked about -- Save
    // All on quit, a background save, the sync baseline -- puts nothing
    // back.
    if (!undoing && saveFinishesInterruptedFirst()) {
        // The put-back is the same whichever part is saved after it: Carry
        // On from one page's Save saves that page's part (#471), the other
        // staying staged for its own.
        if (!carryOnConfirmed) {
            refuse(QStringLiteral("The last save to this stick did not finish. Nothing was written. Open the page "
                                  "with your changes and press Carry On: Seabass then puts back what that save "
                                  "wrote and saves your changes again"));
            return;
        }
        holdLibraryReads();
        startCarryOn();
        return;
    }
    holdLibraryReads();
    beginSave();
    if (!m_writing) {
        m_libraryReads.reset();
        m_savingPart.clear();
    }
}

namespace
{
// The change whose noun and verb the summary's count goes by: the first
// that carries any of the count.
const PendingChange &countedFirst(const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    const auto counted =
        std::find_if(changes.begin(), changes.end(), [](const auto &change) { return change->unitsWritten() > 0; });
    return counted != changes.end() ? **counted : *changes.front();
}
}  // namespace

void LibraryEditSession::holdLibraryReads()
{
    // Taken before writing is set, both on this thread: no other save's
    // refusal runs in between.
    QStringList reads;
    for (const auto &change : changesInSavingPart()) {
        reads.append(change->libraryReadPaths());
    }
    m_libraryReads = reads.isEmpty() ? nullptr
                                     : m_registry->holdLibraryReads(reads, stickRoot(), m_libraryId, m_stickLabel);
}

void LibraryEditSession::beginSave()
{
    const std::vector<std::shared_ptr<PendingChange>> part = changesInSavingPart();
    m_savingUnit = countedFirst(part).unit();
    m_savingVerb = countedFirst(part).verb();
    m_savingOwner = part.front()->owner();
    // Undo Last Save is staged alone (undoLastSave() refuses while
    // anything else is pending), so the first change says what the save is.
    m_savingUndo = part.front()->id() == QLatin1String("undo:last-save");
    m_writeCancel = application::CancellationToken();
    m_cancelRequested = false;
    // Tree edits beside other edits: two saves, the other edits first
    // (m_savingHalf). The tree edits wait, staged, until the first is in.
    std::vector<std::shared_ptr<PendingChange>> others = changesReshapingTree(false);
    m_barFrom = 0;
    m_barTo = 0;
    if (!m_savingUndo && !others.empty() && others.size() < part.size()) {
        m_savingHalf = SaveHalf::First;
        m_firstHalfSummary.clear();
        m_firstHalfSkippedIds.clear();
        m_firstHalfChangedSinceStagedIds.clear();
        m_firstHalfFoundDoneIds.clear();
        m_firstHalfReorderedIds.clear();
        // Each half's share of the one bar by its units, one more each for
        // its backup and commit.
        int firstUnits = 1;
        for (const auto &change : others) {
            firstUnits += change->unitsWritten();
        }
        int treeUnits = 1;
        for (const auto &change : part) {
            treeUnits += change->reshapesPlaylistTree() ? change->unitsWritten() : 0;
        }
        m_barTo = std::clamp(static_cast<int>(static_cast<qint64>(kBothHalvesBar) * firstUnits
                                              / std::max(1, firstUnits + treeUnits)),
                             1, kBothHalvesBar - 1);
        qCInfo(lcSave) << "session: saving in two halves, other edits first, then the playlist tree";
        startSave(std::move(others));
    } else {
        m_savingHalf = SaveHalf::None;
        startSave(part);
    }
}

QString LibraryEditSession::saveRefusal(const std::vector<std::shared_ptr<PendingChange>> &changes, bool *saysStaged)
{
    const auto staysStaged = [&](const QString &said) {
        if (saysStaged && !said.isEmpty()) {
            *saysStaged = true;
        }
        return said;
    };
    // Nothing is backed up or written unless the stick at this session's
    // root is still its stick (#114): pulled and another one, one with the
    // same label say, mounted where it was, is never written to. And no
    // change may name a place outside that root, whatever path the page
    // that staged it held.
    QString refusal = notTheStickReason();
    if (refusal.isEmpty()) {
        const std::string root = stickRoot().toStdString();
        const bool outside = std::any_of(changes.begin(), changes.end(), [&](const auto &change) {
            const QStringList paths = change->targetPaths();
            return std::any_of(paths.begin(), paths.end(), [&](const QString &path) {
                return !path.isEmpty() && !application::pathIsAtOrUnder(path.toStdString(), root);
            });
        });
        if (outside) {
            refusal = QStringLiteral("These changes name a place that is not on %1. Nothing was written. Discard "
                                     "them and stage them again from the stick.")
                          .arg(m_stickLabel.isEmpty() ? QStringLiteral("this stick") : "USB Stick " + m_stickLabel);
        }
    }
    // A direct write holding this library in this process (a backup, a
    // restore, a clone, ...) keeps a save out too (#170).
    // A backup's or a restore's says what the padlock on Save says (#342).
    if (refusal.isEmpty()) {
        refusal = staysStaged(m_registry->jobRefusal(m_libraryId, QStringLiteral("save")));
    }
    if (refusal.isEmpty()) {
        refusal = m_registry->directWriteHoldRefusal(m_libraryId);
    }
    // So does a backup or a restore that has the stick under another id,
    // or under none (#402): its gate would only let SQLite say "unable to
    // open database file" halfway through the save.
    if (refusal.isEmpty()) {
        QStringList places{stickRoot()};
        for (const auto &change : changes) {
            places.append(change->targetPaths());
        }
        for (const QString &place : places) {
            if (place.isEmpty()) {
                continue;
            }
            if (const auto job = infrastructure::StickJobGate::instance().jobAt(pathFromQString(place))) {
                const QString purpose = QString::fromStdString(job->purpose);
                const QString name = m_stickLabel.isEmpty() ? QStringLiteral("this stick") : m_stickLabel;
                refusal = staysStaged(EditSessionRegistry::jobRefusalSentence(purpose, name, QStringLiteral("save")));
                break;
            }
        }
    }
    // Nor while a restore replaces a stick a change copies from (#342):
    // the save would read that stick's files half rewritten, and write
    // them into this one.
    if (refusal.isEmpty()) {
        for (const auto &change : changes) {
            for (const QString &source : change->sourcePaths()) {
                refusal = staysStaged(m_registry->readRefusal(source, QStringLiteral("saveFrom")));
                if (!refusal.isEmpty()) {
                    return refusal;
                }
            }
        }
    }
    // Nor from another stick in the place of the one these changes copy
    // from; the same stick pulled and put back goes on. Asked again as the
    // save reads there (StickSourceMoment).
    if (refusal.isEmpty()) {
        for (const auto &change : changes) {
            const PendingChange::SourceStick from = change->sourceStick();
            if (from.strongId.isEmpty()) {
                continue;
            }
            refusal = staysStaged(stickSourceReplaced(from.strongId, m_registry->strongStickIdentityAt(from.root)));
            if (!refusal.isEmpty()) {
                return refusal;
            }
        }
    }
    // Nor while another stick these changes copy from is being saved: the
    // tracks would take its library halfway written (#371). And not while
    // a save of another stick copies from this one: what it copies would
    // change under it. Both asked and held on this thread, so of two
    // saves copying from each other one is refused.
    if (refusal.isEmpty()) {
        QStringList reads;
        for (const auto &change : changes) {
            reads.append(change->libraryReadPaths());
        }
        refusal = m_registry->librarySourceRefusal(reads, stickRoot());
    }
    if (refusal.isEmpty()) {
        refusal = m_registry->libraryReadRefusal(stickRoot());
    }
    return refusal;
}

std::vector<std::shared_ptr<PendingChange>> LibraryEditSession::changesReshapingTree(bool reshaping) const
{
    std::vector<std::shared_ptr<PendingChange>> out;
    for (const auto &change : m_changes) {
        if (inSavingPart(*change) && change->reshapesPlaylistTree() == reshaping) {
            out.push_back(change);
        }
    }
    return out;
}

bool LibraryEditSession::inSavingPart(const PendingChange &change) const
{
    return m_savingPart.isEmpty() || (change.owner() == FreeUpSpaceOwner) == (m_savingPart == FreeUpSpaceOwner);
}

std::vector<std::shared_ptr<PendingChange>> LibraryEditSession::changesInSavingPart() const
{
    std::vector<std::shared_ptr<PendingChange>> out;
    std::copy_if(m_changes.begin(), m_changes.end(), std::back_inserter(out),
                 [this](const auto &change) { return inSavingPart(*change); });
    return out;
}

QStringList LibraryEditSession::stagedOwners() const
{
    QStringList owners;
    for (const auto &change : m_changes) {
        if (const QString owner = change->owner(); !owners.contains(owner)) {
            owners << owner;
        }
    }
    return owners;
}

std::vector<std::string> LibraryEditSession::placesStagedChangesNeed() const
{
    std::vector<std::string> places;
    for (const auto &change : m_changes) {
        if (change->owner() == FreeUpSpaceOwner) {
            continue;
        }
        for (const QString &place : change->stickPlacesNeeded() + change->sourcePaths()) {
            if (!place.isEmpty()) {
                places.push_back(place.toStdString());
            }
        }
    }
    return places;
}

bool LibraryEditSession::stagedChangeNeeds(const QString &place) const
{
    // A page asks this of every row: the places are gathered and folded
    // once for the changes staged now, not once a row.
    // Weak: an unstaged change is not kept alive for this, and one gone is
    // never taken for another at its address.
    const bool same = m_neededFor.size() == m_changes.size()
        && std::equal(m_changes.begin(), m_changes.end(), m_neededFor.begin(),
                      [](const auto &change, const auto &seen) { return seen.lock() == change; });
    if (!same) {
        m_needed = application::PathsAtOrUnder(placesStagedChangesNeed());
        m_neededFor.assign(m_changes.begin(), m_changes.end());
    }
    return m_needed.anyAtOrUnder(place.toStdString());
}

namespace
{
// Whether `change` is in the part the page `owner` saves and discards:
// Free Up Space's, or the other page's (#471).
bool inPartOf(const PendingChange &change, const QString &owner)
{
    return (change.owner() == FreeUpSpaceOwner) == (owner == FreeUpSpaceOwner);
}
}  // namespace

int LibraryEditSession::pendingCountOf(const QString &owner) const
{
    return static_cast<int>(
        std::count_if(m_changes.begin(), m_changes.end(), [&](const auto &change) { return inPartOf(*change, owner); }));
}

QStringList LibraryEditSession::pendingDescriptionsOf(const QString &owner) const
{
    QStringList lines;
    for (const auto &change : m_changes) {
        if (inPartOf(*change, owner)) {
            lines << change->description();
        }
    }
    return lines;
}

bool LibraryEditSession::discardPart(const QString &owner)
{
    QStringList ids;
    for (const auto &change : m_changes) {
        if (inPartOf(*change, owner)) {
            ids << change->id();
        }
    }
    // Everything staged is that page's: the discard of the session.
    if (!m_writing && ids.size() == static_cast<int>(m_changes.size())) {
        discard();
        return true;
    }
    // Nothing of that page's: nothing goes, the other page's least of all.
    if (ids.isEmpty()) {
        return true;
    }
    if (m_writing) {
        const bool beingSaved = std::any_of(m_changes.begin(), m_changes.end(), [&](const auto &change) {
            return inPartOf(*change, owner) && inSavingPart(*change);
        });
        if (beingSaved) {
            // The save writes this part: it goes only while the save waits
            // for its pulled stick and has written nothing (#229), after the
            // save has stopped.
            if (!waitingForPulledStick()) {
                return false;
            }
            m_discardPartAfterWrite = owner;
            cancelWrite();
            return true;
        }
        // No part of the running save: its worker holds the changes it
        // writes, and its end erases those by id.
        const std::set<QString> wanted(ids.begin(), ids.end());
        m_changes.erase(std::remove_if(m_changes.begin(), m_changes.end(),
                                       [&](const auto &c) { return wanted.count(c->id()) > 0; }),
                        m_changes.end());
        updateOwner();
        emit pendingChanged();
    } else {
        unstageAll(ids);
    }
    // The pages that keep their own list of what they staged forget it on
    // changesDiscarded: told only when their changes went, never when Free
    // Up Space's did beside them (#471). Free Up Space's lists follow
    // pendingChanged.
    if (owner != FreeUpSpaceOwner || m_changes.empty()) {
        emit changesDiscarded();
    }
    return true;
}

void LibraryEditSession::startSave(std::vector<std::shared_ptr<PendingChange>> changes)
{
    m_writeNotice.clear();
    m_waitingToPutBack = false;
    // The second half has none of them, and the dialog keeps what it said.
    if (m_savingHalf != SaveHalf::Second) {
        m_deletesTogether = DeleteTracksChange::deletedTogetherIn(changes);
    }
    // No total yet: the save loop announces its one bar, with the undo
    // copy, the items and the commit in one total (#58), as soon as it
    // knows the count, and until then the bar sweeps.
    // In a save of two halves each half has its stretch of one bar
    // (m_barFrom, m_barTo), so the second does not start it over.
    setHalfProgress(QStringLiteral("Preparing"), 0, 0);
    {
        QStringList sources;
        for (const auto &change : changes) {
            sources.append(change->sourcePaths());
        }
        m_sourceReads = sources.isEmpty() ? nullptr : m_registry->holdSaveReadingFrom(sources);
    }
    setWriting(true);

    auto bridge = makeMainThreadShared<SaveProgressBridge>();
    connect(bridge.get(), &QtProgressReporter::started, this,
            [this](const QString &, int total) { setHalfProgress(m_writeLabel, 0, total); });
    connect(bridge.get(), &QtProgressReporter::progressed, this,
            [this](int current) { setHalfProgress(m_writeLabel, current, m_halfTotal); });
    connect(bridge.get(), &QtProgressReporter::warningRaised, this,
            [this](const QString &text) { setHalfProgress(text, m_halfCurrent, m_halfTotal); });

    // From the worker; run here.
    const auto notice = [bridge = std::weak_ptr(bridge), self = QPointer(this)](const QString &text, bool puttingBack) {
        const auto there = bridge.lock();
        if (!there) {
            return;
        }
        QMetaObject::invokeMethod(
            there.get(),
            [self, text, puttingBack] {
                if (self && self->m_writing) {
                    self->m_writeNotice = text;
                    self->m_waitingToPutBack = puttingBack;
                    emit self->writeProgressChanged();
                }
            },
            Qt::QueuedConnection);
    };

    QString rekordboxPath = m_rekordboxPath;
    QString enginePath = m_enginePath;
    application::CancellationToken cancel = m_writeCancel;
    // The stick as the save names it mid sentence, and to begin one.
    const QString stickName = m_stickLabel.isEmpty() ? QStringLiteral("the stick") : "USB Stick " + m_stickLabel;
    const QString StickName = m_stickLabel.isEmpty() ? QStringLiteral("The stick") : "USB Stick " + m_stickLabel;
    auto waitedForStick = std::make_shared<std::atomic<bool>>(false);
    m_waitedForStick = waitedForStick;
    auto waitOver = std::make_shared<std::atomic<bool>>(false);
    m_waitOver = waitOver;
    auto heldBefore = std::make_shared<std::map<std::string, LibraryCatalogCache::HeldStamp>>();
    m_pulledWhileWriting = false;
    m_discardAfterWrite = false;
    m_discardPartAfterWrite.clear();
    // The stick this save writes, as it was when the session first knew
    // it: a stick that goes during the wait is written only if this very
    // one comes back to its place (#229).
    const std::string stickIdentity =
        (m_stickIdentity.isEmpty() ? m_registry->strongStickIdentityAt(stickRoot()) : m_stickIdentity).toStdString();
    const std::string stickSerial = m_stickSerial;

    // Where the save measures the stick's writing (stick_write_costs.hpp).
    const std::string speedRoot = stickRoot().toStdString();
    const std::string speedLabel = m_stickLabel.toStdString();

    // The second half of one click spares the first half's records when
    // the stick is tight, and names them in the stick's note of a save in
    // progress: Undo Last Save restores them too, after a crash as well.
    // So does Carry On for a click cut off in its second half. Putting
    // back, it spares the first half's (m_carryOnKept) and names them
    // before the cut-off records it restores from; those it needs only
    // until the put-back has gone through, and the tidy-up runs only
    // then, so they may go to make room for the save after it. Saving,
    // the first half's are m_lastBackups (put back there by the restore).
    // Without this the tidy-up of a stick short of room deleted the first
    // half's record, and Undo Last Save took back only half.
    std::vector<std::string> spare;
    bool noteReplaced = false;
    if (m_savingHalf == SaveHalf::Second || m_carryOn == CarryOn::Restoring || m_carryOn == CarryOn::Saving) {
        noteReplaced = m_replacedUnreadableNote;
        const bool puttingBack = m_carryOn == CarryOn::Restoring;
        for (const auto *backups : {&m_lastBackups, &m_carryOnKept}) {
            if (puttingBack && backups == &m_lastBackups) {
                continue;
            }
            for (const UndoableBackup &backup : *backups) {
                if (std::find(spare.begin(), spare.end(), backup.id.toStdString()) == spare.end()) {
                    spare.push_back(backup.id.toStdString());
                }
            }
        }
    }
    m_replacedUnreadableNote = noteReplaced;
    // What Undo Last Save restores as Save is pressed: a prune of old
    // backups in this save reads it here, not when it was staged.
    std::vector<std::string> undoMayNeed;
    for (const UndoableBackup &backup : m_lastBackups) {
        undoMayNeed.push_back(backup.id.toStdString());
    }
    // What the changes staged beside Free Up Space read, as Save is
    // pressed: its part leaves those places alone (#471).
    const std::vector<std::string> stagedNeed = placesStagedChangesNeed();
    const bool undoing = m_savingUndo;
    const bool secondHalf = m_savingHalf == SaveHalf::Second;
    const bool mayFollowUnfinished = !undoing && m_carryOn == CarryOn::None && !secondHalf;
    const bool knowsUnfinished = m_interruptedSave;
    // Carry On's save: the first half's fingerprints, compared with each
    // file before the save first writes it (#413). The stick was out since
    // the first half, and Carry On compares only the cut-off half's files.
    const UndoFingerprints checkFirst = m_carryOn == CarryOn::Saving ? m_undoFingerprints : UndoFingerprints{};
    // Never "nothing was changed" in the second half: the first is on the stick.
    const QString nothingChanged = secondHalf ? QStringLiteral("nothing more was changed") : QStringLiteral("nothing was changed");
    const QString NothingChanged = "N" + nothingChanged.mid(1);
    const QString wroteNothing = secondHalf ? QStringLiteral("Seabass wrote nothing more") : QStringLiteral("Seabass wrote nothing");
    qCInfo(lcSave) << "session: save queued," << changes.size() << "change(s)";
    m_watcher.setFuture(QtConcurrent::run([changes,
                                           rekordboxPath,
                                           enginePath,
                                           cancel,
                                           bridge,
                                           stickName,
                                           StickName,
                                           waitedForStick,
                                           waitOver,
                                           stickIdentity,
                                           stickSerial,
                                           heldBefore,
                                           speedRoot,
                                           speedLabel,
                                           spare,
                                           noteReplaced,
                                           undoMayNeed,
                                           stagedNeed,
                                           notice,
                                           undoing,
                                           secondHalf,
                                           mayFollowUnfinished,
                                           knowsUnfinished,
                                           nothingChanged,
                                           NothingChanged,
                                           wroteNothing,
                                           checkFirst,
                                           registry = m_registry,
                                           held = m_heldStickLocks]() {
        qCInfo(lcSave) << "worker: started";
        // What this save is doing, and a watchdog that says so when it stops (#144).
        save_activity::Scope activity;
        // The one question its person waits for: where Windows can't say who
        // has a library file open, the open shared with nobody is made in it,
        // once for a file it finds free and again every few seconds for one
        // it finds held, and never from a loop (#520).
        const infrastructure::HeldOpenQuestion heldOpenQuestion;
        save_activity::stage(QStringLiteral("worker: started"));
        SaveLoopResult result;
        QString refusal = refuseIfDjSoftwareRunning();
        if (!refusal.isEmpty()) {
            result.error = refusal;
            return result;
        }
        try {
            const QString &any = rekordboxPath.isEmpty() ? enginePath : rekordboxPath;
            const std::string lockDir = infrastructure::backup::backupDirForCatalogPath(any.toStdString());
            // Taken by the caller already (setHeldStickLocks()), or now.
            std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>> locks;
            if (!held || held->empty()) {
                try {
                    locks = infrastructure::backup::acquireStickLocks({lockDir});
                } catch (const infrastructure::backup::StickBusyError &) {
                    result.stickBusy = true;
                    throw;
                } catch (const std::exception &e) {
                    // The lock makes its folder: on a stick with nothing free
                    // that is the first write to fail (#470).
                    if (!isStickFull(e)) {
                        throw;
                    }
                    result.noRoom = true;
                    result.error = QString::fromStdString(stickFullMessage(true));
                    return result;
                }
            }
            auto status = [bridge](const QString &text) { bridge->warn(text.toStdString()); };
            qCInfo(lcSave) << "worker: stick locked";
            save_activity::stage(QStringLiteral("worker: stick locked"));
            // The background prefetches on this stick stop, and the save
            // replaces nothing until the last of them has let go of its
            // files (#229). Waited for on their own signal, as long as it
            // takes; the page says so after a moment, and Cancel, the
            // stick going and not coming back, or the end of the process
            // end the wait with nothing written.
            // The catalogs as they are before the wait, and so as the
            // changes saw them: if the stick goes, nothing may have
            // written them by the time it is back.
            // With them the analysis files the changes are about to write,
            // as their backups name them: a player writes memory cues into
            // those without touching export.pdb. The context is the one
            // the save then runs in, so the lookup is not made twice.
            std::optional<SaveContext> ctx;
            // What earlier saves measured of this stick in this port: the
            // routes FormatWriteSession picks are costed with it.
            const std::optional<StickWriteKey> writeKey = stickWriteKeyFor(speedRoot, speedLabel);
            const std::optional<SaveContext::StickWriteCosts> writeCosts =
                writeKey ? std::optional(loadStickWriteCosts(*writeKey)) : std::nullopt;
            const auto newContext = [&] {
                ctx.emplace(cancel, *bridge, status, rekordboxPath, enginePath);
                ctx->spareBackupsOfThisClick(spare);
                ctx->setReplacedUnreadableNote(noteReplaced);
                ctx->setBackupsUndoMayNeed(undoMayNeed);
                ctx->setPlacesStagedChangesNeed(stagedNeed);
                ctx->checkBeforeWriting(checkFirst);
                if (writeCosts) {
                    ctx->setStickWriteCosts(*writeCosts);
                }
            };
            newContext();
            std::vector<std::string> declared;
            std::vector<std::string> analysisFiles = analysisFilesWrittenBy(changes, *ctx, rekordboxPath, declared);
            infrastructure::StickCatalogStamps catalogsBefore = infrastructure::stampStickCatalogs(
                rekordboxPath.toStdString(), enginePath.toStdString(), analysisFiles);
            bool waitedForFile = false;
            bool lookUpAgain = false;
            QString goneFile;  // deleted while the save waited
            std::string heldPath;  // for the log: every analysis file has the same few names
            std::string heldBy;    // the program, by name only where Windows gave it (#520)
            application::PrefetchRegistry::WaitOptions wait;
            wait.cancel = cancel;
            wait.stickIdentity = stickIdentity;
            wait.stickSerial = stickSerial;
            wait.onWaiting = [status, stickName](const std::string &what) {
                save_activity::stage(QStringLiteral("waiting: for the background reads of the stick to finish"));
                status("Waiting for " + (what.empty() ? QStringLiteral("Seabass") : QString::fromStdString(what))
                       + " to finish reading " + stickName + "...");
            };
            wait.onStickGone = [status, StickName, secondHalf, waitedForStick, &waitedForFile, &lookUpAgain, &goneFile] {
                save_activity::stage(QStringLiteral("waiting: for the stick to come back"));
                waitedForStick->store(true);
                goneFile.clear();
                waitedForFile = false;  // everything is checked once it is back
                lookUpAgain = true;     // a lookup may have run as it went
                status(StickName
                       + (secondHalf ? " was removed. Your other edits are saved; the folder moves and new folders are not "
                                       "yet. Plug the same stick back in to carry on, or cancel."
                                     : " was removed. Nothing was changed. Plug the same stick back in to carry on, or "
                                       "cancel."));
            };
            wait.onStickBack = [status, StickName] {
                save_activity::stage(QStringLiteral("worker: the stick is back, checking it"));
                status(StickName + " is back. Checking it before carrying on...");
            };
            // Another program that has a file open the save will write:
            // waited for now, with nothing written, rather than halfway
            // (#271).
            // One pace for this wait (#541): a file found held is asked about
            // again only every QuestionPace::Every, one found free every time,
            // so the save starts on an answer of that same look. The holder's
            // name comes with a library file's answer; for any other file it
            // is asked once in the wait.
            infrastructure::QuestionPace pace;
            std::map<std::string, std::string> namesOf;
            const auto heldOf = [&waitedForFile, &lookUpAgain, &goneFile, &heldPath, &heldBy, &pace,
                                 &namesOf](const std::vector<std::string> &files) {
                for (const std::string &file : files) {
                    const std::filesystem::path path = pathFromUtf8(file);
                    std::error_code ec;
                    const bool missing = waitedForFile && !std::filesystem::exists(path, ec);
                    std::error_code folderEc;
                    if (missing && !ec && std::filesystem::is_directory(path.parent_path(), folderEc)) {
                        // Deleted: its folder is still there.
                        goneFile = pathToQString(path.filename());
                        return std::string();
                    }
                    // Missing with its folder: the stick is on its way
                    // out, and the registry about to hear of it.
                    std::optional<infrastructure::FileHolders> told;
                    bool asked = false;
                    const bool held = missing || pace.held(file, [&] {
                        asked = true;
                        bool found = infrastructure::fileIsHeldOpenForAPerson(file, &told);
                        if (found && infrastructure::letGoOfFile()) {
                            infrastructure::letGoOfFile()(file);
                            found = infrastructure::fileIsHeldOpenForAPerson(file, &told);
                        }
                        return found;
                    });
                    if (!held || missing) {
                        // Found free, or the stick on its way out: a later
                        // holder is named as itself (#541).
                        namesOf.erase(file);
                    }
                    if (held) {
                        waitedForFile = true;
                        lookUpAgain = true;
                        heldPath = file;
                        const auto known = namesOf.find(file);
                        if (asked && told) {
                            heldBy = infrastructure::holderName(*told);
                        } else if (asked && infrastructure::asksWhoHasOpen(file)) {
                            // The test hook said held without asking.
                            heldBy = infrastructure::holderName(infrastructure::whoHasOpen(file));
                        } else if (known != namesOf.end()) {
                            heldBy = known->second;
                        } else {
                            heldBy = infrastructure::holderName(infrastructure::whoHasOpen(file));
                        }
                        // Not one asked while the stick is away: nobody has
                        // the file then.
                        if (!missing) {
                            namesOf[file] = heldBy;
                        }
                        return pathToUtf8(path.filename());
                    }
                }
                return std::string();
            };
            wait.heldFile = [&] {
                std::string held = heldOf(declared);
                while (held.empty() && goneFile.isEmpty() && std::exchange(lookUpAgain, false)) {
                    // The lookup may have needed the very file that was
                    // held (export.pdb names the analysis files): made
                    // again, in a context that remembers nothing of the
                    // first. What it adds is stamped and waited for too.
                    newContext();
                    declared.clear();
                    std::vector<std::string> added = analysisFilesWrittenBy(changes, *ctx, rekordboxPath, declared);
                    std::erase_if(added, [&](const std::string &file) { return catalogsBefore.contains(file); });
                    catalogsBefore.merge(infrastructure::stampStickCatalogs({}, {}, added));
                    analysisFiles.insert(analysisFiles.end(), added.begin(), added.end());
                    held = heldOf(declared);
                }
                return held;
            };
            wait.onFileHeld = [notice, stickName, undoing, secondHalf, &heldPath, &heldBy](const std::string &file) {
                if (file.empty()) {
                    save_activity::stage(QStringLiteral("worker: carrying on after the wait"));
                    qCInfo(lcSave) << "worker: no longer waiting for a file another program holds";
                } else {
                    save_activity::stage(QStringLiteral("waiting: for %1, which another program holds")
                                             .arg(QString::fromStdString(heldPath)));
                    qCInfo(lcSave) << "worker: waiting for" << QString::fromStdString(heldPath) << "which"
                                   << QString::fromStdString(heldBy) << "holds";
                }
                // A program by name only where Windows gave it (#520).
                const bool named = heldBy != "another program";
                const QString who = named ? QString::fromStdString(heldBy) : QStringLiteral("Another program");
                const QString that = named ? QString::fromStdString(heldBy) : QStringLiteral("that program");
                notice(file.empty() ? QString()
                       : undoing    ? QStringLiteral("%3 has %1 on %2 open. Undo carries on as soon as %4 lets go. Nothing has "
                                                     "been written yet.")
                                       .arg(QString::fromStdString(file), stickName, who, that)
                       // Never "nothing has been written": the first half is in.
                       : secondHalf ? QStringLiteral("%3 has %1 on %2 open. Your other edits are saved. Seabass saves the "
                                                     "folder moves and new folders as soon as %4 lets go, and Cancel keeps "
                                                     "them waiting.")
                                          .arg(QString::fromStdString(file), stickName, who, that)
                                    : QStringLiteral("%3 has %1 on %2 open. Seabass saves as soon as %4 lets go. Nothing "
                                                     "has been written yet, and Cancel keeps your changes.")
                                          .arg(QString::fromStdString(file), stickName, who, that),
                       false);
            };
            // Set as the wait ends Clear, before the save may write: a
            // Discard from then on leaves it alone.
            wait.onClear = [waitOver] { waitOver->store(true); };
            // normal: the root of ".../PIONEER/" is the stick, not PIONEER.
            save_activity::stage(QStringLiteral("worker: entering the stick's write scope"));
            application::PrefetchRegistry::WriteScope reads = application::PrefetchRegistry::instance().beginWrite(
                infrastructure::paths::normalStickRootForCatalogPath(any.toStdString()), wait);
            waitOver->store(true);
            save_activity::stage(QStringLiteral("worker: write scope entered"));
            switch (reads.entered()) {
            case application::PrefetchRegistry::Entered::Cancelled:
            case application::PrefetchRegistry::Entered::Quitting:
                qCInfo(lcSave) << "worker: stopped while waiting for the background reads";
                result.cancelled = true;
                return result;
            case application::PrefetchRegistry::Entered::StickGone:
                result.error = StickName
                               + " was removed; " + nothingChanged
                               + ". What was plugged back in could not be verified as the same stick.";
                return result;
            case application::PrefetchRegistry::Entered::StickElsewhere:
                result.error = StickName
                               + " was removed and plugged back in at another place; " + nothingChanged
                               + ". Leave this page and open the stick again from the stick list.";
                return result;
            case application::PrefetchRegistry::Entered::LibraryClosed:
                result.error = "The library was closed while the save waited for it; " + nothingChanged + ".";
                return result;
            case application::PrefetchRegistry::Entered::Clear:
                break;
            }
            if (reads.stickCameBack()) {
                // The lock taken before the wait was on the filesystem
                // that went away; another task may hold the one on the
                // filesystem that came back. One handed over goes too, and
                // the one taken again goes back to its holder, which still
                // writes after the save (an import taking off the files it
                // copied ahead and the save did not take).
                locks.clear();
                if (held) {
                    held->clear();
                }
                try {
                    locks = infrastructure::backup::acquireStickLocks({lockDir});
                } catch (const infrastructure::backup::StickBusyError &) {
                    // Said as the first attempt says it: a caller waiting
                    // for the lock to come free (a Save owed) knows it.
                    result.stickBusy = true;
                    result.error = StickName
                                   + " was removed and is back, but another Seabass task is writing it now; "
                                   + nothingChanged + ".";
                    return result;
                }
                if (held) {
                    *held = std::move(locks);
                    locks.clear();
                }
                // Nobody knows what happened to it while it was away.
                const std::vector<std::string> problems =
                    stickProblemsBeforeCarryingOn(rekordboxPath.toStdString(), enginePath.toStdString());
                if (!problems.empty()) {
                    QStringList found;
                    for (const std::string &problem : problems) {
                        found << QString::fromStdString(problem);
                    }
                    result.error = StickName + " was removed and is back, but " + found.join(QStringLiteral("; "))
                                   + ". " + NothingChanged
                                   + ". Run Check and Repair on the stick, or restore it from a backup.";
                    return result;
                }
            }
            if (!goneFile.isEmpty()) {
                result.error = goneFile + " is no longer on " + stickName
                               + ": another program removed it while Seabass waited. " + wroteNothing
                               + ". Open the stick again to see what is on it now.";
                return result;
            }
            if (reads.stickCameBack() || waitedForFile) {
                // Sound, but written elsewhere while it was away (another
                // computer, a player): what was staged was made on what
                // it was. After the check above, so damage is named as
                // damage.
                const std::vector<std::string> changed = infrastructure::stickCatalogsChangedSince(
                    catalogsBefore, rekordboxPath.toStdString(), enginePath.toStdString(), analysisFiles,
                    reads.stickCameBack() ? infrastructure::Unread::Changed : infrastructure::Unread::BySizeAndTime);
                if (!changed.empty()) {
                    QStringList names;
                    for (const std::string &name : changed) {
                        names << QString::fromStdString(name);
                    }
                    result.error = StickName
                                   + (reads.stickCameBack() ? " was changed elsewhere while Seabass waited for it to come back ("
                                                            : " was changed by another program while Seabass waited for it (")
                                   + names.join(QStringLiteral(", "))
                                   + "). " + wroteNothing + ". Open the stick again to see what is on it now.";
                    return result;
                }
            }
            // The last save did not finish, and nothing was put back since
            // (Carry On and Undo do that): not on top of a damaged library
            // (#418). The note also tells of one this session does not know.
            // Only while its records are all there: without them Undo Last
            // Save cannot mend it, and nobody could ever save again.
            const std::vector<std::string> unfinished =
                knowsUnfinished ? undoMayNeed : infrastructure::backup::interruptedSaveRecords(lockDir);
            const auto thereToUndo = [&](const std::string &id) {
                return infrastructure::backup::FilesystemBackupStore(lockDir).isRestorable(id);
            };
            if (mayFollowUnfinished && !unfinished.empty()
                && std::all_of(unfinished.begin(), unfinished.end(), thereToUndo)) {
                std::vector<UndoableBackup> records;
                for (const std::string &id : unfinished) {
                    records.push_back({QString::fromStdString(lockDir), QString::fromStdString(id), {}, {}});
                }
                std::set<std::string> backedUp;
                for (const std::string &file : recordFilesOf(records)) {
                    backedUp.insert(application::normalizedPathKey(file));
                }
                const auto [damaged, mended, staysSo, notChecked, stickFails] = damagedByUnfinishedSave(
                    rekordboxPath.toStdString(), enginePath.toStdString(),
                    infrastructure::backup::FilesystemBackupStore(lockDir).archiveFileOf(unfinished.front()), backedUp);
                if (!stickFails.empty()) {
                    result.error = QStringLiteral("The last save to %1 did not finish. Seabass can't read %2 on it%4, "
                                                  "so the stick itself may be "
                                                  "failing or not plugged in properly. %3, and your changes are still "
                                                  "staged. Take the stick out and plug it in again, then press Save "
                                                  "again. If this comes back, check the stick for errors.")
                                       .arg(stickName, QString::fromStdString(stickFails), wroteNothing,
                                            stickFails.ends_with("libraries")
                                                ? QString()
                                                : QStringLiteral(", and another file there doesn't read either"));
                    return result;
                }
                // Not checked is not damaged: the undo is only the way out
                // when checking never works (#418).
                if (damaged.empty() && !notChecked.empty()) {
                    result.error = QStringLiteral("The last save to %1 did not finish, and %2, so Seabass cannot tell "
                                                  "whether it is whole. %3, and your changes are still staged. Close any "
                                                  "other program that uses the stick, and make sure that this computer "
                                                  "has free room, then press Save again. If it keeps saying this, "
                                                  "press Discard and Undo Last Save (if it is not offered, close "
                                                  "Seabass and start it again): it discards your changes and puts the "
                                                  "library back as it was before that save.")
                                       .arg(stickName, QString::fromStdString(notChecked), wroteNothing);
                    return result;
                }
                if (!damaged.empty()) {
                    const auto name = [](const std::set<std::string> &libraries) {
                        return libraries.size() > 1 ? QStringLiteral("the rekordbox and Engine libraries")
                                                    : QString::fromStdString(*libraries.begin());
                    };
                    std::set<std::string> all = mended;
                    all.insert(staysSo.begin(), staysSo.end());
                    const QString are = name(all) + (all.size() > 1 ? QStringLiteral(" are") : QStringLiteral(" is"));
                    if (staysSo.empty()) {
                        result.error = QStringLiteral("The last save to %1 did not finish, and %2 damaged, so %3. Discard your "
                                                      "changes, then press Undo Last Save: it puts %4 back as it was before "
                                                      "that save (if it is not offered, close Seabass and start it "
                                                      "again). If that does not work and you have a full backup of the "
                                                      "stick, put that back: press Restore\u2026 in Manage Backups.")
                                           .arg(stickName, are, wroteNothing,
                                                all.size() > 1 ? QStringLiteral("each") : QStringLiteral("the library"));
                        return result;
                    }
                    // Only an undo or a full backup ends this refusal, so both
                    // are said, the undo with what it costs.
                    result.error =
                        QStringLiteral("The last save to %1 did not finish, and %2 damaged, so %3. Your changes are still "
                                       "staged. Undo Last Save %4can't repair %5: what is damaged there is not in the backup "
                                       "of that save. If you have a full backup of the stick, put it back: press Restore\u2026 "
                                       "in Manage Backups. If you have none, press Discard and Undo Last Save (if it is not "
                                       "offered, close Seabass and start it again). It discards your changes and takes the "
                                       "last save back. What it can't repair stays damaged, but Seabass can then save "
                                       "changes to the rest of the stick again.")
                            .arg(stickName, are, wroteNothing,
                                 mended.empty() ? QString() : QStringLiteral("can put %1 back, but ").arg(name(mended)),
                                 mended.empty() ? (all.size() > 1 ? QStringLiteral("them") : QStringLiteral("it"))
                                                : name(staysSo));
                    return result;
                }
            }
            // What the catalog cache holds, and whether it matches the
            // stick, as the last thing before the first write: a format
            // the save edits only playlists of is refreshed afterwards
            // only from an entry that matched here (refreshPlaylists()).
            // Read below.
            for (const auto &[format, path] : {std::pair{"rekordbox", rekordboxPath},
                                               std::pair{"onelibrary", rekordboxPath},
                                               std::pair{"engine", enginePath}}) {
                if (!path.isEmpty()) {
                    (*heldBefore)[format] = LibraryCatalogCache::instance().heldStamp(format, path.toStdString());
                }
            }
            // And one that opens a file halfway. Cancel then ends the wait,
            // and the save goes back. Going back is waited for without
            // limit: giving up would leave Engine and rekordbox different.
            // Unless the stick goes or Seabass quits; the note of a save in
            // progress stays on the stick then, and Undo is offered.
            std::optional<std::chrono::steady_clock::time_point> since;
            bool said = false;
            const infrastructure::WaitForOpenFiles openFiles(
                [&](const std::string &file) {
                    save_activity::stage(QStringLiteral("waiting: for %1, which another program holds")
                                             .arg(QString::fromStdString(file)));
                    const auto now = std::chrono::steady_clock::now();
                    since = since.value_or(now);
                    const bool puttingBack = infrastructure::puttingBackOnThisThread();
                    if (reads.interrupted() || (!puttingBack && cancel.cancelled())) {
                        return false;
                    }
                    if (!said && now - *since > std::chrono::seconds(1)) {
                        said = true;
                        qCInfo(lcSave) << "worker: waiting for" << QString::fromStdString(file)
                                       << "which another program holds";
                        const QString name = QString::fromStdString(pathToUtf8(pathFromUtf8(file).filename()));
                        notice(puttingBack
                                   ? QStringLiteral("Another program has %1 open. Seabass is putting %2 back as it was "
                                                    "and waits for that program. Do not remove the stick. If you "
                                                    "close Seabass now, Undo Last Save is offered next time.")
                                         .arg(name, stickName)
                                   : QStringLiteral("Another program has %1 open. %2 carries on as soon as that "
                                                    "program lets go. Do not remove %3.")
                                         .arg(name, undoing ? QStringLiteral("Undo") : QStringLiteral("Seabass"), stickName),
                               puttingBack);
                    }
                    return true;
                },
                [&] {
                    save_activity::stage(QStringLiteral("loop: carrying on after the wait"));
                    since.reset();
                    if (std::exchange(said, false)) {
                        notice(QString(), false);
                    }
                });
            // A pull from here on: the changes that may skip stop and say
            // so (#232).
            ctx->setStickWentAway([&reads] { return reads.interrupted(); });
            ctx->setStickWasPulled([&reads] { return reads.stickWent(); });
            // Asked on the registry's thread, which never waits for a save.
            ctx->setStickIdentityLookup([registry, &reads](const QString &root) -> std::optional<QString> {
                auto asked = std::make_shared<std::promise<QString>>();
                std::future<QString> answer = asked->get_future();
                QMetaObject::invokeMethod(
                    registry, [registry, root, asked] { asked->set_value(registry->strongStickIdentityAt(root)); },
                    Qt::QueuedConnection);
                asked.reset();
                while (answer.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
                    if (reads.interrupted()) {
                        return std::nullopt;
                    }
                }
                try {
                    return answer.get();
                } catch (const std::future_error &) {
                    return std::nullopt;  // the registry went first
                }
            });
            SaveStickWatch stickWatch(speedRoot, writeKey);
            try {
                save_activity::stage(QStringLiteral("worker: running the changes"));
                if (secondHalf) {
                    ctx->noteUndoneWithTheSaveBefore();
                }
                result = runSaveLoop(changes, *ctx);
            } catch (const std::exception &e) {
                // Nobody knows how far it got: the backups and the note
                // stay, and with them the undo.
                result = {};
                result.error = QString::fromStdString(e.what());
                // As at the end of the loop (#521), the flush too (#523).
                ctx->closeWriters();
                if (const std::string stick = ctx->stickRoot(); !stick.empty()) {
                    infrastructure::flushFilesystemOf(stick);
                }
                result.inDoubt = ctx->aFlushWasLost();
                if (result.inDoubt && !result.error.contains(QString::fromUtf8(StickDidNotTakeIt::NotTaken))) {
                    result.error += QStringLiteral(". ") + lostFlushText(*ctx, changes, true, ctx->hasBackups());
                }
                result.unfinished = ctx->noteStands();
                result.backups = ctx->takeBackups();
                result.carryOnStamps = ctx->carryOnStamps();
            }
            result.replacedUnreadableNote = ctx->replacedUnreadableNote();
            result.removedWithoutUndoCopy = ctx->removedWithoutUndoCopy();
            result.wentWithoutUndoCopy = ctx->wentWithoutUndoCopy();
            save_activity::stage(QStringLiteral("worker: loop returned"));
            // Here, not in onSaveFinished(): the prefetches this save kept
            // out run again as soon as `reads` lets go, and must find the
            // cache already told (followUpCatalogCache()).
            // Its own try: the changes landed by now, and a cache that
            // could not be told is no reason to report the save failed.
            // onSaveFinished() then invalidates every catalog it touched.
            try {
                followUpCatalogCache(cacheFollowUpOf(changes, result), rekordboxPath, enginePath, *heldBefore, reads);
                result.catalogCacheFollowedUp = true;
            } catch (const std::exception &e) {
                qCWarning(lcSave) << "worker: catalog cache not followed up, read again in full:" << e.what();
            } catch (...) {
                qCWarning(lcSave) << "worker: catalog cache not followed up, read again in full";
            }
            save_activity::stage(QStringLiteral("worker: catalog cache followed up"));
            if (!result.error.isEmpty()) {
                if (const std::string said = stickWatch.failed(); !said.empty()) {
                    result.error += QStringLiteral("\n\n") + QString::fromStdString(said);
                }
            } else if (!result.cancelled) {
                stickWatch.landed();
            }
            // Only a save that landed: one that went back wrote its
            // rollback too, and that is not what the next save will do.
            if (writeKey && result.error.isEmpty() && !result.cancelled) {
                recordStickWriteMeasurements(*writeKey, ctx->writeMeasurements());
            }
        } catch (const infrastructure::backup::StickGoneError &) {
            result.error = StickName + " was removed; " + nothingChanged
                           + ". Plug the same stick back in and try again.";
        } catch (const std::exception &e) {
            result.error = QString::fromStdString(e.what());
        }
        save_activity::stage(QStringLiteral("worker: releasing the locks"));
        qCInfo(lcSave) << "worker: done, error" << result.error;
        return result;
    }));
}

void LibraryEditSession::onSaveFinished()
{
    qCInfo(lcSave) << "session: result taken";
    if (const auto &hook = followUpHookForTesting()) {
        hook(FollowUpPoint::SaveFinished);
    }
    QString thrown;
    SaveLoopResult result = takeResult(m_watcher, &thrown);
    if (!thrown.isEmpty()) {
        result.error = thrown;
    }
    if (m_carryOn == CarryOn::Restoring && result.inDoubt && result.error.isEmpty()) {
        // Nothing is saved on top of a put-back the stick did not take
        // (#542): one that did not get through, to be done again.
        result.error = result.warning;
        result.warning.clear();
        result.appliedIds.clear();
        result.unfinished = true;
    }

    std::set<QString> applied(result.appliedIds.begin(), result.appliedIds.end());
    const std::set<QString> skipped(result.skippedIds.begin(), result.skippedIds.end());
    const std::set<QString> leftAlone(result.leftAloneIds.begin(), result.leftAloneIds.end());
    const std::set<QString> damagedRow(result.damagedRowIds.begin(), result.damagedRowIds.end());
    // What the catalog cache has to be told, while the changes still exist:
    // the erase below takes the applied ones with it. Only used when the
    // worker did not tell it itself.
    const CacheFollowUp followUp = cacheFollowUpOf(m_changes, result);
    // Counted here, while the changes still exist: the erase below takes
    // the applied ones with it. In units, not in changes -- see
    // PendingChange::unitsWritten(). A skip leaves the pending list with
    // the rest of the applied ones but is not counted as written: it did
    // not do what it was staged for, and the summary is the only place
    // the user would learn that.
    int writtenUnits = 0;
    int skippedUnits = 0;
    // The part of skippedUnits Sync left alone (ChangeOutcome::leaveAlone):
    // those did not change on the stick after the scan, which is what the
    // summary says of the other skips, so it has to tell them apart.
    int leftAloneUnits = 0;
    // The part of leftAloneUnits whose change said why in a note
    // (PendingChange::notesWhyLeftAlone): the summary points at the note.
    int leftAloneNotedUnits = 0;
    // The part of skippedUnits not written for a damaged Engine row
    // (SaveLoopResult::damagedRowIds), which has a reason of its own too.
    int damagedRowUnits = 0;
    // Skips whose change found what it was for there already
    // (PendingChange::foundDone, #410): neither written nor skipped, and
    // out of the total, so a save of only these lands whole.
    int alreadyDoneUnits = 0;
    QStringList foundDoneIds;
    // Of those, the ones that put an order in step on the way
    // (PendingChange::onlyReordered): said as that, never as already there.
    int reorderedUnits = 0;
    QStringList reorderedIds;
    int stillPendingUnits = 0;
    // A half counts its own changes only: the other half's are no part of
    // this save (the first half's tree edits wait for the second).
    const auto inThisSave = [this](const PendingChange &change) {
        return m_savingHalf == SaveHalf::None
               || change.reshapesPlaylistTree() == (m_savingHalf == SaveHalf::Second);
    };
    int treeUnitsWaiting = 0;
    for (const auto &change : m_changes) {
        // The other part (#471) waits staged, no part of this save at all.
        if (!inSavingPart(*change)) {
            continue;
        }
        if (!inThisSave(*change)) {
            treeUnitsWaiting += change->unitsWritten();
            continue;
        }
        if (applied.count(change->id())) {
            if (skipped.count(change->id()) && !damagedRow.count(change->id()) && change->foundDone()
                && change->onlyReordered()) {
                reorderedUnits += change->unitsWritten();
                reorderedIds << change->id();
            } else if (skipped.count(change->id()) && !damagedRow.count(change->id()) && change->foundDone()) {
                alreadyDoneUnits += change->unitsWritten();
                foundDoneIds << change->id();
            } else if (skipped.count(change->id())) {
                skippedUnits += change->unitsWritten();
                if (damagedRow.count(change->id())) {
                    damagedRowUnits += change->unitsWritten();
                } else if (leftAlone.count(change->id())) {
                    leftAloneUnits += change->unitsWritten();
                    if (change->notesWhyLeftAlone() || result.notedIds.contains(change->id())) {
                        leftAloneNotedUnits += change->unitsWritten();
                    }
                }
            } else {
                writtenUnits += change->unitsWritten() - change->unitsSkipped();
                skippedUnits += change->unitsSkipped();
            }
        } else {
            stillPendingUnits += change->unitsWritten();
        }
    }
    // Clean Up Duplicates stopped by its Cancel (#387): the groups it did not reach
    // are dropped, with a word in the summary. Its page may be gone, and nothing
    // else shows what is staged on the stick, so they would wait unseen.
    const int dedupLeftOut = (m_savingTag == QLatin1String("dedup") && result.cancelled && result.error.isEmpty())
                                 ? stillPendingUnits
                                 : 0;
    m_changes.erase(std::remove_if(m_changes.begin(), m_changes.end(),
                                   [&](const auto &c) { return applied.count(c->id()) > 0; }),
                    m_changes.end());
    if (m_savingUndo && m_carryOn == CarryOn::None) {
        // One that was cancelled or failed is offered again, by its
        // button: it is no edit left to save or discard. (Not the restore
        // Save runs first after an interrupted save: the changes staged
        // are the user's, and wait for it.)
        m_changes.clear();
    }
    updateOwner();

    // The worker tells the catalog cache what it wrote unless it stopped
    // before it got there: it then wrote nothing, or failed, and whatever
    // a failed save touched is read again whole (cacheFollowUpOf()). With
    // the background reads already going again, nothing is refreshed here.
    if (!result.catalogCacheFollowedUp) {
        for (const QString &format : followUp.formats) {
            const QString path = format == "engine" ? m_enginePath : m_rekordboxPath;
            if (!path.isEmpty()) {
                LibraryCatalogCache::instance().invalidateWithOneLibraryMirror(format.toStdString(),
                                                                               path.toStdString());
            }
        }
    }

    m_replacedUnreadableNote = m_replacedUnreadableNote || result.replacedUnreadableNote;
    bool undoRan = applied.count(QStringLiteral("undo:last-save")) > 0;
    // A save that finished -- an undo included -- takes the stick's note of
    // a save in progress with it; one that did not leaves it, so a session
    // opened after the stick comes back can still offer the undo.
    const bool finished = result.error.isEmpty();
    // Cancelled before its first change, or gone without an undo copy and
    // then nothing removed (#471): the stick, its note and the last save's
    // undo are as they were.
    const bool nothingRun = finished
        && ((result.cancelled && result.appliedIds.isEmpty())
            || (result.wentWithoutUndoCopy && !result.removedWithoutUndoCopy && result.backups.empty()))
        && !(result.inDoubt && !result.backups.empty());
    // In, for all this computer knows, but the stick did not take all of it
    // (#542), or went before the save's last step (#619): after the replug it may hold less. The note stays, and the undo
    // compares as after a cut-off save, since a file the stick lost is no
    // other program's work.
    // Not where there is nothing to go back to.
    const bool inDoubt = finished && !nothingRun && result.inDoubt && !result.removedWithoutUndoCopy
        && (undoRan || !result.backups.empty());
    if (finished && !nothingRun && !inDoubt) {
        const std::string backupDir = stickBackupDir();
        if (!backupDir.empty()) {
            infrastructure::backup::clearSaveInProgress(backupDir);
        }
    }
    if (result.removedWithoutUndoCopy) {
        // There is no way back from this save, and an earlier one's is not
        // offered in its place, here or by its note on the stick
        // (SaveContext::aboutToRemoveForGood()). A backup it still made at
        // its end, once there was room (keepImportLevel()), is of the import
        // record alone, and no undo of what was removed.
        m_lastBackups.clear();
        m_undoFingerprints.clear();
        m_interruptedSave = false;
        m_cutOffWrites = {};
        m_undoWasCutOff = false;
        m_cutOff.reset();
        m_carryOnKept.clear();
        if (finished) {
            result.backups.clear();
            result.recordFiles.clear();
        }
    }
    // Asked once, before the backups move into m_lastBackups below: asked
    // after it, the answer was always "none", and a save that could not go
    // back took the stick's note with it (#278).
    const bool madeBackups = !result.backups.empty();
    // A save cut off with its rollback failed too, on a stick known by a
    // strong id: Carry On may put back exactly this save's part (#232).
    // Its backups are taken before they move below.
    const bool cutOff = !undoRan && !m_savingUndo && !finished && result.unfinished && madeBackups
                        && !m_stickIdentity.isEmpty();
    std::optional<CutOffSave> cutOffSave;
    if (cutOff) {
        cutOffSave = CutOffSave{result.backups, {}, {}, result.carryOnStamps};
        for (const UndoableBackup &backup : result.backups) {
            cutOffSave->ids.insert(backup.id.toStdString());
        }
    }
    // What the files the undo would put back looked like at the end of
    // the save, for the undo to compare with (#413): the files of this
    // save's records as it left them when it finished; as nobody can
    // vouch for when it did not. Files of earlier records it did not
    // touch keep theirs.
    const auto takeFingerprints = [&] {
        for (const std::string &file : result.recordFiles) {
            const std::string key = application::normalizedPathKey(file);
            const auto it = result.afterFingerprints.find(key);
            const auto had = m_undoFingerprints.find(key);
            if (result.changedBeforeWriting.contains(key) || (had != m_undoFingerprints.end() && had->second.changedSince)) {
                // Changed by something else before this save wrote it (a
                // player, while the stick was out before Carry On): Undo
                // Last Save never puts anything back over it, through any
                // later cut-off or Carry On.
                infrastructure::UndoFingerprint marked =
                    had != m_undoFingerprints.end() ? had->second : infrastructure::undoFingerprintUnknown();
                marked.changedSince = true;
                // Written by another program during this save too (#514):
                // the save said Undo Last Save brings it back, so the undo
                // asks rather than refuses.
                marked.changedDuringSave = marked.changedDuringSave || result.changedDuringSave.contains(key);
                m_undoFingerprints.insert_or_assign(key, marked);
                if (cutOffSave) {
                    cutOffSave->fingerprints.insert_or_assign(key, marked);
                }
            } else if (result.changedDuringSave.contains(key)) {
                // Another program wrote it while this save waited (#514):
                // nothing vouches for it, and Undo Last Save asks first.
                infrastructure::UndoFingerprint marked = infrastructure::undoFingerprintUnknown();
                marked.changedSince = true;
                marked.changedDuringSave = true;
                m_undoFingerprints.insert_or_assign(key, marked);
                if (cutOffSave) {
                    cutOffSave->fingerprints.insert_or_assign(key, marked);
                }
            } else if (result.unknownBeforeWriting.contains(key)
                       || (had != m_undoFingerprints.end() && had->second.unknownSince)) {
                // Could not be read or told about before this save wrote
                // it: nothing vouches for what was there, through any later
                // save of this offer.
                infrastructure::UndoFingerprint unknown = infrastructure::undoFingerprintUnknown();
                unknown.unknownSince = true;
                m_undoFingerprints.insert_or_assign(key, unknown);
                if (cutOffSave) {
                    cutOffSave->fingerprints.insert_or_assign(key, unknown);
                }
            } else if (finished && it != result.afterFingerprints.end()) {
                m_undoFingerprints.insert_or_assign(key, it->second);
            } else if (!finished) {
                // A cut-off second half keeps the first half's: one of the
                // states the file can be in (the half may not have written
                // it yet), and the one Carry On's put-back brings it to.
                if (cutOffSave && had != m_undoFingerprints.end()) {
                    cutOffSave->fingerprints.try_emplace(key, had->second);
                }
            } else {
                // Nothing vouches for it: the undo refuses as "cannot tell".
                m_undoFingerprints.erase(key);
            }
        }
    };
    // A rollback that copied a file back put the bytes it had before this
    // save there with a new time. A fingerprint whose time is that from
    // before this save moves with it; one with another time (a player
    // wrote the file before this save) stays, and refuses as it should.
    for (const SaveContext::PutBackTime &time : result.putBackTimes) {
        const auto it = m_undoFingerprints.find(application::normalizedPathKey(time.path));
        // The zone rule for a database only, as its comparison uses it; a
        // song or another file takes the exact time, or its whole hash
        // decides at the press.
        if (it != m_undoFingerprints.end() && it->second.present
            && (it->second.modified == time.before
                || (it->second.kind == infrastructure::UndoFingerprintKind::FirstPage
                    && infrastructure::onlyAZoneShift(it->second.modified, time.before)))) {
            it->second.modified = time.after;
        }
    }
    if (undoRan && finished && m_carryOn == CarryOn::Restoring && m_cutOff && !result.cancelled) {
        // Carry On put the cut-off half's files back as the first half left
        // them: the first half's fingerprints stand (not fresh ones, which
        // would take in what a player wrote to the first half's files
        // while the stick was out), those of files both halves wrote with
        // the time of the put-back. The save that follows adds its own.
        for (auto [key, fingerprint] : m_cutOff->fingerprints) {
            if (const auto written = result.writtenTimes.find(key);
                fingerprint.present && written != result.writtenTimes.end()) {
                fingerprint.modified = written->second;
            }
            m_undoFingerprints.insert_or_assign(key, fingerprint);
        }
    } else if (undoRan && finished && !inDoubt) {
        m_lastBackups.clear();
        m_undoFingerprints.clear();
    } else if (result.undoNewerWork) {
        // The stick holds work written since that save, or another save's
        // note, from another Seabass (#600): the undo can
        // never go through now, so it is no longer offered, and nothing is
        // left for Carry On to put back.
        m_lastBackups.clear();
        m_undoFingerprints.clear();
        m_interruptedSave = false;
        m_cutOffWrites = {};
        m_undoWasCutOff = false;
        m_cutOff.reset();
        m_carryOnKept.clear();
    } else if (!undoRan && !m_savingUndo && !nothingRun
               && (m_savingHalf == SaveHalf::Second || m_carryOn == CarryOn::Saving) && (finished || madeBackups)) {
        // The second half of one click, in, or failed with its own way
        // back failed too: Undo Last Save takes back the click, so the
        // first half's backups stay, the second's after them. The undo
        // restores the last first, so a file both halves backed up comes
        // back as the first half found it, before the click. (One that
        // went back whole kept no backups and leaves the first half's.)
        // The same after a carry on: the backups it kept (m_carryOnKept,
        // put back into m_lastBackups by its restore) stay first.
        m_lastBackups.insert(m_lastBackups.end(), std::make_move_iterator(result.backups.begin()),
                             std::make_move_iterator(result.backups.end()));
        takeFingerprints();
    } else if (!undoRan && !m_savingUndo && !nothingRun && (finished || madeBackups)) {
        // A save refused before it made a backup changed nothing on the
        // stick and leaves the last save's backups -- an adopted
        // interrupted save's among them -- where they were. So does a
        // second half that failed and went back whole: the first half's
        // backups stay the way back.
        m_lastBackups = std::move(result.backups);
        m_undoFingerprints.clear();
        takeFingerprints();
    }
    // An undo that itself failed keeps the backups it was restoring from,
    // so it can be tried again. A save that failed with nothing left on
    // the stick (refused, or gone back whole) is not an interrupted one,
    // and leaves an earlier one's as it was: SaveContext put its note back.
    if (finished && !nothingRun && !inDoubt) {
        m_interruptedSave = false;
        m_cutOffWrites = {};
        m_undoWasCutOff = false;
    } else if (inDoubt || (!finished && (madeBackups || result.unfinished))) {
        // What this run began to write: with what earlier cut-off runs
        // since the last finished save did, the states the undo knows.
        if (!m_interruptedSave) {
            m_cutOffWrites = {};
        }
        m_cutOffWrites.merge(result.cutOffWrites);
        m_undoWasCutOff = m_savingUndo;
        m_interruptedSave = !m_lastBackups.empty();
    }
    if (cutOffSave) {
        m_carryOnKept.clear();
        for (const UndoableBackup &backup : m_lastBackups) {
            cutOffSave->allowedIds.insert(backup.id.toStdString());
            if (!cutOffSave->ids.contains(backup.id.toStdString())) {
                m_carryOnKept.push_back(backup);
            }
        }
        m_cutOff = std::move(cutOffSave);
    } else if (m_carryOn == CarryOn::Restoring) {
        // Said below.
    } else if (finished && !nothingRun) {
        m_cutOff.reset();
        m_carryOnKept.clear();
    } else if (m_cutOff && !finished && m_savingUndo && madeBackups) {
        // Undo Last Save failed on top of the cut-off save: the stick holds
        // part of that undo now, and nothing tells what Carry On would
        // put back over it.
        m_cutOff.reset();
        m_carryOnKept.clear();
    }
    emit canUndoChanged();

    // The undo asks before it goes on over files it cannot match (#413):
    // the page opens the question, not the summary.
    m_undoAsked = result.undoAsk;
    if (inDoubt && !m_changes.empty() && !m_discardAfterWrite) {
        result.warning.replace(QString::fromUtf8(PressUndo), QString::fromUtf8(PressUndoOverEdits));
    }
    QVariantMap summary = {
        {"undoQuestion", result.undoAsk.empty() ? QString() : result.error},
        {"written", writtenUnits},
        {"total", writtenUnits + skippedUnits + stillPendingUnits},
        {"skipped", skippedUnits},
        {"leftAlone", leftAloneUnits},
        {"leftAloneNoted", leftAloneNotedUnits},
        {"damagedRow", damagedRowUnits},
        {"alreadyDone", alreadyDoneUnits},
        {"reordered", reorderedUnits},
        {"unit", m_savingUnit},
        {"verb", m_savingVerb},
        // Which page staged the changes this save wrote, so a page open
        // underneath another can tell whose save landed (#234).
        {"owner", m_savingOwner},
        // The save was Undo Last Save, whether or not it landed: pages say
        // one that landed whole in the same words (SaveSummary.js), not
        // from the unit (#98).
        {"undo", m_savingUndo},
        {"cancelled", result.cancelled},
        // Cancel was pressed, whether or not it was in time to stop anything.
        {"cancelRequested", m_cancelRequested},
        {"error", result.error},
        // Distinct from error on purpose: the save worked and the changes
        // stand; something after them did not, and the user should hear it
        // without being told to save again.
        {"warning", result.warning},
        // What a part of the save did that the count above cannot say
        // (SaveContext::addSummaryNote): beside it, never instead of it.
        // One to a line.
        {"notes", dedupLeftOut > 0
                      ? (result.notes + QStringList{(dedupLeftOut == 1 ? QStringLiteral("1 group was")
                                                                       : QStringLiteral("%1 groups were").arg(dedupLeftOut))
                                                    + QStringLiteral(" not cleaned up. Run Clean Up Duplicates again to "
                                                                     "do the rest.")})
                            .join(QLatin1Char('\n'))
                      : result.notes.join(QLatin1Char('\n'))},
        // Informational (SaveContext::addSummaryInfo): never a reason to
        // open the summary. The dialog says the sentences when it opens
        // anyway; a page's toast adds the clauses to its count.
        {"info", result.info.join(QLatin1Char(' '))},
        {"infoClauses", result.infoClauses},
        {"failedId", result.failedId},
        // The save failed and went back whole: nothing on the stick
        // changed, and every change is still pending.
        {"rolledBack", result.rolledBack},
        // The stick's write lock was held elsewhere: nothing was written.
        {"stickBusy", result.stickBusy},
        // Too little room on the stick: nothing was written (#470).
        {"noRoom", result.noRoom},
        // Shown by the page's panel rather than the modal dialog
        // (saveInBackground): a clean one ends there, with no summary.
        {"passive", m_writingPassively},
        // What the page that started it says it saved (backgroundTag).
        {"backgroundTag", m_writingPassively ? m_savingTag : QString()},
        {"backgroundStrongId", m_writingPassively ? m_savingStrongId : QString()},
    };
    QStringList appliedToTell = result.appliedIds;
    QStringList skippedIds = result.skippedIds;
    QStringList changedSinceStagedIds = result.changedSinceStagedIds;

    if (m_savingHalf == SaveHalf::First) {
        // The tree edits run only over the other edits all saved: they name
        // playlists as those leave the tree.
        const bool otherEditsLeft = std::any_of(m_changes.begin(), m_changes.end(), [this](const auto &c) {
            return inSavingPart(*c) && !c->reshapesPlaylistTree();
        });
        const bool stopped =
            result.cancelled || m_cancelRequested || m_discardAfterWrite || !m_discardPartAfterWrite.isEmpty();
        // Nor over a half the stick did not take, backup or not (#542).
        if (finished && !stopped && !otherEditsLeft && !result.inDoubt) {
            m_firstHalfSummary = summary;
            m_firstHalfSkippedIds = skippedIds;
            m_firstHalfChangedSinceStagedIds = changedSinceStagedIds;
            m_firstHalfFoundDoneIds = foundDoneIds;
            m_firstHalfReorderedIds = reorderedIds;
            // Asked by whoever hears of these now (changeApplied): this
            // half's, until the whole click is in.
            m_lastSkippedIds = skippedIds;
            m_lastChangedSinceStagedIds = changedSinceStagedIds;
            m_lastFoundDoneIds = foundDoneIds;
            m_lastReorderedIds = reorderedIds;
            for (const QString &id : std::as_const(appliedToTell)) {
                emit changeApplied(id);
            }
            appliedToTell.clear();
            emit pendingChanged();
            emit stateChanged();
            m_registry->sessionStateChanged();
            std::vector<std::shared_ptr<PendingChange>> tree = changesReshapingTree(true);
            // Cancel pressed as the first half came in (a page told of it
            // above may press it too): the second half is not started.
            QString refusal = tree.empty() || m_cancelRequested ? QString() : saveRefusal(tree);
            refusal.replace(QLatin1String("Nothing was written"), QLatin1String("Nothing more was written"));
            if (!tree.empty() && !m_cancelRequested && refusal.isEmpty()) {
                qCInfo(lcSave) << "session: first half saved, saving the playlist tree";
                m_savingHalf = SaveHalf::Second;
                m_barFrom = m_barTo;
                m_barTo = kBothHalvesBar;
                startSave(std::move(tree));
                return;
            }
            if (m_cancelRequested) {
                qCInfo(lcSave) << "session: cancelled between the halves, the playlist tree waits";
                summary[QStringLiteral("total")] = summary.value(QStringLiteral("total")).toInt() + treeUnitsWaiting;
                summary[QStringLiteral("cancelled")] = true;
                addTreeEditsNotTriedNote(summary, TreeEditsNotTried::Cancelled);
                m_firstHalfSummary.clear();
                m_firstHalfSkippedIds.clear();
                m_firstHalfChangedSinceStagedIds.clear();
                m_firstHalfFoundDoneIds.clear();
                m_firstHalfReorderedIds.clear();
                m_savingHalf = SaveHalf::None;
            } else {
                // Refused before it wrote or backed up anything: said as the
                // second half's failure, its edits still waiting.
                m_savingHalf = SaveHalf::Second;
                int units = 0;
                for (const auto &change : tree) {
                    units += change->unitsWritten();
                }
                summary = {{"written", 0},     {"total", units},       {"skipped", 0},
                           {"leftAlone", 0},   {"leftAloneNoted", 0},  {"damagedRow", 0},
                           {"alreadyDone", 0}, {"reordered", 0},       {"cancelled", false},
                           {"error", refusal}, {"rolledBack", false}};
                skippedIds.clear();
                changedSinceStagedIds.clear();
                foundDoneIds.clear();
                reorderedIds.clear();
            }
        } else {
            // Not all of the first half is in: the tree edits were not
            // tried, and wait on with whatever of the first half did.
            summary[QStringLiteral("total")] = summary.value(QStringLiteral("total")).toInt() + treeUnitsWaiting;
            if (finished && stopped) {
                summary[QStringLiteral("cancelled")] = true;
            }
            // A Discard pressed during the save drops them too: nothing
            // waits to be told of.
            if (treeUnitsWaiting > 0 && !m_discardAfterWrite && m_discardPartAfterWrite.isEmpty()) {
                const bool userStopped = result.cancelled || m_cancelRequested;
                addTreeEditsNotTriedNote(summary, userStopped ? TreeEditsNotTried::Cancelled
                                                  : !finished || result.inDoubt ? TreeEditsNotTried::Failed
                                                              : TreeEditsNotTried::OtherEditsLeft);
                // What the part of the first half that landed left half done.
                if (const QString left = leftByOtherEdits().trimmed(); !left.isEmpty()) {
                    const QString notes = summary.value(QStringLiteral("notes")).toString();
                    summary[QStringLiteral("notes")] = notes + QLatin1Char('\n') + left;
                }
            }
            m_savingHalf = SaveHalf::None;
        }
    }
    if (m_savingHalf == SaveHalf::Second) {
        summary = bothHalvesSummary(m_firstHalfSummary, summary);
        skippedIds = m_firstHalfSkippedIds + skippedIds;
        changedSinceStagedIds = m_firstHalfChangedSinceStagedIds + changedSinceStagedIds;
        foundDoneIds = m_firstHalfFoundDoneIds + foundDoneIds;
        reorderedIds = m_firstHalfReorderedIds + reorderedIds;
        m_firstHalfSummary.clear();
        m_firstHalfSkippedIds.clear();
        m_firstHalfChangedSinceStagedIds.clear();
        m_firstHalfFoundDoneIds.clear();
        m_firstHalfReorderedIds.clear();
    }
    m_savingHalf = SaveHalf::None;
    // Carry On's put-back keeps the part for the save after it (#471).
    if (m_carryOn != CarryOn::Restoring) {
        m_savingPart.clear();
    }
    m_barFrom = 0;
    m_barTo = 0;
    // Where a note that says "the log" points: the stick's own, which the
    // summary dialog opens.
    if (const QString root = stickRoot(); !root.isEmpty()) {
        const std::string log = infrastructure::backup::operationLogForStickRoot(root.toStdString());
        summary[QStringLiteral("logUrl")] = QUrl::fromLocalFile(QString::fromStdString(log)).toString(QUrl::FullyEncoded);
    }
    if (m_carryOn == CarryOn::Restoring) {
        // The first step of a Save after an interrupted save: what that
        // save wrote is back as it was before it. The changes are saved
        // only once the stick has been looked at (checkBeforeCarryingOn()).
        const bool restored = finished && !result.cancelled && undoRan;
        if (restored) {
            // Back to before the cut-off save: what Undo Last Save takes
            // back now is what stood before it.
            m_cutOff.reset();
            m_lastBackups = std::exchange(m_carryOnKept, {});
            m_interruptedSave = false;
            emit canUndoChanged();
        } else if (m_cutOff && (madeBackups || result.unfinished)) {
            // The restore wrote some of it and could not go back: compared
            // next time against what the restore left, whose own records
            // the note names too.
            for (const UndoableBackup &backup : result.backups) {
                m_cutOff->allowedIds.insert(backup.id.toStdString());
            }
            // By normalizedPathKey: the save names a file as its writer
            // does, the restore as the backup's record resolves it, on
            // Windows with other slashes. Two stamps of one file would make
            // what the restore wrote look like something else's change.
            std::map<std::string, std::pair<std::string, std::optional<infrastructure::StickDatabaseStamp::File>>> files;
            const auto take = [&files](const CarryOnStamps &stamps) {
                for (const auto &[path, stamp] : stamps.known) {
                    files.insert_or_assign(application::normalizedPathKey(path), std::pair{path, std::optional{stamp}});
                }
                for (const std::string &path : stamps.unknown) {
                    files.insert_or_assign(application::normalizedPathKey(path), std::pair{path, std::nullopt});
                }
            };
            take(m_cutOff->stamps);
            take(result.carryOnStamps);
            m_cutOff->stamps = {};
            for (const auto &[key, file] : files) {
                if (file.second) {
                    m_cutOff->stamps.known.emplace_back(file.first, *file.second);
                } else {
                    m_cutOff->stamps.unknown.push_back(file.first);
                }
            }
            emit canUndoChanged();
        }
        if (restored && result.undoneInDoubt) {
            // Put back, but the stick did not take all of it (#542), and it
            // cannot be done again: the user looks before anything is saved
            // on top.
            endCarryOn(result.warning, result.cancelled || m_cancelRequested, true);
            return;
        }
        if (restored && !m_cancelRequested) {
            checkBeforeCarryingOn();
            return;
        }
        QString why = result.error.trimmed();
        while (why.endsWith(QLatin1Char('.'))) {
            why.chop(1);  // the sentence below ends it
        }
        if (!restored && result.undoRecordsGone) {
            // A record of the cut-off save is gone, or not the one it made,
            // with the stick there: nothing was put back, and Carry On again
            // would meet the same. The next Save saves over it. The cut-off
            // save is still on the stick, half written: its undo keeps every
            // record, and refuses for the one gone, rather than taking back
            // the first half alone and calling it done.
            m_cutOff.reset();
            m_carryOnKept.clear();
            emit canUndoChanged();
            endCarryOn(carryOnBackupGoneText(), result.cancelled || m_cancelRequested, false);
            return;
        }
        if (!restored && result.undoStickGone) {
            // A pull, not a record gone: Carry On is still offered once the
            // stick is back.
            endCarryOn(QStringLiteral("Seabass could not first put back what the save that did not finish had written, "
                                      "because the stick was not there. Check that the stick is plugged in and press "
                                      "Carry On again, or discard your changes"),
                       result.cancelled || m_cancelRequested, false);
            return;
        }
        if (!restored && result.undoOtherLibrary && !why.isEmpty()) {
            // It says what to do itself: the stick is there (#640).
            endCarryOn(QStringLiteral("Seabass could not first put back what the save that did not finish had written: %1").arg(why),
                       result.cancelled || m_cancelRequested, false);
            return;
        }
        endCarryOn(why.isEmpty()
                       ? QString()
                       : QStringLiteral("Seabass could not first put back what the save that did not finish had "
                                        "written: %1. %2 and press Carry On again, or discard your changes")
                             .arg(why, result.undoStickFull ? QStringLiteral("Make room on the stick")
                                                            : QStringLiteral("Check that the stick is plugged in")),
                   result.cancelled || m_cancelRequested, restored);
        return;
    }
    if (m_carryOn == CarryOn::Saving) {
        m_carryOn = CarryOn::None;
        // More changed on the stick than this save's own edits.
        summary[QStringLiteral("putBackFirst")] = true;
        const QString notes = summary.value(QStringLiteral("notes")).toString();
        summary[QStringLiteral("notes")] =
            std::exchange(m_carryOnNote, {}) + (notes.isEmpty() ? QString() : QLatin1Char('\n') + notes);
    }
    noteDroppedForUndo(summary, undoRan && finished && !result.cancelled);
    m_lastSummary = summary;

    // Cleared before writing turns false, so nothing sees a passive save
    // that is no longer writing.
    m_writingPassively = false;
    m_savingTag.clear();
    m_savingStrongId.clear();
    m_sourceReads.reset();
    setWriting(false);
    m_lastSkippedIds = skippedIds;
    m_lastChangedSinceStagedIds = changedSinceStagedIds;
    m_lastFoundDoneIds = foundDoneIds;
    m_lastReorderedIds = reorderedIds;
    for (const QString &id : std::as_const(appliedToTell)) {
        emit changeApplied(id);
    }
    emit pendingChanged();
    emit stateChanged();
    m_registry->sessionStateChanged();
    m_heldStickLocks.reset();
    qCInfo(lcSave) << "session: emitting saveFinished";
    markDiscardedAfterWrite(m_lastSummary);
    emit saveFinished(m_lastSummary);
    if (std::exchange(m_discardAfterWrite, false) || dedupLeftOut > 0) {
        // Discard Changes while the save waited for its stick (#229); the
        // groups a cancelled clean-up did not reach (above).
        m_discardPartAfterWrite.clear();
        discard();
    } else if (const QString part = std::exchange(m_discardPartAfterWrite, {}); !part.isEmpty()) {
        // One page's part, discarded while its save waited (#471).
        discardPart(part);
    }
    releaseLockIfUnneeded();
}

bool LibraryEditSession::saveFinishesInterruptedFirst() const
{
    // Only a save known to be cut off (onSaveFinished() keeps what it
    // wrote apart): a save that failed and went back whole, or one whose
    // stick was not known by a strong id, offers no Carry On.
    return m_cutOff.has_value();
}

std::string LibraryEditSession::cutOffStickRoot() const
{
    const UndoableBackup &first = m_cutOff->backups.front();
    return first.stickRoot.isEmpty() ? infrastructure::backup::stickRootForBackupDir(first.backupDir.toStdString())
                                     : first.stickRoot.toStdString();
}

QStringList LibraryEditSession::carryOnUnknownFiles() const
{
    QStringList files;
    if (m_cutOff) {
        for (const std::string &path : m_cutOff->stamps.unknown) {
            const QString name = namedOnStick({path}, cutOffStickRoot());
            if (!files.contains(name)) {
                files << name;
            }
        }
    }
    return files;
}

void LibraryEditSession::confirmCarryOn()
{
    // Used up by the next save() (and by no other): the user said yes to
    // putting back what the cut-off save wrote.
    m_carryOnConfirmed = true;
}

void LibraryEditSession::startCarryOn()
{
    // First the stick is compared with what the cut-off save left: its
    // note, its files. Only a stick still as it was gets that save put
    // back, by the same restore Undo Last Save runs, while the changes
    // stay staged as they are (m_changes is not touched). Said as the
    // user's save throughout.
    m_carryOn = CarryOn::Comparing;
    const quint64 generation = ++m_carryOnGeneration;
    const std::vector<std::shared_ptr<PendingChange>> part = changesInSavingPart();
    m_savingUnit = countedFirst(part).unit();
    m_savingVerb = countedFirst(part).verb();
    m_savingOwner = part.front()->owner();
    m_savingUndo = true;
    m_writeCancel = application::CancellationToken();
    m_cancelRequested = false;
    m_savingHalf = SaveHalf::None;
    m_barFrom = 0;
    m_barTo = 0;
    qCInfo(lcSave) << "session: the last save was cut off, comparing the stick with what it left";
    setWriting(true);
    setWriteProgress(QStringLiteral("Checking what the save that did not finish left on the stick"), 0, 0);

    const std::string backupDir = m_cutOff->backups.front().backupDir.toStdString();
    std::set<std::string> ours = m_cutOff->ids;
    ours.insert(m_cutOff->allowedIds.begin(), m_cutOff->allowedIds.end());
    const auto known = m_cutOff->stamps.known;
    const auto unknown = m_cutOff->stamps.unknown;
    std::set<std::string> folders;
    for (const UndoableBackup &backup : m_cutOff->backups) {
        folders.insert(backup.backupDir.toStdString());
        if (!backup.stickRoot.isEmpty()) {
            folders.insert(backup.stickRoot.toStdString());
        }
    }
    const auto compare = [backupDir, ours, known, unknown, noteRead = carryOnNoteRead()]() -> CarryOnComparison {
        CarryOnComparison cmp{CarryOnComparison::Found::Same, {}};
        try {
            using infrastructure::backup::NoteNames;
            bool othersToo = false;
            const NoteNames note = infrastructure::backup::whatTheNoteNames(backupDir, ours, &othersToo);
            if (noteRead) {
                noteRead();
            }
            if (note == NoteNames::NotReadable) {
                cmp.found = CarryOnComparison::Found::NoteUnreadable;
                return cmp;
            }
            if (note == NoteNames::Another) {
                cmp.found = CarryOnComparison::Found::NoteOther;
                return cmp;
            }
            cmp.noteLost = note != NoteNames::Ours || othersToo;
            if (cmp.noteLost && (known.empty() || !unknown.empty())) {
                // After a real pull that is the usual answer: the stick was
                // out as the save ended, so its databases have no stamp. A
                // save finished in another Seabass may be in one of them.
                cmp.found = CarryOnComparison::Found::Unknown;
                cmp.files = unknown;
                return cmp;
            }
            std::vector<std::string> unreadable;
            for (const auto &[path, stamp] : known) {
                const auto now = SaveContext::stampForCarryOn(path);
                if (!now) {
                    unreadable.push_back(path);
                } else if (!(*now == stamp)) {
                    cmp.found = CarryOnComparison::Found::Changed;
                    cmp.files.push_back(path);
                }
            }
            if (cmp.files.empty() && !unreadable.empty()) {
                cmp.found = CarryOnComparison::Found::Unreadable;
                cmp.files = std::move(unreadable);
            }
        } catch (const std::exception &e) {
            qCWarning(lcSave) << "session: the note of the save that was cut off could not be compared:" << e.what();
            cmp = {CarryOnComparison::Found::NoteUnreadable, {}};
        }
        return cmp;
    };
    QtConcurrent::run([compare, folders]() -> CarryOnComparison {
        CarryOnComparison cmp = compare();
        // A stick pulled while it was read looks like a note gone, or files
        // changed. Looked at after the reads, as the stick may go in between.
        if (cmp.found != CarryOnComparison::Found::Same || cmp.noteLost) {
            for (const std::string &folder : folders) {
                std::error_code ec;
                if (!std::filesystem::is_directory(pathFromUtf8(folder), ec)) {
                    return {CarryOnComparison::Found::StickGone, {}};
                }
            }
        }
        return cmp;
    }).then(this, [this, generation](const CarryOnComparison &cmp) {
        carryOnCompared(generation, cmp);
    });
    // As for the check below: no answer in time is no stick to save to.
    // The worker keeps running until its read returns; what it says then
    // is dropped by the generation.
    QTimer::singleShot(carryOnCheckLimit(), this, [this, generation] {
        carryOnCompared(generation, CarryOnComparison{CarryOnComparison::Found::TimedOut, {}});
    });
}

void LibraryEditSession::carryOnCompared(quint64 generation, const CarryOnComparison &cmp)
{
    if (m_carryOn != CarryOn::Comparing || generation != m_carryOnGeneration) {
        return;
    }
    ++m_carryOnGeneration;
    if (m_cancelRequested) {
        endCarryOn(QString(), true, false);
        return;
    }
    // The files by what they are to a person; the log has their paths.
    for (const std::string &file : cmp.files) {
        qCInfo(lcSave) << "session: not as the save that was cut off left it:" << QString::fromStdString(file);
    }
    bool several = false;
    const QString what = namedOnStick(cmp.files, cutOffStickRoot(), &several);
    switch (cmp.found) {
    case CarryOnComparison::Found::TimedOut:
        endCarryOn(QStringLiteral("Seabass could not check what the save that did not finish had written, because the "
                                  "stick did not answer in time. Check that it is plugged in and press Carry On again, "
                                  "or discard your changes"),
                   false, false);
        return;
    case CarryOnComparison::Found::Unreadable:
        endCarryOn(QStringLiteral("Seabass could not read %1 on the stick, so it cannot tell whether something else "
                                  "changed %2 since the save that did not finish. Seabass did not write anything. Close "
                                  "any program that may have %2 open and press Carry On again, or discard your changes")
                       .arg(what, several ? QStringLiteral("them") : QStringLiteral("it")),
                   false, false);
        return;
    case CarryOnComparison::Found::StickGone:
        // Kept: Carry On is still offered once the stick is back.
        endCarryOn(QStringLiteral("Seabass could not check what the save that did not finish had written, because the "
                                  "stick, or its backups folder, was not there. Check that the stick is plugged in and "
                                  "press Carry On again, or discard your changes"),
                   false, false);
        return;
    case CarryOnComparison::Found::NoteUnreadable:
        // Kept: nothing is known about the stick, so nothing is written.
        endCarryOn(QStringLiteral("Seabass could not read its note of the save that did not finish, so it cannot tell "
                                  "what that save left on the stick. Press Carry On again, or discard your changes"),
                   false, false);
        return;
    case CarryOnComparison::Found::NoteOther:
        // The stick's note names another save's records now: another save
        // has written this stick since (another Seabass, here or on another
        // computer). The note is written whole (temp file and rename), and a
        // stick that is not there is StickGone, so this is not a pull.
        // Putting back, or undoing any part of that save, could write over
        // the newer work: neither is offered. The staged changes stay; Save
        // saves them.
        m_cutOff.reset();
        m_carryOnKept.clear();
        m_lastBackups.clear();
        m_undoFingerprints.clear();
        m_interruptedSave = false;
        emit canUndoChanged();
        endCarryOn(changedSinceText(), false, false);
        return;
    case CarryOnComparison::Found::Unknown:
    case CarryOnComparison::Found::Changed:
        // Kept: nothing was written, and the user decides.
        if (cmp.noteLost) {
            // Changed in another Seabass, or damaged by the pull that took
            // the note: Undo Last Save goes by what the files hold, and asks
            // before it writes over either.
            qCWarning(lcSave) << "session: the note of the save that was cut off is not as it was, and its files are not known to be as it left them";
            endCarryOn(QStringLiteral("Seabass's note of the save that did not finish is no longer on the stick as it was, "
                                      "and %1. Taking the stick out may have done that, or the stick was used in another "
                                      "Seabass. Seabass did not write anything, and the backup of that save is still there. "
                                      "To go back to before that save, discard your changes and use Undo Last Save: it asks "
                                      "before it replaces anything it does not know. If you have used this stick in another "
                                      "Seabass since, only discard your changes, and the stick stays as it is. Either way, "
                                      "make your changes again afterwards if you still want them")
                           .arg(cmp.files.empty()
                                    ? QStringLiteral("Seabass can't tell how that save left its files")
                                    : cmp.found == CarryOnComparison::Found::Unknown
                                    ? QStringLiteral("Seabass can't tell how that save left %1").arg(what)
                                    : several ? QStringLiteral("%1 are not as that save left them").arg(what)
                                              : QStringLiteral("%1 is not as that save left it").arg(what)),
                       false, false);
            return;
        }
        endCarryOn(QStringLiteral("Since the save that did not finish, something else changed %1 on the stick. "
                                  "Seabass did not write anything. To keep the stick as it is now, discard your "
                                  "changes. To go back to before that save, discard your changes and use Undo "
                                  "Last Save")
                       .arg(what),
                   false, false);
        return;
    case CarryOnComparison::Found::Same:
        if (cmp.noteLost) {
            qCInfo(lcSave) << "session: the note of the save that was cut off is gone or damaged, all its files are as it left them";
        }
        break;
    }
    m_carryOn = CarryOn::Restoring;
    qCInfo(lcSave) << "session: putting back what the save that did not finish wrote before saving";
    auto restore = std::make_shared<RestoreBackupsChange>(m_cutOff->backups);
    restore->keepWrittenTimes();
    startSave({restore});
}

void LibraryEditSession::checkBeforeCarryingOn()
{
    // Still writing as far as this session goes, but the stick write
    // locks went with the restore's worker (unless a caller holds them in
    // m_heldStickLocks): another program could write in this window. The
    // refusal asked again below, and the save's own checks, are what
    // stand between the check and the changes.
    m_carryOn = CarryOn::Checking;
    const quint64 generation = ++m_carryOnGeneration;
    setWriteProgress(QStringLiteral("Checking the stick before saving your changes"), 0, 0);
    const std::string rekordbox = m_rekordboxPath.toStdString();
    const std::string engine = m_enginePath.toStdString();
    QtConcurrent::run([rekordbox, engine, check = carryOnCheckForTesting()]() -> std::vector<std::string> {
        try {
            return check ? check(rekordbox, engine) : stickProblemsBeforeCarryingOn(rekordbox, engine);
        } catch (const std::exception &e) {
            return {std::string("the stick could not be checked (") + e.what() + ")"};
        } catch (...) {
            return {std::string("the stick could not be checked")};
        }
    }).then(this, [this, generation](const std::vector<std::string> &problems) {
        carryOnChecked(generation, problems);
    });
    // A stick that hangs the read is no stick to save to: no answer in
    // time counts as one that could not be checked.
    // The worker keeps running until its read returns, after endCarryOn()
    // let go of m_writing and the locks. It only reads, holds nothing of
    // this session's, and what it says then is dropped by the generation.
    QTimer::singleShot(carryOnCheckLimit(), this, [this, generation] {
        carryOnChecked(generation, {std::string("the stick could not be checked in time")});
    });
}

void LibraryEditSession::carryOnChecked(quint64 generation, const std::vector<std::string> &problems)
{
    if (m_carryOn != CarryOn::Checking || generation != m_carryOnGeneration) {
        return;
    }
    // The other of the two answers (the check, the time limit) is late.
    ++m_carryOnGeneration;
    if (m_cancelRequested) {
        endCarryOn(QString(), true, true);
        return;
    }
    if (!problems.empty()) {
        QStringList found;
        for (const std::string &problem : problems) {
            found << QString::fromStdString(problem);
        }
        endCarryOn(QStringLiteral("Seabass put back what the interrupted save had written, but then found that %1. "
                                  "Run Check and Repair on the stick, or restore it from a backup")
                       .arg(found.join(QStringLiteral("; "))),
                   false, true);
        return;
    }
    // Asked again: the stick may have gone, or another task taken it,
    // while it was looked at.
    bool saysStaged = false;
    if (const QString refusal = saveRefusal(changesInSavingPart(), &saysStaged); !refusal.isEmpty()) {
        endCarryOn(refusal.trimmed(), false, true, saysStaged);
        return;
    }
    m_carryOn = CarryOn::Saving;
    m_carryOnNote = QStringLiteral("Seabass first put back what the save that did not finish had written, from "
                                   "its backup.");
    m_sourceReads.reset();
    beginSave();
}

QString LibraryEditSession::changedSinceText()
{
    return QStringLiteral("Another save has changed this stick since the save that did not finish, so Seabass neither "
                          "puts back nor undoes what that save wrote. Save again to save your changes, or discard them");
}

QString LibraryEditSession::carryOnBackupGoneText()
{
    return QStringLiteral("The backup of the save that did not finish is no longer on the stick as Seabass left it, "
                          "so Seabass cannot put back what that save wrote. Save again to save your changes over it, "
                          "or discard them");
}

void LibraryEditSession::endCarryOn(const QString &error, bool cancelled, bool restored, bool saysStaged)
{
    m_carryOn = CarryOn::None;
    ++m_carryOnGeneration;
    // Said as the user's save that did not happen: nothing of theirs is
    // written, all of it is still staged.
    QString said = error;
    if (!said.isEmpty()) {
        while (said.endsWith(QLatin1Char('.'))) {
            said.chop(1);
        }
        said += saysStaged ? QStringLiteral(".") : QStringLiteral(". Your changes were not saved and are still staged.");
    }
    int units = 0;
    for (const auto &change : changesInSavingPart()) {
        units += change->unitsWritten();
    }
    m_savingPart.clear();
    QVariantMap summary = {{"written", 0},
                           {"total", units},
                           {"skipped", 0},
                           {"unit", m_savingUnit},
                           {"verb", m_savingVerb},
                           {"owner", m_savingOwner},
                           {"undo", false},
                           {"cancelled", cancelled},
                           {"error", said},
                           {"rolledBack", false},
                           {"notes", restored ? QStringLiteral("Seabass put back what the interrupted save had written, "
                                                               "from its backup. Your changes are still staged.")
                                              : QString()},
                           {"passive", m_writingPassively},
                           {"backgroundTag", m_writingPassively ? m_savingTag : QString()},
                           {"backgroundStrongId", m_writingPassively ? m_savingStrongId : QString()}};
    if (const QString root = stickRoot(); !root.isEmpty()) {
        const std::string log = infrastructure::backup::operationLogForStickRoot(root.toStdString());
        summary[QStringLiteral("logUrl")] = QUrl::fromLocalFile(QString::fromStdString(log)).toString(QUrl::FullyEncoded);
    }
    m_savingUndo = false;
    m_lastSummary = summary;
    m_writingPassively = false;
    m_savingTag.clear();
    m_savingStrongId.clear();
    m_sourceReads.reset();
    setWriting(false);
    m_lastSkippedIds.clear();
    m_lastChangedSinceStagedIds.clear();
    m_lastFoundDoneIds.clear();
    m_lastReorderedIds.clear();
    emit pendingChanged();
    emit stateChanged();
    m_registry->sessionStateChanged();
    m_heldStickLocks.reset();
    qCInfo(lcSave) << "session: emitting saveFinished (the changes after an interrupted save were not saved)";
    markDiscardedAfterWrite(m_lastSummary);
    emit saveFinished(m_lastSummary);
    if (std::exchange(m_discardAfterWrite, false)) {
        m_discardPartAfterWrite.clear();
        discard();
    } else if (const QString part = std::exchange(m_discardPartAfterWrite, {}); !part.isEmpty()) {
        discardPart(part);
    }
    releaseLockIfUnneeded();
}

QVariantMap LibraryEditSession::bothHalvesSummary(const QVariantMap &first, const QVariantMap &second) const
{
    const auto sum = [&](const char *key) {
        return first.value(QLatin1String(key)).toInt() + second.value(QLatin1String(key)).toInt();
    };
    const auto joined = [&](const char *key, const QString &by) {
        QStringList parts;
        for (const QVariantMap *half : {&first, &second}) {
            const QString part = half->value(QLatin1String(key)).toString();
            if (!part.isEmpty()) {
                parts << part;
            }
        }
        return parts.join(by);
    };
    QVariantMap both = first;
    for (const char *key : {"written", "total", "skipped", "leftAlone", "leftAloneNoted", "damagedRow", "alreadyDone",
                            "reordered"}) {
        both[QLatin1String(key)] = sum(key);
    }
    both[QStringLiteral("warning")] = joined("warning", QStringLiteral("; "));
    both[QStringLiteral("notes")] = joined("notes", QStringLiteral("\n"));
    both[QStringLiteral("info")] = joined("info", QStringLiteral(" "));
    both[QStringLiteral("infoClauses")] = first.value(QStringLiteral("infoClauses")).toStringList()
                                          + second.value(QStringLiteral("infoClauses")).toStringList();
    // Either half stopped at the user's request; the first never is when
    // the second runs, but the summary says the click, not one half.
    both[QStringLiteral("cancelled")] =
        first.value(QStringLiteral("cancelled")).toBool() || second.value(QStringLiteral("cancelled")).toBool();
    both[QStringLiteral("cancelRequested")] = first.value(QStringLiteral("cancelRequested")).toBool()
        || second.value(QStringLiteral("cancelRequested")).toBool();
    both[QStringLiteral("failedId")] = second.value(QStringLiteral("failedId"));
    // Never "nothing was changed": the first half is on the stick.
    both[QStringLiteral("rolledBack")] = false;
    both[QStringLiteral("stickBusy")] = second.value(QStringLiteral("stickBusy"));
    // Nor "no room, nothing was written", for the same reason.
    both[QStringLiteral("noRoom")] = false;
    QString why = second.value(QStringLiteral("error")).toString().trimmed();
    why.replace(QLatin1String("Nothing was changed"), QLatin1String("Nothing more was changed"));
    if (why.isEmpty()) {
        both[QStringLiteral("error")] = QString();
        return both;
    }
    while (why.endsWith(QLatin1Char('.'))) {
        why.chop(1);
    }
    // The second half went back whole, unless its own way back failed: the
    // stick then holds part of it, and its backups (m_lastBackups, offered
    // as Undo Last Save) are the way back to how the first half left it.
    both[QStringLiteral("error")] =
        (m_interruptedSave
             ? QStringLiteral("Your other edits are saved. The folder moves and new folders are not: %1. Seabass could "
                              "not put the stick back as it was before them: discard them, then use Undo Last Save to "
                              "do that.")
                   .arg(why)
             : QStringLiteral("Your other edits are saved. The folder moves and new folders are not: %1. They are still "
                              "waiting: fix what stopped them, then Save again, or discard them.")
                   .arg(why))
        + leftByOtherEdits();
    return both;
}

QString LibraryEditSession::leftByOtherEdits() const
{
    QStringList pending;
    for (const auto &change : m_changes) {
        pending << change->id();
    }
    QString said;
    for (const auto &change : m_changes) {
        if (const QString note = change->leftByOtherEdits(pending); !note.isEmpty()) {
            said += QLatin1Char(' ') + note;
        }
    }
    return said;
}

void LibraryEditSession::addTreeEditsNotTriedNote(QVariantMap &summary, TreeEditsNotTried why)
{
    const QString note =
        why == TreeEditsNotTried::Failed
            ? QStringLiteral("The folder moves and new folders were not tried, because the other edits did not all "
                             "save. They are still waiting: fix what stopped the save, then Save again, or discard "
                             "them.")
        : why == TreeEditsNotTried::Cancelled
            ? QStringLiteral("The folder moves and new folders were not tried, because the save was stopped before "
                             "them. They are still waiting: Save again to write them, or discard them.")
            : QStringLiteral("The folder moves and new folders were not tried, because some of the other edits are "
                             "still waiting. Save again to write those first and the folder moves and new folders "
                             "after them, or discard them.");
    const QString notes = summary.value(QStringLiteral("notes")).toString();
    summary[QStringLiteral("notes")] = notes.isEmpty() ? note : notes + QLatin1Char('\n') + note;
}

void LibraryEditSession::setSaveOwed(bool owed, const QString &droppedBecause)
{
    if (m_saveOwed == owed && (owed || m_owedSaveDropped == droppedBecause)) {
        return;
    }
    m_saveOwed = owed;
    m_owedSaveDropped = owed ? QString() : droppedBecause;
    emit stateChanged();
    m_registry->sessionStateChanged();
}

std::vector<std::shared_ptr<PendingChange>> LibraryEditSession::freeUpChanges() const
{
    std::vector<std::shared_ptr<PendingChange>> out;
    std::copy_if(m_changes.begin(), m_changes.end(), std::back_inserter(out),
                 [](const auto &change) { return change->owner() == FreeUpSpaceOwner; });
    return out;
}

void LibraryEditSession::checkOwedFreeUp()
{
    if (!m_saveOwed || m_writing || (!m_owedPart.isEmpty() && m_owedPart != FreeUpSpaceOwner)) {
        return;
    }
    const auto now = freeUpChanges();
    if (std::equal(now.begin(), now.end(), m_owedFreeUp.begin(), m_owedFreeUp.end(),
                   [](const auto &change, const auto &asked) { return asked.lock() == change; })) {
        return;
    }
    m_owedFreeUp.clear();
    const auto other = m_owedPart.isEmpty()
        ? std::find_if(m_changes.begin(), m_changes.end(),
                       [](const auto &change) { return change->owner() != FreeUpSpaceOwner; })
        : m_changes.end();
    if (other != m_changes.end()) {
        // The other page's Save, or Save on quit's, still runs, without it.
        m_owedPart = (*other)->owner();
        emit stateChanged();
        m_registry->sessionStateChanged();
    } else {
        setSaveOwed(false, now.empty() ? QString()
                                       : QStringLiteral("what Free Up Space removes changed after you confirmed it. Press "
                                                        "Free Up Space again"));
    }
    emit owedSaveTakenBack(now.empty() ? QString()
                                       : QStringLiteral("What is ticked changed after you confirmed it, so nothing was "
                                                        "removed. Press Free Up Space again to remove what is ticked "
                                                        "now."));
}

void LibraryEditSession::markDiscardedAfterWrite(QVariantMap &summary) const
{
    // Discard Changes was chosen while it waited: said with its end, since
    // the changes go only after it. "discarded" only when nothing is left
    // staged after it; one page's part, the rest staying, is
    // "discardedPart" (#471).
    if (m_discardAfterWrite) {
        summary.insert(QStringLiteral("discarded"), true);
        return;
    }
    if (m_discardPartAfterWrite.isEmpty()) {
        return;
    }
    const bool all = std::all_of(m_changes.begin(), m_changes.end(), [this](const auto &change) {
        return inPartOf(*change, m_discardPartAfterWrite);
    });
    summary.insert(all ? QStringLiteral("discarded") : QStringLiteral("discardedPart"), true);
}

bool LibraryEditSession::waitingForPulledStick() const
{
    return m_waitedForStick && m_waitedForStick->load() && !(m_waitOver && m_waitOver->load());
}

void LibraryEditSession::discard()
{
    if (m_writing) {
        // A save waiting for its pulled stick (#229) has written nothing:
        // it stops, and the changes go once it has.
        if (waitingForPulledStick()) {
            m_discardAfterWrite = true;
            cancelWrite();
        }
        return;
    }
    bool hadChanges = !m_changes.empty();
    m_changes.clear();
    // Nothing left to carry on with: what the cut-off save wrote stays,
    // and Undo Last Save takes it back.
    if (m_cutOff) {
        m_cutOff.reset();
        m_carryOnKept.clear();
        emit canUndoChanged();
    }
    // Discarded after a return that could not be trusted: if the stick at
    // the root now verifies as this one, the page can stage again.
    reverifyReturn();
    updateOwner();
    if (hadChanges) {
        emit pendingChanged();
        emit stateChanged();
        m_registry->sessionStateChanged();
        emit changesDiscarded();
    }
    releaseLockIfUnneeded();
}

void LibraryEditSession::cancelWrite()
{
    if (!m_writing || m_cancelRequested) {
        return;
    }
    m_cancelRequested = true;
    m_writeCancel.cancel();
    // Comparing or checking writes nothing: it ends now, not when a slow
    // read returns.
    if (m_carryOn == CarryOn::Comparing || m_carryOn == CarryOn::Checking) {
        endCarryOn(QString(), true, m_carryOn == CarryOn::Checking);
        return;
    }
    // A save waiting for background reads to let go of the stick sees it
    // at once (#229).
    application::PrefetchRegistry::instance().wakeWriters();
    setWriteProgress(QStringLiteral("Stopping after the current item"), m_writeCurrent, m_writeTotal);
}

void LibraryEditSession::undoLastSaveOverAsked()
{
    if (m_undoAsked.empty()) {
        return;
    }
    m_undoAllowedOver = m_undoAsked;
    undoLastSave();
}

void LibraryEditSession::declineUndoQuestion()
{
    m_undoAsked.clear();
    m_undoAllowedOver.clear();
}

void LibraryEditSession::noteDroppedForUndo(QVariantMap &summary, bool undone)
{
    const int dropped = std::exchange(m_droppedForUndo, 0);
    if (dropped == 0) {
        return;
    }
    // The page said it was staged again, so its going is said too.
    const QString said = undone
        ? (dropped == 1 ? QStringLiteral("The edit staged again after that save was taken back with it. Set it again if "
                                         "you still want it.")
                        : QStringLiteral("The %1 edits staged again after that save were taken back with it. Set them "
                                         "again if you still want them.")
                              .arg(dropped))
        : (dropped == 1 ? QStringLiteral("One edit that was staged again after the last save is not staged any more. Set "
                                         "it again if you still want it.")
                        : QStringLiteral("%1 edits that were staged again after the last save are not staged any more. "
                                         "Set them again if you still want them.")
                              .arg(dropped));
    // The question is shown without the notes, and a yes drops none again.
    if (const QString question = summary.value(QStringLiteral("undoQuestion")).toString(); !question.isEmpty()) {
        summary[QStringLiteral("undoQuestion")] = question + QStringLiteral("\n\n") + said;
        return;
    }
    const QString notes = summary.value(QStringLiteral("notes")).toString();
    summary[QStringLiteral("notes")] = notes.isEmpty() ? said : notes + QLatin1Char('\n') + said;
}

void LibraryEditSession::undoLastSave()
{
    // A yes to the question counts for this press only.
    UndoAsked allowedOver = std::exchange(m_undoAllowedOver, {});
    if (m_writing || m_lastBackups.empty()) {
        return;
    }
    // Refused while anything is pending, as ever: nothing is thrown away
    // by an undo. After an interrupted save the pending changes are the
    // rest of that save, and the page's notice offers to discard them and
    // undo in one press -- saying so, rather than doing it quietly here.
    // Not for edits only stageAgain() staged (#425): nobody chose them
    // since the save, and they were part of what is undone. Without this
    // the button would do nothing right after such a save.
    const bool onlyStagedAgain = !m_interruptedSave && !m_cutOff
        && std::all_of(m_changes.begin(), m_changes.end(),
                       [this](const auto &c) { return m_stagedAgainIds.count(c->id()) > 0; });
    if (dirty() && !onlyStagedAgain) {
        return;
    }
    // After a run cut off by a pull (a save, this undo, or a save found
    // interrupted on the stick after a restart), nothing refuses for a
    // file's content: what is proven Seabass's own passes, the rest is
    // asked about in one question (RestoreBackupsChange::compareAfterCutOff()).
    auto restore = std::make_unique<RestoreBackupsChange>(
        m_lastBackups, std::optional<UndoFingerprints>(m_undoFingerprints),
        m_stickLabel.isEmpty() ? QString() : QStringLiteral("USB Stick ") + m_stickLabel);
    if (m_interruptedSave) {
        restore->compareAfterCutOff(m_cutOffWrites, m_undoWasCutOff);
        restore->lookAtNote();
    }
    // After a finished save it asks about a library another program changed
    // during that save (#514), about damaged files (#519), and about a file
    // that could not be copied aside before the undo writes (#527). The yes
    // to such a question comes back here as allowedOver.
    restore->allowOver(std::move(allowedOver));
    m_undoAsked.clear();
    // The undo is staged alone; the dropped ones come back when it cannot be.
    std::vector<std::shared_ptr<PendingChange>> dropped = std::exchange(m_changes, {});
    updateOwner();
    if (stage(std::move(restore))) {
        m_droppedForUndo = static_cast<int>(dropped.size());
        save();
    } else if (!dropped.empty()) {
        m_changes = std::move(dropped);
        updateOwner();
    }
}

void LibraryEditSession::setStickPresent(bool present, const QString &identityStrength, const QString &mountPoint)
{
    // Where it came back, kept apart from where this session's catalogs
    // are. Back at another mount point it is a new library there, opened
    // like any stick seen for the first time; this session, and what is
    // staged in it, stays where the stick was and cannot be saved (#114).
    const bool elsewhere = present && !mountPoint.isEmpty() && !stickRoot().isEmpty()
        && !application::samePath(stickRoot().toStdString(), mountPoint.toStdString());
    if (m_stickPresent == present && m_stickIdentityStrength == identityStrength && m_stickBackElsewhere == elsewhere) {
        return;
    }
    if (!present && m_writing && m_waitOver && m_waitOver->load()) {
        m_pulledWhileWriting = true;
    }
    m_stickPresent = present;
    m_stickIdentityStrength = identityStrength;
    m_stickBackElsewhere = elsewhere;
    m_returnVerified = false;
    emit stickPresenceChanged();
    if (present && !elsewhere) {
        // It may have been in another Seabass meanwhile (#600).
        forgetSaveSavedOverElsewhere();
        adoptInterruptedSave();
    }
}

bool LibraryEditSession::carriesOnAfterReturn() const
{
    // Not after a second pull, once the save carried on and is writing:
    // that return is not one it waited for, and the notice stays. (Not
    // keyed on the wait being over: the save leaves its wait as soon as
    // the stick is announced back, before the session hears of it.)
    return m_writing && m_waitedForStick && m_waitedForStick->load() && !m_pulledWhileWriting && m_stickPresent
           && !m_stickBackElsewhere
           && (m_stickIdentityStrength == QLatin1String("hardware")
               || m_stickIdentityStrength == QLatin1String("filesystem")
               || m_stickIdentityStrength == QLatin1String("folder"));
}

QString LibraryEditSession::stickRoot() const
{
    const QString &catalog = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    // normal: ".../PIONEER/" has the same root as ".../PIONEER".
    return catalog.isEmpty() ? QString()
                             : qtPathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(catalog.toStdString()));
}

void LibraryEditSession::noteStick()
{
    if (m_stickIdentity.isEmpty()) {
        m_stickIdentity = m_registry->strongStickIdentityAt(stickRoot());
        m_stickSerial = m_registry->stickIdentityAt(stickRoot()).hardwareSerial;
    }
}

bool LibraryEditSession::anotherStickThere(const QString &at)
{
    // Fails open: only two strong ids that differ, or two USB serials (exact
    // copies have the same volume number, #626), say it is another stick.
    // A weak or unknown id on either side says nothing, and the fallback's
    // ids and the stick list's do not agree for one and the same stick.
    const QString root = at.isEmpty() ? stickRoot() : at;
    if (m_stickIdentity.isEmpty() || root.isEmpty()) {
        return false;
    }
    const QString there = m_registry->strongStickIdentityAt(root);
    if (there.isEmpty()) {
        return false;
    }
    const std::string serial = m_registry->stickIdentityAt(root).hardwareSerial;
    return there != m_stickIdentity || (!m_stickSerial.empty() && !serial.empty() && serial != m_stickSerial);
}

QString LibraryEditSession::notTheStickReason()
{
    const QString stick = m_stickLabel.isEmpty() ? QStringLiteral("The stick") : "USB Stick " + m_stickLabel;
    if (!m_returnVerified && m_stickBackElsewhere) {
        return stick + " was plugged back in at another place, and what this page holds names where it was. "
                       "Nothing was written. Discard these changes, leave this page, and open the stick again "
                       "from the stick list.";
    }
    if (!m_returnVerified && m_stickIdentityStrength == QLatin1String("weak")) {
        return stick + " was plugged back in, but only its label and size match, so this may be a different "
                       "stick. Nothing was written. Discard these changes, leave this page, and open the "
                       "stick again from the stick list.";
    }
    if (!anotherStickThere()) {
        return {};
    }
    const QString root = stickRoot();
    return QStringLiteral("The stick at %1 is not %2 any more: another stick is there now. Nothing was written, "
                          "and your changes are kept. Put %2 back in, in the same card reader or adapter, and save "
                          "again. Or discard these changes and open the stick that is there from the stick list.")
        .arg(QDir::toNativeSeparators(root), m_stickLabel.isEmpty() ? QStringLiteral("the one these changes were made on") : "USB Stick " + m_stickLabel);
}

void LibraryEditSession::reverifyReturn()
{
    if (m_returnVerified || !(m_stickBackElsewhere || m_stickIdentityStrength == QLatin1String("weak"))) {
        return;
    }
    const QString there = m_registry->strongStickIdentityAt(stickRoot());
    if (!m_stickIdentity.isEmpty() && there == m_stickIdentity && !anotherStickThere()) {
        m_returnVerified = true;
    }
}

void LibraryEditSession::setWriting(bool writing)
{
    if (m_writing == writing) {
        return;
    }
    m_writing = writing;
    if (!writing) {
        m_libraryReads.reset();
    } else {
        // The save that was owed runs: its saveFinished ends it.
        m_saveOwed = false;
        m_owedSaveDropped.clear();
    }
    emit stateChanged();
    m_registry->sessionStateChanged();
}

void LibraryEditSession::setHalfProgress(const QString &label, int current, int total)
{
    m_halfCurrent = current;
    m_halfTotal = total;
    if (m_barTo <= 0) {
        setWriteProgress(label, current, total);
        return;
    }
    // Not yet counted: the bar stays where this half starts, and never
    // falls back to sweeping between the halves.
    const int span = m_barTo - m_barFrom;
    const int at = total > 0
        ? m_barFrom + static_cast<int>(static_cast<qint64>(span) * std::clamp(current, 0, total) / total)
        : m_barFrom;
    setWriteProgress(label, at, kBothHalvesBar);
}

void LibraryEditSession::setWriteProgress(const QString &label, int current, int total)
{
    m_writeLabel = label;
    m_writeCurrent = current;
    m_writeTotal = total;
    emit writeProgressChanged();
}

}  // namespace seabass::gui
