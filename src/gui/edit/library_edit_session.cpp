// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/browsed_backup_root.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/library_edit_session.hpp"

#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"

#include <QtConcurrent>

#include <filesystem>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <utility>

#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/background_reads.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/stick_layout.hpp"

namespace seabass::gui
{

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

// The files a save was checked against, as it left them: ours, not somebody
// else's. After an undo over newer work the old marks stand: the pages still
// show what they read.
void markReadAs(SaveLoopResult &result, const StickChange &changed, const ReadMarks &readFrom, const std::string &stickRoot)
{
    if (!changed.any() && !readFrom.empty()) {
        result.readAs = marksNow(readFrom, pathFromUtf8(stickRoot));
        result.cutOff = !result.backups.empty() && !anyDatabaseThere(*result.readAs);
    }
}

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
        emit stickSpaceChanged();
    });
    adoptInterruptedSave();
}

// The stick's backups folder, from the catalog paths once known, else from
// the mount point: the same folder SaveContext writes its records to.
std::string LibraryEditSession::stickBackupDir() const
{
    const std::string root = stickRootOnDisk();
    return root.empty() ? std::string() : infrastructure::backup::backupDirForStickRoot(root);
}

QString LibraryEditSession::stickRoot() const
{
    const QString &catalog = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    return catalog.isEmpty() ? m_mountPoint : m_registry->mountPointForPath(catalog);
}

void LibraryEditSession::noteStick()
{
    if (!m_stick.hasNumber()) {
        m_stick = m_registry->stickIdentityAt(stickRoot());
    }
}

bool LibraryEditSession::anotherStickThere() const
{
    return m_stick.isAnotherThan(m_registry->stickIdentityAt(stickRoot()));
}

std::string LibraryEditSession::stickRootOnDisk() const
{
    const QString &catalog = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    return catalog.isEmpty() ? m_mountPoint.toStdString()
                             : infrastructure::backup::stickRootForCatalogPath(catalog.toStdString());
}

void LibraryEditSession::noteStagedFrom()
{
    auto read = StickReadMarks::instance().of(stickRootOnDisk());
    if (read->empty()) {
        // The stick is out just now, its page still shows it.
        read = m_registry->marksAway(m_libraryId);
    }
    // Thousands of files, and a page may stage a thousand changes.
    if (read != m_stagedFromRead) {
        for (const auto &[file, mark] : *read) {
            const auto [at, isNew] = m_stagedFrom.emplace(file, mark);
            if (!isNew && at->second.by.empty() && sameMark(at->second, mark)) {
                // Browse was switched to this library after a playlist edit
                // had looked at it: the same file, and its rows are shown.
                at->second.by = mark.by;
            }
        }
        m_stagedFromRead = read;
    }
}

void LibraryEditSession::noteStaged(const std::vector<const PendingChange *> &changes)
{
    if (m_changes.empty()) {
        m_stagedFrom.clear();
        m_stagedFromRead.reset();
        m_stagedUnread.clear();
        m_saveCutOff = false;
    }
    noteStagedFrom();
    for (const PendingChange *change : changes) {
        // A playlist edit was looked up on the stick by itself.
        const bool forRows = change->playlistEdited().isEmpty();
        const QStringList formats = change->formatsTouched();
        for (const QString &format : formats) {
            if (!knowsLibrary(m_stagedFrom, format.toStdString(), forRows)) {
                m_stagedUnread.insert(format);
            }
        }
    }
}

QString LibraryEditSession::refusalUnread() const
{
    QStringList libraries;
    for (const auto &[format, name] : {std::pair("rekordbox", "the rekordbox library"), std::pair("onelibrary", "OneLibrary"),
                                       std::pair("engine", "the Engine DJ library")}) {
        const QString library = QString::fromLatin1(format);
        if (m_stagedUnread.contains(library)
            && std::any_of(m_changes.begin(), m_changes.end(),
                           [&](const auto &change) { return change->formatsTouched().contains(library); })) {
            libraries << QString::fromLatin1(name);
        }
    }
    if (libraries.isEmpty()) {
        return {};
    }
    if (m_saveCutOff) {
        return QStringLiteral("Not saved: the stick was taken out during the last save, and part of that save may be on it. "
                              "Nothing more was written. Discard all unsaved changes, then use Undo Last Save, or open "
                              "the page again to go on from what is on the stick now.");
    }
    return QStringLiteral("Not saved: Seabass can't tell whether %1 changed on the stick since this page read it. Nothing was "
                          "written. Discard all unsaved changes and open the page again.")
        .arg(libraries.join(QStringLiteral(" or ")));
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
    std::vector<UndoableBackup> found;
    infrastructure::backup::FilesystemBackupStore store(backupDir);
    for (const std::string &id : infrastructure::backup::interruptedSaveRecords(backupDir)) {
        // A record the interrupted save was still writing when the stick
        // went is not one to restore from; the save wrote nothing it
        // covers yet, since it is made before the files it holds change.
        if (store.isRestorable(id)) {
            found.push_back({QString::fromStdString(backupDir), QString::fromStdString(id)});
        }
    }
    if (found.empty()) {
        return;
    }
    m_lastBackups = std::move(found);
    m_lastLeftAs.clear();
    m_interruptedSave = true;
    emit canUndoChanged();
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
    noteStick();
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
        m_stickSpaceWatcher.setFuture(runRead([root] { return infrastructure::backup::measureStickSpace(root); }));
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
    m_registry->lockStore().release(m_libraryId.toStdString(), m_registry->instanceId());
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
// is empty any page may start a new batch.
void LibraryEditSession::clearOwnerIfClean()
{
    if (m_changes.empty()) {
        m_editorOwner.clear();
    }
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

bool LibraryEditSession::stage(std::unique_ptr<PendingChange> change)
{
    if (!change || m_writing) {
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
    if (!m_changes.empty() && !m_editorOwner.isEmpty() && owner != m_editorOwner) {
        emit editorConflict(m_editorOwner, owner);
        return false;
    }
    if (!acquireLock()) {
        return false;
    }
    noteStick();
    noteStaged({change.get()});
    m_editorOwner = owner;
    const QString id = change->id();
    bool wasDirty = dirty();
    auto existing = std::find_if(m_changes.begin(), m_changes.end(),
                                 [&](const auto &c) { return c->id() == id; });
    if (existing != m_changes.end()) {
        *existing = std::shared_ptr<PendingChange>(std::move(change));
    } else {
        m_changes.push_back(std::shared_ptr<PendingChange>(std::move(change)));
    }
    emit pendingChanged();
    if (!wasDirty) {
        emit stateChanged();
        m_registry->sessionStateChanged();
    }
    return true;
}

bool LibraryEditSession::stageAll(std::vector<std::unique_ptr<PendingChange>> changes)
{
    if (changes.empty() || m_writing) {
        return false;
    }
    if (editsBrowsedBackup()) {
        m_registry->reportReadOnlyRefusal(m_libraryId, m_stickLabel);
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
    const QString owner = (*first)->owner();
    if (!m_changes.empty() && !m_editorOwner.isEmpty() && owner != m_editorOwner) {
        emit editorConflict(m_editorOwner, owner);
        return false;
    }
    if (!acquireLock()) {
        return false;
    }
    noteStick();
    std::vector<const PendingChange *> staged;
    for (const auto &change : changes) {
        if (change) {
            staged.push_back(change.get());
        }
    }
    noteStaged(staged);
    m_editorOwner = owner;
    const bool wasDirty = dirty();
    // By id, so replacing an already-staged one stays what it was in
    // stage() without turning the batch into a scan per change.
    std::map<QString, std::size_t> indexById;
    for (std::size_t i = 0; i < m_changes.size(); ++i) {
        indexById.emplace(m_changes[i]->id(), i);
    }
    for (auto &change : changes) {
        if (!change) {
            continue;
        }
        const QString id = change->id();
        if (auto existing = indexById.find(id); existing != indexById.end()) {
            m_changes[existing->second] = std::shared_ptr<PendingChange>(std::move(change));
        } else {
            indexById.emplace(id, m_changes.size());
            m_changes.push_back(std::shared_ptr<PendingChange>(std::move(change)));
        }
    }
    emit pendingChanged();
    if (!wasDirty) {
        emit stateChanged();
        m_registry->sessionStateChanged();
    }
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
    clearOwnerIfClean();
    emit pendingChanged();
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
    clearOwnerIfClean();
    emit pendingChanged();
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

void LibraryEditSession::save()
{
    // Before anything is decided, so a page can note what this save
    // creates. Not for Undo Last Save, which is staged alone.
    const bool undoing = !m_changes.empty() && m_changes.front()->id() == QLatin1String("undo:last-save");
    if (!m_writing && !undoing) {
        emit aboutToSave();
    }
    if (m_writing || m_changes.empty()) {
        return;
    }
    if (m_rekordboxPath.isEmpty() && m_enginePath.isEmpty()) {
        // Same shape as the summary a real save produces: units, and the
        // change's own verb. Without the verb OperationSummaryDialog
        // falls back to "written", which is the wording this file's
        // header exists to reject.
        m_lastSummary = {{"written", 0},
                         {"total", pendingUnits()},
                         {"unit", m_changes.front()->unit()},
                         {"verb", m_changes.front()->verb()},
                         {"cancelled", false},
                         {"error", QStringLiteral("no library path is known for this session")}};
        emit saveFinished(m_lastSummary);
        return;
    }
    if (anotherStickThere()) {
        const QString stick = m_stickLabel.isEmpty() ? QStringLiteral("the one these changes were made on")
                                                     : "USB stick " + m_stickLabel;
        m_lastSummary = {{"written", 0},
                         {"total", pendingUnits()},
                         {"unit", m_changes.front()->unit()},
                         {"verb", m_changes.front()->verb()},
                         {"undo", undoing},
                         {"cancelled", false},
                         {"error", QStringLiteral("Not saved: the stick that is there now is not %1. Nothing was written. "
                                                  "Plug that stick back in, in the same card reader or adapter, and "
                                                  "save again, or discard these changes and "
                                                  "open the stick that is there from the stick list.")
                                       .arg(stick)}};
        if (undoing) {
            m_changes.clear();  // offered again by its button
            clearOwnerIfClean();
            emit pendingChanged();
            emit stateChanged();
            m_registry->sessionStateChanged();
        }
        emit saveFinished(m_lastSummary);
        releaseLockIfUnneeded();
        return;
    }

    m_savingUnit = m_changes.front()->unit();
    m_savingVerb = m_changes.front()->verb();
    m_writeCancel = application::CancellationToken();
    m_cancelRequested = false;
    // No total yet: the save loop announces its one bar, with the undo
    // copy, the items and the commit in one total (#58), as soon as it
    // knows the count, and until then the bar sweeps.
    setWriteProgress(QStringLiteral("Preparing"), 0, 0);
    setWriting(true);

    auto bridge = makeMainThreadShared<SaveProgressBridge>();
    connect(bridge.get(), &QtProgressReporter::started, this,
            [this](const QString &, int total) { setWriteProgress(m_writeLabel, 0, total); });
    connect(bridge.get(), &QtProgressReporter::progressed, this,
            [this](int current) { setWriteProgress(m_writeLabel, current, m_writeTotal); });
    connect(bridge.get(), &QtProgressReporter::warningRaised, this,
            [this](const QString &text) { setWriteProgress(text, m_writeCurrent, m_writeTotal); });

    std::vector<std::shared_ptr<PendingChange>> changes = m_changes;
    QString rekordboxPath = m_rekordboxPath;
    QString enginePath = m_enginePath;
    application::CancellationToken cancel = m_writeCancel;

    noteStagedFrom();  // and what was read since the last change
    const std::string stickRoot = stickRootOnDisk();
    const ReadMarks readFrom = m_stagedFrom;
    const QString unread = undoing ? QString() : refusalUnread();
    const std::vector<UndoableBackup> undone = undoing ? m_lastBackups : std::vector<UndoableBackup>();
    m_watcher.setFuture(QtConcurrent::run([changes, rekordboxPath, enginePath, cancel, bridge, undone, stickRoot, readFrom, unread,
                                           undoing]() {
        SaveLoopResult result;
        bool loopBegan = false;
        StickChange changed;
        QString refusal = refuseIfDjSoftwareRunning();
        if (!refusal.isEmpty()) {
            result.error = refusal;
            return result;
        }
        try {
            const QString &any = rekordboxPath.isEmpty() ? enginePath : rekordboxPath;
            std::optional<BackgroundReads::Pause> noOtherRead;
            try {
                noOtherRead.emplace(stickRoot, cancel);
            } catch (const application::OperationCancelled &) {
                result.cancelled = true;  // while it waited: nothing was written
                return result;
            }
            std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>> locks;
            try {
                locks = infrastructure::backup::acquireStickLocks(
                    {infrastructure::backup::backupDirForCatalogPath(any.toStdString())});
            } catch (const std::system_error &e) {
                // The lock makes its folder: on a stick with nothing free
                // that is the first write to fail (#470).
                if (e.code() != std::errc::no_space_on_device) {
                    throw;
                }
                result.error = QStringLiteral(
                    "Not saved: the stick is full. Nothing was changed. Make room on it, then save again. If it seems "
                    "to have room enough, take the stick out and put it back in first: after a write found it full, a "
                    "stick can go on refusing until then.");
                return result;
            }
            // Under the lock and before the first byte: a player the stick
            // was in, or rekordbox, may have written since the page read
            // it, and these changes were made for what it showed (#627).
            // An undo has its own check, and puts back whole files.
            changed = changeSince(readFrom, pathFromUtf8(stickRoot));
            if (changed.any() && !undoing) {
                result.changedBefore = changed;
                result.error = QStringLiteral("Not saved: %1. Nothing was written. Open the page again, and it reads the "
                                              "stick as it is now.")
                                   .arg(EditSessionRegistry::describe(changed));
                return result;
            }
            if (!unread.isEmpty()) {
                result.error = unread;
                return result;
            }
            auto status = [bridge](const QString &text) { bridge->warn(text.toStdString()); };
            {
                SaveContext ctx(cancel, *bridge, status, rekordboxPath, enginePath);
                // What a change reads on the way is shown by no page.
                const StickReadMarks::NotForAPage forThisSave;
                loopBegan = true;
                result = runSaveLoop(changes, ctx);
                result.loopBegan = true;
                // While the stick is still held, so that nobody else's write is
                // taken for this save's.
                try {
                    result.leftAs = marksOf(undone.empty() ? result.backups : undone);
                } catch (const std::exception &e) {
                    ctx.log().record(std::string("undo: how the files were left could not be read: ") + e.what());
                }
            }
            // Its connections are closed: the last one to close folds a log
            // in, which would look like somebody else's change later.
            markReadAs(result, changed, readFrom, stickRoot);
        } catch (const std::exception &e) {
            result.error = QString::fromStdString(e.what());
            result.loopBegan = loopBegan;
            if (loopBegan && !result.readAs) {
                // Whatever it had written by then is this save's too.
                markReadAs(result, changed, readFrom, stickRoot);
                result.cutOff = result.readAs && !anyDatabaseThere(*result.readAs);
            }
        }
        return result;
    }));
}

void LibraryEditSession::onSaveFinished()
{
    QString thrown;
    SaveLoopResult result = takeResult(m_watcher, &thrown);
    if (!thrown.isEmpty()) {
        result.error = thrown;
    }

    const bool undoing = !m_changes.empty() && m_changes.front()->id() == QLatin1String("undo:last-save");
    std::set<QString> applied(result.appliedIds.begin(), result.appliedIds.end());
    const std::set<QString> skipped(result.skippedIds.begin(), result.skippedIds.end());
    std::set<QString> formats;
    // Counted here, while the changes still exist: the erase below takes
    // the applied ones with it. In units, not in changes -- see
    // PendingChange::unitsWritten(). A skip leaves the pending list with
    // the rest of the applied ones but is not counted as written: it did
    // not do what it was staged for, and the summary is the only place
    // the user would learn that.
    int writtenUnits = 0;
    int skippedUnits = 0;
    int stillPendingUnits = 0;
    for (const auto &change : m_changes) {
        if (applied.count(change->id())) {
            if (skipped.count(change->id())) {
                skippedUnits += change->unitsWritten();
            } else {
                writtenUnits += change->unitsWritten() - change->unitsSkipped();
                skippedUnits += change->unitsSkipped();
            }
            // A skip still invalidates: it counts no repair, but a track
            // deleted since the scan has had its image copied in and an
            // AlbumArt row written before the missing row was noticed.
            for (const QString &format : change->formatsTouched()) {
                formats.insert(format);
            }
        } else {
            stillPendingUnits += change->unitsWritten();
            // A failed save that could not go back whole left part of its
            // changes on the stick, none of them in appliedIds: whatever
            // they touched is re-read rather than shown as it was.
            if (!result.error.isEmpty() && !result.rolledBack) {
                for (const QString &format : change->formatsTouched()) {
                    formats.insert(format);
                }
            }
        }
    }
    m_changes.erase(std::remove_if(m_changes.begin(), m_changes.end(),
                                   [&](const auto &c) { return applied.count(c->id()) > 0; }),
                    m_changes.end());
    if (undoing) {
        // One that was cancelled or failed is offered again, by its
        // button: it is no edit left to save or discard.
        m_changes.clear();
    }
    clearOwnerIfClean();

    for (const QString &format : formats) {
        const QString path = format == "engine" ? m_enginePath : m_rekordboxPath;
        if (!path.isEmpty()) {
            LibraryCatalogCache::instance().invalidateWithOneLibraryMirror(format.toStdString(), path.toStdString());
        }
    }

    if (result.readAs && anyDatabaseThere(*result.readAs)) {
        StickReadMarks::instance().saved(stickRootOnDisk(), *result.readAs);
        m_stagedFrom = std::move(*result.readAs);
        m_registry->stickSavedTo(m_libraryId);
    } else if (result.cutOff) {
        // The stick went during the save. What differs when it is back may
        // be the save's own half or a player's: the rest of the changes is
        // not saved over it. Undo Last Save is the way back, a page that
        // reads the stick anew the way on.
        StickReadMarks::instance().forget(stickRootOnDisk());
        m_stagedFrom.clear();
        m_stagedFromRead.reset();
        for (const auto &change : m_changes) {
            for (const QString &format : change->formatsTouched()) {
                m_stagedUnread.insert(format);
            }
        }
        m_saveCutOff = true;
        m_registry->stickSavedTo(m_libraryId);
    }

    bool undoRan = applied.count(QStringLiteral("undo:last-save")) > 0;
    // A save that finished -- an undo included -- takes the stick's note of
    // a save in progress with it; one that did not leaves it, so a session
    // opened after the stick comes back can still offer the undo.
    const bool finished = result.error.isEmpty();
    // Cancelled before its first change: the stick, its note and the last
    // save's undo are as they were.
    const bool nothingRun = finished && result.cancelled && result.appliedIds.isEmpty();
    if (finished && !nothingRun) {
        const std::string backupDir = stickBackupDir();
        if (!backupDir.empty()) {
            infrastructure::backup::clearSaveInProgress(backupDir);
        }
    }
    const bool madeBackups = !result.backups.empty();  // asked again after they are moved away
    if (undoRan && finished) {
        m_lastBackups.clear();
        m_lastLeftAs.clear();
    } else if (undoing) {
        // Put back after a failed undo, the files are written anew. One it
        // could not put back is still expected the way the save left it.
        for (const auto &[file, mark] : result.leftAs) {
            if (mark.there) {
                m_lastLeftAs[file] = mark;
            }
        }
    } else if (!undoing && !nothingRun && (finished || madeBackups)) {
        // A save refused before it made a backup changed nothing on the
        // stick and leaves the last save's backups -- an adopted
        // interrupted save's among them -- where they were.
        m_lastBackups = std::move(result.backups);
        m_lastLeftAs = std::move(result.leftAs);
    }
    // An undo that itself failed keeps the backups it was restoring from,
    // so it can be tried again. A save that failed with nothing applied
    // (refused, or every change rolled back) is not an interrupted one.
    if (!finished && result.appliedIds.isEmpty() && !madeBackups) {
        const std::string backupDir = stickBackupDir();
        if (!backupDir.empty() && !m_interruptedSave) {
            infrastructure::backup::clearSaveInProgress(backupDir);
        }
    } else if (!nothingRun) {
        m_interruptedSave = !finished && !m_lastBackups.empty();
    }
    emit canUndoChanged();

    m_lastSummary = {
        {"written", writtenUnits},
        {"total", writtenUnits + skippedUnits + stillPendingUnits},
        {"skipped", skippedUnits},
        {"unit", m_savingUnit},
        {"verb", m_savingVerb},
        // The save was Undo Last Save, whether or not it went through:
        // nothing is staged after it.
        {"undo", undoing},
        {"cancelled", result.cancelled},
        {"error", result.error},
        // Distinct from error on purpose: the save worked and the changes
        // stand; something after them did not, and the user should hear it
        // without being told to save again.
        {"warning", result.warning},
        {"failedId", result.failedId},
        // The save failed and went back whole: nothing on the stick
        // changed, and every change is still pending.
        {"rolledBack", result.rolledBack},
        // Not there, or false: refused before anything could be written.
        {"loopBegan", result.loopBegan},
        // Not saved because something else wrote to the stick: the window
        // has a dialog for it, and the page shows no summary.
        {"stickChanged", result.changedBefore.any()},
    };

    setWriting(false);
    for (const QString &id : result.appliedIds) {
        emit changeApplied(id);
    }
    emit pendingChanged();
    emit stateChanged();
    m_registry->sessionStateChanged();
    emit saveFinished(m_lastSummary);
    releaseLockIfUnneeded();
    if (result.changedBefore.any()) {
        m_registry->reportChangedStick(m_libraryId, pathToQString(pathFromUtf8(stickRootOnDisk())), result.changedBefore);
    }
}

void LibraryEditSession::discard()
{
    if (m_writing) {
        return;
    }
    bool hadChanges = !m_changes.empty();
    m_changes.clear();
    clearOwnerIfClean();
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
    setWriteProgress(QStringLiteral("Stopping after the current item"), m_writeCurrent, m_writeTotal);
}

void LibraryEditSession::undoLastSave(bool overNewerWork)
{
    if (m_writing || m_lastBackups.empty()) {
        return;
    }
    // Refused while anything is pending, as ever: nothing is thrown away
    // by an undo. After an interrupted save the pending changes are the
    // rest of that save, and the page's notice offers to discard them and
    // undo in one press -- saying so, rather than doing it quietly here.
    if (dirty()) {
        return;
    }
    // With the stick out every file would read as gone: the undo says so.
    std::error_code ec;
    const QString &any = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    if (!overNewerWork && std::filesystem::exists(pathFromUtf8(any.toStdString()), ec)) {
        const QStringList changed = changedSince(m_lastLeftAs);
        if (!changed.isEmpty()) {
            emit undoNeedsAnswer(changed);
            return;
        }
    }
    if (stage(std::make_unique<RestoreBackupsChange>(m_lastBackups))) {
        save();
    }
}

void LibraryEditSession::setStickPresent(bool present, const QString &identityStrength)
{
    if (m_stickPresent == present && m_stickIdentityStrength == identityStrength) {
        return;
    }
    m_stickPresent = present;
    m_stickIdentityStrength = identityStrength;
    emit stickPresenceChanged();
    if (present) {
        adoptInterruptedSave();
    }
}

void LibraryEditSession::setWriting(bool writing)
{
    if (m_writing == writing) {
        return;
    }
    m_writing = writing;
    emit stateChanged();
    m_registry->sessionStateChanged();
}

void LibraryEditSession::setWriteProgress(const QString &label, int current, int total)
{
    m_writeLabel = label;
    m_writeCurrent = current;
    m_writeTotal = total;
    emit writeProgressChanged();
}

}  // namespace seabass::gui
