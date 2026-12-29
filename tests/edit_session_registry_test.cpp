// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// EditSessionRegistry on its own, over a lock directory of its own: the
// refcounted sessions pages open and close, the process guard
// (anyEditing / anyWriting / anyDirty) the window's quit flow reads, the
// direct-write hold every full-stick writer takes, what another
// instance's lock looks like from here, and a stick pulled from under a
// session with work in it.
//
// Until this test the registry only ran inside the QML suites, where a
// page opens one session and nothing ever asks for the same library
// twice, closes the last reference, or pulls the stick.

#include <QCoreApplication>
#include <QEvent>
#include <QPointer>
#include <QSignalSpy>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::infrastructure::local::FileLibraryEditLockStore;
namespace fs = std::filesystem;

namespace
{

// A staged change that writes nothing. apply() waits for `release` when
// one is given, so a test can look at a session while its save is
// really running.
class NoopChange : public seabass::gui::PendingChange
{
public:
    explicit NoopChange(QString id, std::atomic<bool> *release = nullptr) : m_id(std::move(id)), m_release(release)
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("nothing"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        while (m_release != nullptr && !m_release->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_id;
    std::atomic<bool> *m_release;
};

// A change of one file, backed up first, that writes it and then fails.
class FailingChange : public seabass::gui::PendingChange
{
public:
    FailingChange(fs::path file, std::function<void()> write) : m_file(std::move(file)), m_write(std::move(write)) {}
    QString id() const override { return QStringLiteral("test:fail"); }
    QString description() const override { return QStringLiteral("a change that fails"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &) const override
    {
        return {{seabass::pathToUtf8(m_file), "failing-test"}};
    }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        m_write();
        return seabass::gui::ChangeOutcome::failure(QStringLiteral("refused on purpose"));
    }

private:
    fs::path m_file;
    std::function<void()> m_write;
};

// Writes `files`, each with a backup record of its own.
class WriteFilesChange : public seabass::gui::PendingChange
{
public:
    explicit WriteFilesChange(std::vector<fs::path> files) : m_files(std::move(files)) {}
    QString id() const override { return QStringLiteral("test:write"); }
    QString description() const override { return QStringLiteral("write files"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &) const override
    {
        std::vector<seabass::gui::BackupTarget> targets;
        for (const fs::path &file : m_files) {
            targets.push_back({seabass::pathToUtf8(file), "write-" + std::to_string(targets.size())});
        }
        return targets;
    }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        for (const fs::path &file : m_files) {
            std::ofstream(file, std::ios::binary) << "after";
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    std::vector<fs::path> m_files;
};

std::string contentOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// What the session says at the end of the save, or the undo, `start` begins.
QVariantMap summaryOf(LibraryEditSession *session, const std::function<void()> &start)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    start();
    assert(!finished.isEmpty() || finished.wait(20000));  // a refusal comes at once
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    std::cerr << "  it reported: " << summary.value("error").toString().toStdString() << "\n";
    return summary;
}

std::unique_ptr<FileLibraryEditLockStore> lockStoreIn(const fs::path &dir,
                                                      FileLibraryEditLockStore::LivenessFn liveness = {})
{
    return std::make_unique<FileLibraryEditLockStore>(dir, std::move(liveness));
}

// deleteLater() only runs from the event loop.
void flushDeferredDeletes()
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

}  // namespace

int main(int argc, char **argv)
{
    // No real stick may reach the MediaController this test builds, and
    // no setting it writes may reach the developer's own.
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_edit_session_registry_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");

    QCoreApplication app(argc, argv);
    const fs::path locks = scratch / "locks";

    // Case 1: the same library asked for twice is one session, counted
    // twice; the label a later caller knows fills in one an earlier
    // caller did not; an empty id has no session.
    {
        EditSessionRegistry registry(lockStoreIn(locks));
        QSignalSpy sessionsChanged(&registry, &EditSessionRegistry::sessionsChanged);

        LibraryEditSession *early = registry.sessionFor(QStringLiteral("lib-a"));
        assert(early != nullptr);
        assert(early->stickLabel().isEmpty());
        assert(early->refs() == 0);  // a lookup takes no reference

        LibraryEditSession *first = registry.openSession(QStringLiteral("lib-a"), QStringLiteral("RV2"));
        LibraryEditSession *second = registry.openSession(QStringLiteral("lib-a"), QStringLiteral("OTHER"));
        assert(first == early && second == early);
        assert(first->refs() == 2);
        assert(first->stickLabel() == "RV2");  // filled once, not overwritten
        assert(sessionsChanged.count() == 1);
        assert(registry.hasSession(QStringLiteral("lib-a")));

        assert(registry.openSession(QString(), QStringLiteral("RV2")) == nullptr);
        assert(registry.sessionFor(QString()) == nullptr);
        assert(!registry.hasSession(QString()));
        std::cout << "case 1 (one session per library, refcounted, label filled in) OK\n";

        // Case 2: closing one of two references keeps it; closing the
        // last destroys it; closing a library with no session is nothing.
        QPointer<LibraryEditSession> watched(first);
        registry.closeSession(QStringLiteral("lib-a"));
        assert(registry.hasSession(QStringLiteral("lib-a")));
        assert(first->refs() == 1);
        registry.closeSession(QStringLiteral("lib-a"));
        assert(!registry.hasSession(QStringLiteral("lib-a")));
        assert(sessionsChanged.count() == 2);
        flushDeferredDeletes();
        assert(watched.isNull());
        registry.closeSession(QStringLiteral("never-opened"));
        assert(sessionsChanged.count() == 2);

        // A fresh open after that is a fresh session with one reference.
        LibraryEditSession *again = registry.openSession(QStringLiteral("lib-a"), QStringLiteral("RV2"));
        assert(again->refs() == 1);
        std::cout << "case 2 (the last close destroys the session, an earlier one does not) OK\n";
    }

    // Case 3: a session with work staged holds its library's lock and is
    // not dropped when its page closes; discarding lets it go.
    {
        EditSessionRegistry registry(lockStoreIn(locks));
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib-b"), QStringLiteral("B"));
        assert(!registry.anyEditing() && !registry.anyDirty() && !registry.anyWriting());
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:1"))));
        assert(session->lockHeld());
        assert(registry.anyEditing());
        assert(registry.anyDirty());
        assert(!registry.anyWriting());

        registry.closeSession(QStringLiteral("lib-b"));
        assert(registry.hasSession(QStringLiteral("lib-b")));  // dirty: kept
        assert(session->refs() == 0);

        registry.discardAll();
        assert(!session->dirty());
        assert(!session->lockHeld());  // no page, no work: the cookie went
        assert(!registry.anyEditing());
        std::cout << "case 3 (a dirty session outlives its page; discarding lets it go) OK\n";
    }

    // Case 4: the direct-write hold, across two libraries and nested on
    // one: anyWriting stays on until the last one is left, and leaving a
    // library never entered changes nothing.
    {
        EditSessionRegistry registry(lockStoreIn(locks));
        QSignalSpy stateChanged(&registry, &EditSessionRegistry::stateChanged);
        assert(!registry.enterDirectWrite(QStringLiteral("lib-c"), QStringLiteral("C")).has_value());
        assert(registry.tryEnterDirectWrite(QStringLiteral("lib-c"), QStringLiteral("C")));  // nested
        assert(registry.tryEnterDirectWrite(QStringLiteral("lib-d"), QStringLiteral("D")));
        assert(registry.anyWriting());
        assert(registry.anyEditing());  // writing counts as editing
        assert(!registry.anyDirty());

        registry.leaveDirectWrite(QStringLiteral("lib-c"));
        assert(registry.anyWriting());  // lib-c once more, and lib-d
        registry.leaveDirectWrite(QStringLiteral("lib-c"));
        assert(registry.anyWriting());  // lib-d
        registry.leaveDirectWrite(QStringLiteral("lib-d"));
        assert(!registry.anyWriting());
        const int signalsSoFar = stateChanged.count();
        registry.leaveDirectWrite(QStringLiteral("lib-d"));    // already left
        registry.leaveDirectWrite(QStringLiteral("unknown"));  // never entered
        assert(stateChanged.count() == signalsSoFar);

        // An empty id is a blank drive: nothing to lock, nothing refused.
        assert(!registry.enterDirectWrite(QString(), QString()).has_value());
        assert(!registry.anyWriting());
        std::cout << "case 4 (direct writes nest and span libraries; the last leave ends them) OK\n";
    }

    // Case 5: anyWriting while a session's save is really running, with a
    // second, idle session beside it: the one writing session is enough.
    {
        const fs::path stick = scratch / "stick-e";
        fs::create_directories(stick / "PIONEER");
        EditSessionRegistry registry(lockStoreIn(locks));
        LibraryEditSession *idle = registry.openSession(QStringLiteral("lib-idle"), QStringLiteral("IDLE"));
        LibraryEditSession *busy = registry.openSession(QStringLiteral("lib-e"), QStringLiteral("E"),
                                                        seabass::gui::pathToQString(stick / "PIONEER"));
        std::atomic<bool> release{false};
        assert(busy->stage(std::make_unique<NoopChange>(QStringLiteral("test:save"), &release)));
        QSignalSpy finished(busy, &LibraryEditSession::saveFinished);
        busy->save();
        assert(busy->writing());
        assert(!idle->writing());
        assert(registry.anyWriting());

        // Closing the page of a session mid-save must not drop it.
        registry.closeSession(QStringLiteral("lib-e"));
        assert(registry.hasSession(QStringLiteral("lib-e")));

        release = true;
        assert(finished.wait(20000));
        assert(!busy->writing());
        assert(!registry.anyWriting());
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        // Said before the assert: this failed once under the full suite
        // (2026-09-29, 0.8) and passed on every rerun, with nothing to
        // say which error the save reported.
        if (!summary.value("error").toString().isEmpty()) {
            std::cerr << "the save reported: " << summary.value("error").toString().toStdString() << "\n";
        }
        assert(summary.value("error").toString().isEmpty());
        assert(summary.value("written").toInt() == 1);
        std::cout << "case 5 (anyWriting follows a running save, not the idle session beside it) OK\n";
    }

    // Case 6: another instance's lock, seen from here. Two registries in
    // one process are two instances with two ids over one lock directory.
    {
        EditSessionRegistry holder(lockStoreIn(locks));
        EditSessionRegistry other(lockStoreIn(locks));
        assert(holder.tryEnterDirectWrite(QStringLiteral("lib-f"), QStringLiteral("F")));

        QSignalSpy locksChanged(&other, &EditSessionRegistry::locksChanged);
        const auto refusal = other.enterDirectWrite(QStringLiteral("lib-f"), QStringLiteral("F"));
        assert(refusal.has_value());
        assert(refusal->kind == EditSessionRegistry::Refusal::Kind::Locked);
        assert(refusal->showsLockedDialog());
        assert(!refusal->isReadOnly());
        assert(refusal->holder.value("instanceId").toString().toStdString() == holder.instanceId());
        assert(refusal->holder.value("stickLabel").toString() == "F");
        assert(!other.anyWriting());  // refused: no hold was counted

        assert(other.isLockedByOther(QStringLiteral("lib-f")));
        assert(!holder.isLockedByOther(QStringLiteral("lib-f")));  // its own
        other.refreshLocks();
        assert(other.lockedByOther() == QStringList{QStringLiteral("lib-f")});
        assert(locksChanged.count() == 1);
        other.refreshLocks();  // unchanged: no second signal
        assert(locksChanged.count() == 1);

        // Remove Lock drops it whoever holds it.
        other.removeLock(QStringLiteral("lib-f"));
        assert(other.lockedByOther().isEmpty());
        assert(locksChanged.count() == 2);
        assert(other.lockHolder(QStringLiteral("lib-f")).isEmpty());
        assert(other.tryEnterDirectWrite(QStringLiteral("lib-f"), QStringLiteral("F")));
        other.leaveDirectWrite(QStringLiteral("lib-f"));
        std::cout << "case 6 (another instance's lock refuses, is listed, and can be removed) OK\n";
    }

    // Case 7: a registry going away gives back the direct-write holds it
    // still had, so the next instance is not locked out by a dead one.
    {
        {
            EditSessionRegistry leaving(lockStoreIn(locks));
            assert(leaving.tryEnterDirectWrite(QStringLiteral("lib-g"), QStringLiteral("G")));
        }
        EditSessionRegistry next(lockStoreIn(locks));
        assert(!next.isLockedByOther(QStringLiteral("lib-g")));
        assert(next.tryEnterDirectWrite(QStringLiteral("lib-g"), QStringLiteral("G")));
        next.leaveDirectWrite(QStringLiteral("lib-g"));
        std::cout << "case 7 (a destroyed registry releases its direct-write holds) OK\n";
    }

    // Case 8: a lock whose owner is provably dead is tidied away by
    // refreshLocks() rather than listed.
    {
        EditSessionRegistry holder(lockStoreIn(locks));
        assert(holder.tryEnterDirectWrite(QStringLiteral("lib-h"), QStringLiteral("H")));
        EditSessionRegistry seesItDead(lockStoreIn(locks, [](std::int64_t, std::uint64_t) { return false; }));
        seesItDead.refreshLocks();
        assert(seesItDead.lockedByOther().isEmpty());
        assert(!fs::exists(FileLibraryEditLockStore(locks).pathFor("lib-h")));
        std::cout << "case 8 (a stale lock is removed, not listed) OK\n";
    }

    // Case 9: a stick backup being browsed is read-only, asked of the
    // disk when no media controller knows the library; the refusal names
    // the label, or the library id when there is none.
    {
        const fs::path browsed = scratch / "browsed";
        fs::create_directories(browsed / "PIONEER");
        assert(seabass::infrastructure::local::writeBrowsedBackupMarker(browsed, scratch / "backup.zip", browsed));
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.openSession(QStringLiteral("lib-ro"), QString(), seabass::gui::pathToQString(browsed / "PIONEER"));
        assert(registry.isReadOnlyLibrary(QStringLiteral("lib-ro")));
        assert(!registry.isReadOnlyLibrary(QStringLiteral("no-such-library")));

        QSignalSpy refused(&registry, &EditSessionRegistry::directWriteRefused);
        const auto refusal = registry.enterDirectWrite(QStringLiteral("lib-ro"), QString());
        assert(refusal.has_value() && refusal->isReadOnly() && !refusal->showsLockedDialog());
        assert(!registry.anyWriting());
        assert(refused.count() == 1);
        const QString withoutLabel = refused.takeFirst().at(1).toString();
        assert(withoutLabel.toStdString() == seabass::infrastructure::local::browsedBackupRefusal("lib-ro"));
        assert(!registry.tryEnterDirectWrite(QStringLiteral("lib-ro"), QStringLiteral("Friday set")));
        const QString withLabel = refused.takeFirst().at(1).toString();
        assert(withLabel.toStdString() == seabass::infrastructure::local::browsedBackupRefusal("Friday set"));
        std::cout << "case 9 (a browsed backup refuses a direct write, named) OK\n";
    }

    // Case 10: a stick pulled from under a session. One with work in it
    // is marked gone and offered to the window; the session stays even
    // with no page and nothing staged; the stick coming back marks it
    // present; an idle session is left alone.
    {
        seabass::gui::MediaController media;
        EditSessionRegistry registry(lockStoreIn(locks));
        QSignalSpy controllerChanged(&registry, &EditSessionRegistry::mediaControllerChanged);
        registry.setMediaController(&media);
        registry.setMediaController(&media);  // the same one again: no signal
        assert(controllerChanged.count() == 1);
        assert(registry.mediaController() == &media);

        LibraryEditSession *idle = registry.openSession(QStringLiteral("lib-idle"), QStringLiteral("IDLE"));
        LibraryEditSession *working = registry.openSession(QStringLiteral("lib-gone"), QStringLiteral("GONE"));
        assert(working->stage(std::make_unique<NoopChange>(QStringLiteral("test:gone"))));

        QSignalSpy removedChanged(&registry, &EditSessionRegistry::stickRemovedSessionChanged);
        emit media.stickRemoved(QStringLiteral("lib-idle"), QStringLiteral("IDLE"));
        assert(idle->stickPresent());
        assert(registry.stickRemovedSession() == nullptr);
        emit media.stickRemoved(QStringLiteral("unknown"), QStringLiteral("X"));
        assert(registry.stickRemovedSession() == nullptr);

        emit media.stickRemoved(QStringLiteral("lib-gone"), QStringLiteral("GONE"));
        assert(!working->stickPresent());
        assert(registry.stickRemovedSession() == working);
        assert(removedChanged.count() == 1);
        emit media.stickRemoved(QStringLiteral("lib-gone"), QStringLiteral("GONE"));  // told twice
        assert(removedChanged.count() == 1);

        // The window's dialog is up for it: neither the page closing nor
        // the work being discarded may take the session from under it.
        registry.closeSession(QStringLiteral("lib-gone"));
        working->discard();
        registry.closeSession(QStringLiteral("lib-gone"));
        assert(registry.hasSession(QStringLiteral("lib-gone")));

        emit media.stickReturned(QStringLiteral("lib-gone"), QStringLiteral("uuid"));
        assert(working->stickPresent());
        assert(working->stickIdentityStrength() == "uuid");
        emit media.stickReturned(QStringLiteral("unknown"), QStringLiteral("uuid"));  // no session: nothing

        registry.acknowledgeStickReturned();
        assert(registry.stickRemovedSession() == nullptr);
        assert(removedChanged.count() == 2);
        registry.acknowledgeStickReturned();  // nothing left to acknowledge
        assert(removedChanged.count() == 2);

        registry.setMediaController(nullptr);
        assert(registry.mediaController() == nullptr);
        emit media.stickRemoved(QStringLiteral("lib-idle"), QStringLiteral("IDLE"));  // disconnected
        assert(registry.stickRemovedSession() == nullptr);
        std::cout << "case 10 (a pulled stick flags the session with work in it, and only that one) OK\n";
    }

    // Case 10b: a stick a write has (a backup, a restore) is not ejected,
    // and the page says why; another stick's eject is not refused.
    {
        seabass::gui::MediaController media;
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        std::vector<seabass::application::DetectedStick> sticks(2);
        for (size_t i = 0; i < 2; ++i) {
            const std::string name = i == 0 ? "BUSY" : "FREE";
            sticks[i].devicePath = "/dev/seabass-test-no-such-device-" + name;
            sticks[i].mountPoint = seabass::pathToUtf8(scratch / name);
            sticks[i].label = name;
            sticks[i].mounted = true;
            sticks[i].identity.filesystemUuid = "uuid-" + name;
        }
        const QString device = QString::fromStdString(sticks[0].devicePath);
        const QString busyId = QString::fromStdString(sticks[0].identity.libraryId());
        const QString otherId = QString::fromStdString(sticks[1].identity.libraryId());
        media.sticksModel()->setSticks(sticks);

        assert(registry.ejectRefusal(busyId, QStringLiteral("BUSY")).isEmpty());
        assert(!registry.enterDirectWrite(busyId, QStringLiteral("BUSY")).has_value());
        media.unmountStick(device);
        if (media.busy() || !media.errorMessage().contains(QStringLiteral("USB stick BUSY is not ejected"))) {
            std::cerr << "FAIL: the eject of a stick being written went ahead: " << media.errorMessage().toStdString() << "\n";
            return 1;
        }
        assert(registry.ejectRefusal(otherId, QStringLiteral("FREE")).isEmpty());
        registry.leaveDirectWrite(busyId);
        assert(registry.ejectRefusal(busyId, QStringLiteral("BUSY")).isEmpty());
        std::cout << "case 10b (a stick being written is not ejected) OK\n";
    }

    // Case 11: where a library path puts the stick root, and the quit
    // flag's signal.
    {
        EditSessionRegistry registry(lockStoreIn(locks));
        const fs::path root = scratch / "stick-k";
        assert(registry.mountPointForPath(seabass::gui::pathToQString(root / "PIONEER"))
               == seabass::gui::pathToQString(root));
        assert(registry.mountPointForPath(seabass::gui::pathToQString(root / "Engine Library"))
               == seabass::gui::pathToQString(root));
        assert(registry.mountPointForPath(seabass::gui::pathToQString(root)) == seabass::gui::pathToQString(root));
        assert(registry.mountPointForPath(QString()).isEmpty());
        assert(registry.libraryIdForPath(QString()).isEmpty());

        QSignalSpy quitChanged(&registry, &EditSessionRegistry::quitAfterSaveChanged);
        registry.setQuitAfterSave(true);
        registry.setQuitAfterSave(true);
        assert(registry.quitAfterSave());
        assert(quitChanged.count() == 1);
        std::cout << "case 11 (catalog folders map to their stick root; quit flag) OK\n";
    }

    // Case 12: after a save that failed, Seabass started again offers Undo
    // Last Save only when the stick could not be put back (#271). A folder
    // in the file's place keeps it from going back.
    for (const bool goesBack : {true, false}) {
        const fs::path stick = scratch / (goesBack ? "stick-back" : "stick-stuck");
        const fs::path file = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const QString pioneer = seabass::gui::pathToQString(stick / "PIONEER");
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << "before";
        {
            EditSessionRegistry registry(lockStoreIn(locks));
            LibraryEditSession *session = registry.openSession(QStringLiteral("lib-l"), QStringLiteral("L"), pioneer);
            assert(session->stage(std::make_unique<FailingChange>(file, [&file, goesBack]() {
                if (goesBack) {
                    std::ofstream(file, std::ios::binary) << "after";
                } else {
                    fs::remove(file);
                    fs::create_directories(file / "in the way");
                }
            })));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            assert(finished.wait(20000));
            const QVariantMap summary = finished.takeFirst().at(0).toMap();
            std::cerr << "  the save reported: " << summary.value("error").toString().toStdString() << "\n";
            assert(summary.value("error").toString().contains(QLatin1String("refused on purpose")));
            assert(summary.value("rolledBack").toBool() == goesBack);
            assert(session->canUndo() == !goesBack && session->interruptedSave() == !goesBack);
        }
        EditSessionRegistry next(lockStoreIn(locks));
        LibraryEditSession *again = next.openSession(QStringLiteral("lib-l"), QStringLiteral("L"), pioneer);
        assert(again->canUndo() == !goesBack && again->interruptedSave() == !goesBack);
        if (!goesBack) {
            fs::remove_all(file);
            QSignalSpy undone(again, &LibraryEditSession::saveFinished);
            again->undoLastSave();
            assert(undone.wait(20000));
            assert(undone.takeFirst().at(0).toMap().value("error").toString().isEmpty());
            assert(!again->canUndo() && !again->interruptedSave());
        }
        std::ifstream in(file, std::ios::binary);
        assert(std::string(std::istreambuf_iterator<char>(in), {}) == "before");
    }
    std::cout << "case 12 (a save that could not go back is offered for undo next time, one that did is not) OK\n";

    // Case 13: an undo that was refused for room, stopped halfway or was
    // cancelled is no edit left to save, and Undo Last Save runs again (#470).
    for (const std::string how : {"refused", "stopped", "cancelled"}) {
        std::cerr << "  an undo that is " << how << "\n";
        const fs::path stick = scratch / ("stick-undo-" + how);
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path folder = stick / "PIONEER" / "other";
        const fs::path other = folder / "OTHER.DAT";
        for (const fs::path &file : {pdb, other}) {
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << "before";
        }
        EditSessionRegistry registry(lockStoreIn(locks));
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib-m"), QStringLiteral("M"),
                                                           seabass::gui::pathToQString(stick / "PIONEER"));
        assert(session->stage(std::make_unique<WriteFilesChange>(std::vector<fs::path>{other, pdb})));
        assert(summaryOf(session, [&] { session->save(); }).value("error").toString().isEmpty());
        assert(contentOf(pdb) == "after" && contentOf(other) == "after" && session->canUndo());

        const auto undo = [&] { session->undoLastSave(); };
        QVariantMap first;
        if (how == "refused") {
            seabass::infrastructure::backup::setFreeBytesMeterForTesting(
                [](const fs::path &) { return std::optional<std::uint64_t>(0); });
            first = summaryOf(session, undo);
            assert(first.value("error").toString().contains(QLatin1String("then press Undo Last Save again")));
            assert(first.value("rolledBack").toBool());
            seabass::infrastructure::backup::setFreeBytesMeterForTesting({});
        } else if (how == "stopped") {
            // A file where the folder of the record restored last goes.
            fs::rename(folder, stick / "aside");
            std::ofstream(folder, std::ios::binary) << "in the way";
            // Its file is gone, which is asked about first (#413).
            first = summaryOf(session, [&] { session->undoLastSave(true); });
            assert(first.value("error").toString().contains(QLatin1String("Undo Last Save stopped at backup")));
            fs::remove(folder);
            fs::rename(stick / "aside", folder);
        } else {
            const auto cancel = QObject::connect(session, &LibraryEditSession::stateChanged, session, [session] {
                session->cancelWrite();
            });
            first = summaryOf(session, undo);
            QObject::disconnect(cancel);
            assert(first.value("cancelled").toBool() && first.value("error").toString().isEmpty());
        }
        assert(first.value("undo").toBool());
        assert(contentOf(pdb) == "after" && contentOf(other) == "after");
        assert(!session->dirty() && session->canUndo());

        const QVariantMap again = summaryOf(session, undo);
        assert(again.value("error").toString().isEmpty() && again.value("undo").toBool());
        assert(contentOf(pdb) == "before" && contentOf(other) == "before");
        assert(!session->dirty() && !session->canUndo());
    }
    std::cout << "case 13 (an undo that did not go through can be pressed again) OK\n";

    // Case 14: a save cancelled before its first change leaves the stick as
    // it was: no undo copy, no note of a save that did not finish, and the
    // note of one that really didn't still there, with its undo (#470).
    for (const bool earlier : {false, true}) {
        std::cerr << "  a save cancelled in its undo copy, " << (earlier ? "after one that did not finish" : "alone") << "\n";
        const fs::path stick = scratch / (earlier ? "stick-cancel-earlier" : "stick-cancel");
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const QString pioneer = seabass::gui::pathToQString(stick / "PIONEER");
        fs::create_directories(pdb.parent_path());
        std::ofstream(pdb, std::ios::binary) << "before";
        const std::string backups = seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick));
        const auto records = [&backups] {
            std::vector<std::string> ids;
            std::error_code ec;
            for (const auto &entry : fs::directory_iterator(seabass::pathFromUtf8(backups), ec)) {
                if (entry.is_directory()) {
                    ids.push_back(seabass::pathToUtf8(entry.path().filename()));
                }
            }
            return ids;
        };
        const auto change = [&pdb] { return std::make_unique<WriteFilesChange>(std::vector<fs::path>{pdb}); };
        if (earlier) {
            EditSessionRegistry registry(lockStoreIn(locks));
            LibraryEditSession *session = registry.openSession(QStringLiteral("lib-n"), QStringLiteral("N"), pioneer);
            assert(session->stage(change()));
            assert(summaryOf(session, [&] { session->save(); }).value("error").toString().isEmpty());
            assert(records().size() == 1);
            assert(seabass::infrastructure::backup::noteSaveInProgress(backups, records()));
        }
        const std::vector<std::string> before = records();
        {
            EditSessionRegistry registry(lockStoreIn(locks));
            LibraryEditSession *session = registry.openSession(QStringLiteral("lib-n"), QStringLiteral("N"), pioneer);
            assert(session->interruptedSave() == earlier);
            assert(session->stage(change()));
            QObject::connect(session, &LibraryEditSession::stateChanged, session, [session] { session->cancelWrite(); });
            const QVariantMap summary = summaryOf(session, [&] { session->save(); });
            assert(summary.value("cancelled").toBool() && summary.value("error").toString().isEmpty());
            assert(session->dirty() && session->canUndo() == earlier && session->interruptedSave() == earlier);
        }
        assert(contentOf(pdb) == (earlier ? "after" : "before"));
        assert(seabass::infrastructure::backup::interruptedSaveRecords(backups) == before);
        assert(records() == before);
        EditSessionRegistry next(lockStoreIn(locks));
        LibraryEditSession *again = next.openSession(QStringLiteral("lib-n"), QStringLiteral("N"), pioneer);
        assert(again->canUndo() == earlier && again->interruptedSave() == earlier);
        if (earlier) {
            assert(summaryOf(again, [&] { again->undoLastSave(); }).value("error").toString().isEmpty());
            assert(contentOf(pdb) == "before");
        }
    }
    std::cout << "case 14 (a save cancelled before its first change leaves no note, and an earlier one's) OK\n";

    // Case 15: what a player or another program wrote after the save is
    // asked about before an undo replaces it (#413).
    for (const std::string what : {"library", "log", "nothing"}) {
        std::cerr << "  an undo after a player wrote " << what << "\n";
        const fs::path stick = scratch / ("stick-newer-" + what);
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path db = stick / "PIONEER" / "rekordbox" / "exportLibrary.db";
        fs::create_directories(pdb.parent_path());
        for (const fs::path &file : {pdb, db}) {
            std::ofstream(file, std::ios::binary) << "before";
        }
        EditSessionRegistry registry(lockStoreIn(locks));
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib-o"), QStringLiteral("O"),
                                                           seabass::gui::pathToQString(stick / "PIONEER"));
        assert(session->stage(std::make_unique<WriteFilesChange>(std::vector<fs::path>{pdb, db})));
        assert(summaryOf(session, [&] { session->save(); }).value("error").toString().isEmpty());
        assert(session->canUndo());

        QSignalSpy asked(session, &LibraryEditSession::undoNeedsAnswer);
        if (what != "nothing") {
            const fs::path written = what == "library" ? pdb : fs::path(stick / "PIONEER/rekordbox/exportLibrary.db-wal");
            std::ofstream(written, std::ios::binary) << "newer work";
            session->undoLastSave();
            if (asked.size() != 1 || session->writing() || contentOf(written) != "newer work") {
                std::cerr << "FAIL: the undo went over newer work without asking\n";
                return 1;
            }
            assert(asked.first().at(0).toStringList()
                   == QStringList{what == "library" ? QStringLiteral("the rekordbox library") : QStringLiteral("OneLibrary")});
            assert(!session->dirty() && session->canUndo());
        }
        const bool anyway = what != "nothing";
        assert(summaryOf(session, [&] { session->undoLastSave(anyway); }).value("error").toString().isEmpty());
        assert(asked.size() == (anyway ? 1 : 0));
        assert(contentOf(pdb) == "before" && contentOf(db) == "before" && !session->canUndo());
    }
    std::cout << "case 15 (an undo asks before it replaces newer work) OK\n";

    // Case 16 (#626): the sticks the open pages read. Another one at a
    // page's place is noticed, for a page under the one in front too, until
    // the page is closed; the same stick back is the page's again.
    {
        const auto at = std::make_shared<std::map<QString, seabass::application::StickIdentity>>();
        EditSessionRegistry::setStickIdentityProbeForTesting([at](const QString &root) {
            const auto it = at->find(root);
            return it == at->end() ? seabass::application::StickIdentity{} : it->second;
        });
        const auto stick = [](const char *uuid) {
            seabass::application::StickIdentity identity;
            identity.filesystemUuid = uuid;
            return identity;
        };
        EditSessionRegistry registry(lockStoreIn(locks));
        const fs::path mount = scratch / "swapped-626";
        const QString root = seabass::gui::pathToQString(mount);
        const QString elsewhere = seabass::gui::pathToQString(scratch / "swapped-626-elsewhere");
        fs::create_directories(mount / "PIONEER");
        fs::create_directories(mount / "Engine Library");
        const QString pioneer = seabass::gui::pathToQString(mount / "PIONEER");
        const QString engine = seabass::gui::pathToQString(mount / "Engine Library");
        QObject browse;
        QObject onTop;
        const auto entry = [](QObject *page, const QString &path, const char *label) {
            return QVariant(QVariantMap{{QStringLiteral("page"), QVariant::fromValue(page)},
                                        {QStringLiteral("path"), path},
                                        {QStringLiteral("label"), QString::fromUtf8(label)}});
        };
        const QVariantList browseOnly{entry(&browse, pioneer, "MAIN"), entry(&browse, engine, "MAIN")};
        (*at)[root] = stick("A");
        registry.setOpenPages(browseOnly);
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty());
        // Swapped, and never seen gone. The page listed again keeps A.
        (*at)[root] = stick("B");
        registry.setOpenPages(browseOnly);
        assert(registry.anotherStickAt(pioneer) && registry.anotherStickAt(engine) && registry.anotherStickAt(root));
        assert(!registry.anotherStickAt(elsewhere));
        // Asked for by the page's path: no session, whoever asks.
        const QString here = registry.libraryIdForPath(pioneer);
        assert(!here.isEmpty() && registry.sessionFor(here) == nullptr);
        assert(registry.sessionFor(registry.libraryIdForPath(engine)) == nullptr);
        assert(registry.sessionFor(QStringLiteral("lib-626-elsewhere")) != nullptr && "another library is not concerned");
        // Under a page of its own, opened on B.
        registry.setOpenPages(browseOnly + QVariantList{entry(&onTop, pioneer, "SPARE")});
        assert(registry.anotherStickAt(pioneer));
        assert(registry.swappedStick().value(QStringLiteral("label")).toString() == QLatin1String("MAIN"));
        // Pulled, or not to be told apart: not another one. A back: no swap.
        at->clear();
        assert(!registry.anotherStickAt(pioneer));
        (*at)[root] = stick("A");
        assert(registry.anotherStickAt(pioneer) && "the page on top was opened on B");
        registry.setOpenPages(browseOnly);
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty());
        at->clear();
        (*at)[elsewhere] = stick("A");
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty());
        // Back at the start page: B is a stick like any other.
        at->clear();
        (*at)[root] = stick("B");
        assert(registry.anotherStickAt(pioneer));
        registry.setOpenPages({});
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty());
        assert(registry.sessionFor(here) != nullptr && "at once");
        registry.setOpenPages(browseOnly);
        assert(!registry.anotherStickAt(pioneer) && "a page opened on B");
        registry.setOpenPages({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
    std::cout << "case 16 (#626: another stick where an open page's was) OK\n";

    // Case 17 (#626): what was staged for one stick is never saved onto
    // another in its place, and neither is its undo; the same stick back
    // takes it. A stick without a number is a known limit: not refused.
    {
        const auto there = std::make_shared<seabass::application::StickIdentity>();
        EditSessionRegistry::setStickIdentityProbeForTesting([there](const QString &) { return *there; });
        const fs::path stick = scratch / "saved-onto-626";
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        fs::create_directories(pdb.parent_path());
        std::ofstream(pdb, std::ios::binary) << "before";
        const auto change = [&] { return std::make_unique<WriteFilesChange>(std::vector<fs::path>{pdb}); };
        EditSessionRegistry registry(lockStoreIn(locks));
        there->filesystemUuid = "A";
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib-626"), QStringLiteral("MAIN"),
                                                           seabass::gui::pathToQString(stick / "PIONEER"));
        assert(session->stage(change()));
        there->filesystemUuid = "B";
        QString error = summaryOf(session, [&] { session->save(); }).value("error").toString();
        assert(error.contains(QStringLiteral("the same card reader or adapter")));
        assert(error.contains(QStringLiteral("not USB stick MAIN")) && error.contains(QStringLiteral("Nothing was written")));
        assert(contentOf(pdb) == "before" && session->dirty() && !session->writing());
        there->filesystemUuid = "A";
        assert(summaryOf(session, [&] { session->save(); }).value("error").toString().isEmpty());
        assert(contentOf(pdb) == "after" && session->canUndo() && !session->dirty());
        there->filesystemUuid = "B";
        error = summaryOf(session, [&] { session->undoLastSave(true); }).value("error").toString();
        assert(error.contains(QStringLiteral("Nothing was written")));
        assert(contentOf(pdb) == "after" && session->canUndo() && !session->dirty());
        there->filesystemUuid.clear();
        assert(summaryOf(session, [&] { session->undoLastSave(true); }).value("error").toString().isEmpty());
        assert(contentOf(pdb) == "before");
        EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
    std::cout << "case 17 (#626: a save goes onto no other stick) OK\n";

    // Case 18 (#626): an exact copy has the volume number of the stick it was
    // copied from, and so its library id. The USB serial tells the two apart,
    // for the open page and for the changes staged. Where one tells none,
    // nothing is refused.
    {
        const auto there = std::make_shared<seabass::application::StickIdentity>();
        EditSessionRegistry::setStickIdentityProbeForTesting([there](const QString &) { return *there; });
        const fs::path mount = scratch / "copies-626";
        fs::create_directories(mount / "PIONEER");
        const QString pioneer = seabass::gui::pathToQString(mount / "PIONEER");
        EditSessionRegistry registry(lockStoreIn(locks));
        QObject browse;
        const QVariantList pages{QVariantMap{{QStringLiteral("page"), QVariant::fromValue(&browse)},
                                             {QStringLiteral("path"), pioneer},
                                             {QStringLiteral("label"), QStringLiteral("MAIN")}}};
        there->filesystemUuid = "5E96-EE7A";
        there->hardwareSerial = "ONE";
        registry.setOpenPages(pages);
        const QString id = registry.libraryIdForPath(pioneer);
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("MAIN"), pioneer);
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:one"))));
        assert(!session->anotherStickThere() && !registry.anotherStickAt(pioneer));
        there->hardwareSerial = "TWO";
        assert(registry.anotherStickAt(pioneer) && registry.sessionFor(id) == nullptr && session->anotherStickThere());
        there->hardwareSerial.clear();
        assert(!registry.anotherStickAt(pioneer) && !session->anotherStickThere() && "no serial says nothing");
        there->hardwareSerial = "ONE";
        assert(!registry.anotherStickAt(pioneer) && !session->anotherStickThere() && "the same one back");

        // The copy opened from the start page is edited as itself, not in
        // what is left of the first one's session.
        session->discard();
        registry.setOpenPages({});
        session->release();
        assert(session->refs() == 0 && registry.hasSession(id));
        there->hardwareSerial = "TWO";
        LibraryEditSession *second = registry.openSession(id, QStringLiteral("COPY"), pioneer);
        assert(second && !second->anotherStickThere());
        assert(second->stage(std::make_unique<NoopChange>(QStringLiteral("test:two"))));
        second->discard();
        registry.closeSession(id);

        // Formatted by Seabass, from a page above this one: a new number, and
        // no other stick. Another one in its place still is.
        there->hardwareSerial = "ONE";
        registry.setOpenPages(pages);
        const seabass::application::StickIdentity was = *there;
        there->filesystemUuid = "NEW-NUMBER";
        assert(registry.anotherStickAt(pioneer) && "not by Seabass: nobody can tell");
        registry.driveFormatted(was);
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty() && "formatted, the page goes on");
        there->filesystemUuid = "OTHER";
        there->hardwareSerial = "TWO";
        assert(registry.anotherStickAt(pioneer) && "another one, by its serial");
        there->filesystemUuid = "NEW-NUMBER";
        there->hardwareSerial = "ONE";
        registry.setOpenPages(pages);
        there->filesystemUuid = "OTHER";
        there->hardwareSerial.clear();
        registry.setOpenPages(pages);
        assert(registry.anotherStickAt(pioneer) && "the page is held to the new number from then on");
        registry.setOpenPages({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
    std::cout << "case 18 (#626: two copies with one volume number) OK\n";

    std::cout << "edit_session_registry_test: all cases passed\n";
    return 0;
}
