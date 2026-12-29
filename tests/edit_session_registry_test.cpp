// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// EditSessionRegistry on its own, over a lock directory of its own: the
// refcounted sessions pages open and close, the process guard
// (anyEditing / anyWriting / anyDirty) the window's quit flow reads, what
// kind of activity holds a library (holdingActivity) for the process
// guard's warning, the
// direct-write hold every full-stick writer takes, what another
// instance's lock looks like from here, and a stick pulled from under a
// session with work in it.
//
// Until this test the registry only ran inside the QML suites, where a
// page opens one session and nothing ever asks for the same library
// twice, closes the last reference, or pulls the stick.

// syncs may do nothing: the wait for a save is long, never too short

#include <QCoreApplication>
#include <QEvent>
#include <QPointer>
#include <QRegularExpression>
#include <QSignalSpy>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "application/prefetch_registry.hpp"
#include "application/path_key.hpp"
#include "domain/sync_planning.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/write_places.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::PendingChange;
namespace domain = seabass::domain;
using seabass::infrastructure::local::FileLibraryEditLockStore;
namespace fs = std::filesystem;

namespace
{

// Notes when it is applied, and may ask to be the last.
class OrderedChange : public seabass::gui::PendingChange
{
public:
    OrderedChange(QString id, bool last, std::shared_ptr<QStringList> applied, bool restagedLast = false)
        : m_id(std::move(id)), m_last(last), m_applied(std::move(applied)), m_restagedLast(restagedLast)
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("in order"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    bool appliesLast() const override { return m_last; }
    bool restagedGoesLast() const override { return m_restagedLast; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        *m_applied << m_id;
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_id;
    bool m_last;
    std::shared_ptr<QStringList> m_applied;
    bool m_restagedLast;
};

// An edit of a playlist by its names alone, one that goes last when it is
// staged again.
class NamedChange : public OrderedChange
{
public:
    NamedChange(QString id, QString edits, QStringList removes, QStringList makes, QStringList keys = {}, bool folder = false)
        : OrderedChange(std::move(id), false, std::make_shared<QStringList>(), true), m_edits(std::move(edits)),
          m_removes(std::move(removes)), m_makes(std::move(makes)), m_keys(std::move(keys)), m_folder(folder)
    {
    }
    QString playlistEdited() const override { return m_edits; }
    QStringList playlistNamesRemoved() const override { return m_removes; }
    QStringList playlistNamesMade() const override { return m_makes; }
    QStringList unitKeys() const override { return QStringList{id()} + m_keys; }
    bool takesPlaylistsInsideAlong() const override { return m_folder; }

private:
    QString m_edits;
    QStringList m_removes;
    QStringList m_makes;
    QStringList m_keys;
    bool m_folder;
};

// A staged change that writes nothing. apply() waits for `release` when
// one is given, so a test can look at a session while its save is
// really running.
class NoopChange : public seabass::gui::PendingChange
{
public:
    explicit NoopChange(QString id, std::atomic<bool> *release = nullptr,
                        seabass::gui::ChangeOutcome outcome = seabass::gui::ChangeOutcome::success())
        : m_id(std::move(id)), m_release(release), m_outcome(std::move(outcome))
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
        return m_outcome;
    }

private:
    QString m_id;
    std::atomic<bool> *m_release;
    seabass::gui::ChangeOutcome m_outcome;
};

// The same as a playlist tree edit: beside another change, the second half
// of the save.
class TreeNoopChange : public NoopChange
{
public:
    using NoopChange::NoopChange;
    bool reshapesPlaylistTree() const override { return true; }
};

// A change that finds what it was for there already (#410: a track the
// playlist holds): a skip that says it was found done.
class FoundDoneChange : public NoopChange
{
public:
    explicit FoundDoneChange(QString id)
        : NoopChange(std::move(id), nullptr, seabass::gui::ChangeOutcome::skip())
    {
    }
    bool foundDone() const override { return true; }
};

// Found done, with something put in step on the way (#410 review: the
// order of a playlist that held the track already).
class ReorderedChange : public FoundDoneChange
{
public:
    using FoundDoneChange::FoundDoneChange;
    bool onlyReordered() const override { return true; }
};

// A change that says it has begun, for a test that stops the save while it is being written.
class StartedChange : public NoopChange
{
public:
    StartedChange(QString id, std::atomic<bool> *release, std::atomic<bool> *started)
        : NoopChange(std::move(id), release), m_started(started)
    {
    }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &context) override
    {
        m_started->store(true);
        return NoopChange::apply(context);
    }

private:
    std::atomic<bool> *m_started;
};

// Waits for `release`, then writes four analysis files durably into
// `dir`: their closes are handed to the close pool, so a save that ends
// with one still open would be seen.
class DurableWriteChange : public seabass::gui::PendingChange
{
public:
    DurableWriteChange(QString id, fs::path dir, std::atomic<bool> *release)
        : m_id(std::move(id)), m_dir(std::move(dir)), m_release(release)
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("four analysis files"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        while (!m_release->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        for (int i = 0; i < 4; ++i) {
            if (!seabass::infrastructure::writeFileDurablyAtomic(
                    seabass::pathToUtf8(m_dir / ("ANLZ000" + std::to_string(i) + ".EXT")), "analysis")) {
                return seabass::gui::ChangeOutcome::failure(QStringLiteral("could not write"));
            }
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_id;
    fs::path m_dir;
    std::atomic<bool> *m_release;
};

// One unit with the others of `keys`: meets a damaged Engine row, as the
// Engine cue writer refuses one (DamagedEngineRowError), before writing.
class DamagedRowChange : public seabass::gui::PendingChange
{
public:
    DamagedRowChange(QString id, QStringList keys) : m_id(std::move(id)), m_keys(std::move(keys)) {}
    QString id() const override { return m_id; }
    QString description() const override { return m_id; }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    QStringList unitKeys() const override { return m_keys; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        throw seabass::infrastructure::engine::DamagedEngineRowError("track id=1 has a damaged quickCues blob");
    }

private:
    QString m_id;
    QStringList m_keys;
};

// One unit with the others of `keys`, and a failure if it is ever
// applied: a save it is part of goes through only when the unit rule
// skipped it.
class FailsIfAppliedChange : public seabass::gui::PendingChange
{
public:
    FailsIfAppliedChange(QString id, QStringList keys) : m_id(std::move(id)), m_keys(std::move(keys)) {}
    QString id() const override { return m_id; }
    QString description() const override { return m_id; }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    QStringList unitKeys() const override { return m_keys; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        return seabass::gui::ChangeOutcome::failure(QStringLiteral("applied, though its unit met a damaged row"));
    }

private:
    QString m_id;
    QStringList m_keys;
};

// Declares one file for the save's backup, writes it, then runs `after`
// and fails: the save goes back. `after` can leave something in the way
// of that.
class WritesThenFailsChange : public seabass::gui::PendingChange
{
public:
    WritesThenFailsChange(QString id, fs::path file, std::function<void()> after)
        : m_id(std::move(id)), m_file(std::move(file)), m_after(std::move(after))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return m_id; }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &) const override
    {
        return {{seabass::pathToUtf8(m_file), "Cue edit"}};
    }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        std::ofstream(m_file, std::ios::binary | std::ios::trunc) << "written by the save";
        if (m_after) {
            m_after();
        }
        return seabass::gui::ChangeOutcome::failure(QStringLiteral("the catalog refused"));
    }

private:
    QString m_id;
    fs::path m_file;
    std::function<void()> m_after;
};

// Writes `text` into each of `files`, backed up first, and succeeds. Not
// a playlist tree edit: beside one it is the first half of the save.
class WritesChange : public seabass::gui::PendingChange
{
public:
    WritesChange(QString id, std::vector<fs::path> files, std::string text)
        : m_id(std::move(id)), m_files(std::move(files)), m_text(std::move(text))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return m_id; }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &) const override
    {
        std::vector<seabass::gui::BackupTarget> targets;
        for (const fs::path &file : m_files) {
            targets.push_back({seabass::pathToUtf8(file), "Cue edit"});
        }
        return targets;
    }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        for (const fs::path &file : m_files) {
            std::ofstream(file, std::ios::binary | std::ios::trunc) << m_text;
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_id;
    std::vector<fs::path> m_files;
    std::string m_text;
};

// A playlist tree edit that writes its files, then runs `after` and fails:
// the second half of a save in two halves, with a way to stop its own
// roll back.
class TreeWritesThenFailsChange : public WritesChange
{
public:
    TreeWritesThenFailsChange(QString id, std::vector<fs::path> files, std::function<void()> after)
        : WritesChange(std::move(id), std::move(files), "written by the second half"), m_after(std::move(after))
    {
    }
    bool reshapesPlaylistTree() const override { return true; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &ctx) override
    {
        WritesChange::apply(ctx);
        if (m_after) {
            m_after();
        }
        return seabass::gui::ChangeOutcome::failure(QStringLiteral("the catalog refused"));
    }

private:
    std::function<void()> m_after;
};

// A change of one file, backed up first, that writes it and then fails.
class FailingChange : public seabass::gui::PendingChange
{
public:
    FailingChange(fs::path file, std::function<void()> write, bool fails = true)
        : m_file(std::move(file)), m_write(std::move(write)), m_fails(fails)
    {
    }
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
        return m_fails ? seabass::gui::ChangeOutcome::failure(QStringLiteral("refused on purpose"))
                       : seabass::gui::ChangeOutcome::success();
    }

private:
    fs::path m_file;
    std::function<void()> m_write;
    bool m_fails;
};

// Throws where the save loop does not expect it.
class ThrowingChange : public seabass::gui::PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:throw"); }
    QString description() const override { return QStringLiteral("a change that throws"); }
    QString subject() const override { throw std::runtime_error("thrown on purpose"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        return seabass::gui::ChangeOutcome::success();
    }
};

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

// Until `session` has told `finished`, a spy on its saveFinished, how its
// save went. However long that takes while it writes: a save waits for the
// disk (syncfs()), and one under load kept a save longer than the minute
// this test used to give it. One that stopped writing and told nothing, or
// writes for half an hour, fails the test here.
void waitForSave(QSignalSpy &finished, const seabass::gui::LibraryEditSession *session)
{
    const auto start = std::chrono::steady_clock::now();
    while (finished.count() == 0) {
        const bool writing = session->writing();
        if (finished.wait(1000) || finished.count() > 0) {
            return;
        }
        const bool tooLong = std::chrono::steady_clock::now() - start > std::chrono::minutes(30);
        if (!writing || tooLong) {
            std::cerr << (writing ? "the save does not end" : "the save ended, or never began, and told nothing") << std::endl;
            std::abort();
        }
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::testing::everyScratchFolderIsAStick();
    seabass::tests::assumeNothingElseRunning();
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
        assert(registry.holdingActivity().isEmpty());
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:1"))));
        assert(session->lockHeld());
        assert(registry.anyEditing());
        assert(registry.anyDirty());
        assert(!registry.anyWriting());
        assert(registry.holdingActivity() == QStringLiteral("staged"));

        registry.closeSession(QStringLiteral("lib-b"));
        assert(registry.hasSession(QStringLiteral("lib-b")));  // dirty: kept
        assert(session->refs() == 0);

        registry.discardAll();
        assert(!session->dirty());
        assert(!session->lockHeld());  // no page, no work: the cookie went
        assert(!registry.anyEditing());
        assert(registry.holdingActivity().isEmpty());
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
        assert(registry.holdingActivity() == QStringLiteral("operation"));  // a direct write stages nothing

        registry.leaveDirectWrite(QStringLiteral("lib-c"));
        assert(registry.anyWriting());  // lib-c once more, and lib-d
        registry.leaveDirectWrite(QStringLiteral("lib-c"));
        assert(registry.anyWriting());  // lib-d
        registry.leaveDirectWrite(QStringLiteral("lib-d"));
        assert(!registry.anyWriting());
        assert(registry.holdingActivity().isEmpty());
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
        // A save of staged changes is not an operation writing by itself.
        assert(registry.holdingActivity() == QStringLiteral("staged"));

        // Closing the page of a session mid-save must not drop it.
        registry.closeSession(QStringLiteral("lib-e"));
        assert(registry.hasSession(QStringLiteral("lib-e")));

        release = true;
        waitForSave(finished, busy);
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
        const auto firstRefusal = refused.takeFirst();
        assert(firstRefusal.at(2).toString() == QStringLiteral("readOnly") && "said as read-only");
        const QString withoutLabel = firstRefusal.at(1).toString();
        assert(withoutLabel.toStdString() == seabass::infrastructure::local::browsedBackupRefusal("lib-ro"));
        assert(!registry.tryEnterDirectWrite(QStringLiteral("lib-ro"), QStringLiteral("Friday set")));
        const auto secondRefusal = refused.takeFirst();
        assert(secondRefusal.at(2).toString() == QStringLiteral("readOnly") && "said as read-only");
        const QString withLabel = secondRefusal.at(1).toString();
        assert(withLabel.toStdString() == seabass::infrastructure::local::browsedBackupRefusal("Friday set"));
        // Reading one is no write (#231): a shared hold is granted, silently.
        assert(!registry.enterSharedHold(QStringLiteral("lib-ro"), QString()).has_value());
        assert(refused.isEmpty());
        registry.leaveSharedHold(QStringLiteral("lib-ro"));
        std::cout << "case 9 (a browsed backup refuses a direct write, named, and may be read) OK\n";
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

        emit media.stickReturned(QStringLiteral("lib-gone"), QStringLiteral("uuid"), QString());
        assert(working->stickPresent());
        assert(working->stickIdentityStrength() == "uuid");
        emit media.stickReturned(QStringLiteral("unknown"), QStringLiteral("uuid"), QString());  // no session: nothing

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

    // Case 10b (#232): the same stick, verified by its hardware identity
    // and back at its place, closes the "stick removed" notice by itself
    // and says so once. A weaker identity, or another place, keeps asking.
    {
        seabass::gui::MediaController media;
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        const fs::path was = scratch / "quiet-return";
        const QString id = QStringLiteral("lib-quiet");
        LibraryEditSession *session = registry.openSession(
            id, QStringLiteral("QUIET"), seabass::gui::pathToQString(was / "PIONEER"),
            seabass::gui::pathToQString(was / "Engine Library"));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:quiet"))));
        QSignalSpy quiet(&registry, &EditSessionRegistry::stickReturnedQuietly);

        // A weaker identity: the notice stays, nothing is said.
        emit media.stickRemoved(id, QStringLiteral("QUIET"));
        assert(registry.stickRemovedSession() == session);
        emit media.stickReturned(id, QStringLiteral("filesystem"), seabass::gui::pathToQString(was));
        assert(registry.stickRemovedSession() == session && "a filesystem id alone keeps asking");
        assert(quiet.count() == 0);

        // The same stick by hardware identity, at another place: keeps asking.
        emit media.stickRemoved(id, QStringLiteral("QUIET"));
        emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(scratch / "quiet-else"));
        assert(registry.stickRemovedSession() == session && "back at another place keeps asking");
        assert(quiet.count() == 0);

        // The same stick, hardware identity, same place: closes itself, says so once.
        emit media.stickRemoved(id, QStringLiteral("QUIET"));
        emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(was));
        assert(registry.stickRemovedSession() == nullptr && "the notice closes by itself");
        assert(quiet.count() == 1);
        assert(quiet.first().first().toString() == QStringLiteral("QUIET"));
        assert(quiet.first().at(1).toBool() && "the notice says the staged changes are there");
        assert(session->dirty() && "the staged changes are still there");

        // A weak identity (no hardware id at all) keeps asking too.
        emit media.stickRemoved(id, QStringLiteral("QUIET"));
        emit media.stickReturned(id, QStringLiteral("weak"), seabass::gui::pathToQString(was));
        assert(registry.stickRemovedSession() == session && "a weak identity keeps asking");
        assert(quiet.count() == 1);
        registry.acknowledgeStickReturned();

        session->discard();
        registry.closeSession(id);
        registry.setMediaController(nullptr);
        std::cout << "case 10b (the same stick back by hardware identity closes the notice by itself) OK\n";
    }

    // Case 10c (#232): a save that was cut off halfway left an interrupted
    // save to undo. The same stick back by hardware identity does not
    // close that notice by itself: "your staged changes are still there"
    // would hide the half-written save.
    {
        const fs::path stick = scratch / "quiet-return-interrupted";
        fs::remove_all(stick);
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P001";
        fs::create_directories(anlz);
        const fs::path both = anlz / "ANLZ0000.DAT";
        const fs::path blocked = anlz / "ANLZ0000.EXT";
        std::ofstream(both, std::ios::binary) << "before the click";
        std::ofstream(blocked, std::ios::binary) << "before the click";
        seabass::gui::MediaController media;
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        const QString id = QStringLiteral("lib-quiet-interrupted");
        LibraryEditSession *session =
            registry.openSession(id, QStringLiteral("QUIETI"), seabass::gui::pathToQString(stick / "PIONEER"));
        const auto block = [&] {
            fs::remove(blocked);
            fs::create_directories(blocked);
            std::ofstream(blocked / "in-the-way") << "x";
        };
        assert(session->stage(std::make_unique<WritesChange>(QStringLiteral("test:first-half"),
                                                             std::vector<fs::path>{both}, "written by the first half")));
        assert(session->stage(std::make_unique<TreeWritesThenFailsChange>(
            QStringLiteral("test:second-half"), std::vector<fs::path>{both, blocked}, block)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        assert(finished.count() == 1);
        assert(session->interruptedSave() && "precondition: the save was cut off halfway");
        assert((session->lockHeld() || session->dirty()) && "precondition: the pull flags this session");
        QSignalSpy quiet(&registry, &EditSessionRegistry::stickReturnedQuietly);

        emit media.stickRemoved(id, QStringLiteral("QUIETI"));
        assert(registry.stickRemovedSession() == session);
        emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(stick));
        assert(registry.stickRemovedSession() == session && "an interrupted save keeps the notice");
        assert(quiet.count() == 0);

        registry.acknowledgeStickReturned();
        session->discard();
        registry.closeSession(id);
        registry.setMediaController(nullptr);
        fs::remove_all(stick);
        std::cout << "case 10c (an interrupted save keeps the notice when the stick returns) OK\n";
    }

    // Case 10d (#232): a session that only holds the lock, with nothing
    // staged (its page is open after a save), closes the notice by itself
    // too, but does not claim staged changes.
    {
        const fs::path stick = scratch / "quiet-return-clean";
        fs::remove_all(stick);
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P001";
        fs::create_directories(anlz);
        const fs::path file = anlz / "ANLZ0000.DAT";
        std::ofstream(file, std::ios::binary) << "before the click";
        seabass::gui::MediaController media;
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        const QString id = QStringLiteral("lib-quiet-clean");
        LibraryEditSession *session =
            registry.openSession(id, QStringLiteral("QUIETC"), seabass::gui::pathToQString(stick / "PIONEER"));
        assert(session->stage(std::make_unique<WritesChange>(QStringLiteral("test:saved"),
                                                             std::vector<fs::path>{file}, "saved")));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        assert(finished.count() == 1);
        assert(!session->dirty() && !session->interruptedSave() && "precondition: saved cleanly");
        assert(session->lockHeld() && "precondition: the open page keeps the lock");
        QSignalSpy quiet(&registry, &EditSessionRegistry::stickReturnedQuietly);

        emit media.stickRemoved(id, QStringLiteral("QUIETC"));
        assert(registry.stickRemovedSession() == session);
        emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(stick));
        assert(registry.stickRemovedSession() == nullptr && "the notice closes by itself");
        assert(quiet.count() == 1);
        assert(!quiet.first().at(1).toBool() && "nothing staged: the notice does not claim staged changes");

        registry.closeSession(id);
        registry.setMediaController(nullptr);
        fs::remove_all(stick);
        std::cout << "case 10d (a lock held with nothing staged returns without claiming staged changes) OK\n";
    }

    // Case 10e (#232): a session that cannot say where its stick was (no
    // catalog paths, no mount point known) cannot tell the stick came
    // back at the same place, so the notice stays rather than closing
    // for a stick that turned up somewhere else.
    {
        seabass::gui::MediaController media;
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        const QString id = QStringLiteral("lib-quiet-nowhere");
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("NOWHERE"));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:nowhere"))));
        assert(session->dirty() && !session->writing() && !session->interruptedSave() && "precondition");
        QSignalSpy quiet(&registry, &EditSessionRegistry::stickReturnedQuietly);

        emit media.stickRemoved(id, QStringLiteral("NOWHERE"));
        assert(registry.stickRemovedSession() == session);
        emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(scratch / "elsewhere"));
        assert(registry.stickRemovedSession() == session && "no known place: the notice stays");
        assert(quiet.count() == 0);

        registry.acknowledgeStickReturned();
        session->discard();
        registry.closeSession(id);
        registry.setMediaController(nullptr);
        std::cout << "case 10e (a stick back with no known place keeps the notice) OK\n";
    }

    // Case 10f (#232): with no catalog paths the place is the mount point
    // the session opened at: back there, the notice closes by itself;
    // back at another place, it stays.
    {
        const fs::path stick = scratch / "quiet-mounted";
        fs::remove_all(stick);
        fs::create_directories(stick);
        const QString id = QStringLiteral("lib-quiet-mounted");
        seabass::application::DetectedStick fake;
        fake.devicePath = "/dev/seabass-test-quiet-mounted";
        fake.mountPoint = seabass::pathToUtf8(stick);
        fake.label = "MOUNTED";
        fake.mounted = true;
        fake.identity.explicitLibraryId = id.toStdString();
        seabass::infrastructure::media::setStandInSticksForTesting(
            [fake] { return std::vector<seabass::application::DetectedStick>{fake}; });
        {
            seabass::gui::MediaController media;
            media.detectNow();
            EditSessionRegistry registry(lockStoreIn(locks));
            registry.setMediaController(&media);
            LibraryEditSession *session = registry.openSession(id, QStringLiteral("MOUNTED"));
            assert(session->stickRoot().isEmpty() && "precondition: no catalog paths");
            assert(seabass::application::samePath(session->mountPoint().toStdString(), seabass::pathToUtf8(stick))
                   && "precondition: the session knows where the stick was mounted");
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:mounted"))));
            QSignalSpy quiet(&registry, &EditSessionRegistry::stickReturnedQuietly);

            emit media.stickRemoved(id, QStringLiteral("MOUNTED"));
            assert(registry.stickRemovedSession() == session);
            emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(scratch / "elsewhere"));
            assert(registry.stickRemovedSession() == session && "another place: the notice stays");
            assert(quiet.count() == 0);
            registry.acknowledgeStickReturned();

            emit media.stickRemoved(id, QStringLiteral("MOUNTED"));
            assert(registry.stickRemovedSession() == session);
            emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(stick));
            assert(registry.stickRemovedSession() == nullptr && "back where it was mounted: the notice closes");
            assert(quiet.count() == 1 && quiet.first().at(1).toBool());

            session->discard();
            registry.closeSession(id);
            registry.setMediaController(nullptr);
        }
        seabass::infrastructure::media::setStandInSticksForTesting(nullptr);
        fs::remove_all(stick);
        std::cout << "case 10f (with no catalog paths the place is where the stick was mounted) OK\n";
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

    // Case 12: where a returned stick is, against where the session's
    // catalogs are. The same root spelled with a trailing separator is
    // the same place (filename() of ".../PIONEER/" is empty, and used to
    // give the wrong root); another mount point is not, and the session
    // stays where it was rather than following it.
    {
        seabass::gui::MediaController media;
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        const fs::path was = scratch / "return-sep-a";
        const QString id = QStringLiteral("lib-sep");
        LibraryEditSession *session = registry.openSession(
            id, QStringLiteral("SEP"), seabass::gui::pathToQString(was / "PIONEER") + "/",
            seabass::gui::pathToQString(was / "Engine Library") + "/");
        assert(seabass::application::samePath(session->stickRoot().toStdString(), seabass::pathToUtf8(was)));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:sep"))));
        emit media.stickRemoved(id, QStringLiteral("SEP"));
        emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(was) + "/");
        assert(session->stickPresent() && !session->stickBackElsewhere() && "the same place, trailing separator or not");
        emit media.stickRemoved(id, QStringLiteral("SEP"));
        emit media.stickReturned(id, QStringLiteral("hardware"), seabass::gui::pathToQString(scratch / "return-sep-b"));
        assert(session->stickPresent() && session->stickBackElsewhere());
        assert(seabass::application::samePath(session->stickRoot().toStdString(), seabass::pathToUtf8(was))
               && "the session stays where it was");
        assert(session->notTheStickReason().contains(QStringLiteral("at another place")));
        registry.acknowledgeStickReturned();
        session->discard();
        registry.closeSession(id);
        registry.setMediaController(nullptr);
        std::cout << "case 12 (a stick back elsewhere is not followed; the same root with a separator is the same) OK\n";
    }

    // Case 13: stick X with changes staged is pulled, and stick Y, another
    // one with the same label, is mounted where X was. Whatever path the
    // page holds, Save writes nothing to Y and backs nothing up there: the
    // stick at the session's root is not X. Y with another filesystem id is
    // told apart outright; Y matched to X by label and size alone (a weak
    // return) may be X or not, and is refused too. A Sync Cue Points plan,
    // then a playlist edit (one page's changes per save).
    {
        const fs::path source = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library";
        // A stick's identity, in this test: a file at its root naming it.
        // On the developer's disk every folder is the same filesystem.
        const auto stickCopy = [&](const fs::path &root, const char *identity) {
            fs::remove_all(root);
            fs::create_directories(root);
            fs::copy(source / "rekordbox", root / "PIONEER", fs::copy_options::recursive);
            fs::copy(source / "engine", root / "Engine Library", fs::copy_options::recursive);
            std::ofstream(root / ".test-stick-id") << identity;
        };
        // "strong:<id>" or "weak:<id>", as the stick list would know it.
        EditSessionRegistry::setStickIdentityProbeForTesting([](const QString &stickRoot) {
            std::ifstream in(seabass::gui::pathFromQString(stickRoot) / ".test-stick-id");
            std::string identity;
            std::getline(in, identity);
            const QString text = QString::fromStdString(identity);
            return EditSessionRegistry::ProbedIdentity{text.section(QLatin1Char(':'), 1),
                                                       text.startsWith(QStringLiteral("strong:"))};
        });
        const auto snapshot = [](const fs::path &root) {
            std::map<std::string, std::pair<std::uintmax_t, fs::file_time_type>> files;
            for (const auto &entry : fs::recursive_directory_iterator(root)) {
                if (entry.is_regular_file()) {
                    files[seabass::pathToUtf8(entry.path().lexically_relative(root))] = {entry.file_size(),
                                                                                        entry.last_write_time()};
                }
            }
            return files;
        };

        const auto refusedOnY = [&](const char *what, const char *yIdentity, const char *strength,
                                    const char *expected, auto makeChange) {
            const fs::path mount = scratch / "swap-a3";
            const fs::path xAway = scratch / "swap-x-away";
            fs::remove_all(xAway);
            stickCopy(mount, "strong:X");
            seabass::gui::MediaController media;
            EditSessionRegistry registry(lockStoreIn(locks));
            registry.setMediaController(&media);
            const QString id = QStringLiteral("lib-swap");
            LibraryEditSession *session = registry.openSession(id, QStringLiteral("A3"),
                                                               seabass::gui::pathToQString(mount / "PIONEER"),
                                                               seabass::gui::pathToQString(mount / "Engine Library"));
            // Opening the session measures the stick's free space on a
            // worker thread, walking PIONEER/USBANLZ. Windows refuses to
            // rename a folder while a directory under it is open, so the
            // rename that stands in for the pull below failed while that
            // walk was still going, and the uncaught filesystem_error
            // aborted the test (issue #215). The stick is pulled once the
            // measurement is in, as it is when a page has opened. A real
            // pull does not wait; the walk then reports nothing measured.
            if (session->stickBytesCapacity() == 0) {
                QSignalSpy measured(session, &LibraryEditSession::stickSpaceChanged);
                const bool measuredInTime = measured.wait(seabass::tests::HangLimitMs);
                assert(measuredInTime && session->stickBytesCapacity() > 0);
                (void)measuredInTime;
            }
            assert(session->stage(makeChange(mount)));

            // X pulled and kept away; Y mounted where X was.
            emit media.stickRemoved(id, QStringLiteral("A3"));
            fs::rename(mount, xAway);
            stickCopy(mount, yIdentity);
            if (std::string(strength) == "weak") {
                emit media.stickReturned(id, QStringLiteral("weak"), seabass::gui::pathToQString(mount));
            }
            registry.acknowledgeStickReturned();
            const auto yBefore = snapshot(mount);
            const auto xBefore = snapshot(xAway);

            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            waitForSave(finished, session);
            assert(finished.count() == 1);
            const QVariantMap summary = finished.takeFirst().at(0).toMap();
            const QString error = summary.value("error").toString();
            if (!error.contains(QString::fromUtf8(expected))) {
                std::cerr << what << ": expected a refusal saying \"" << expected << "\", got \"" << error.toStdString()
                          << "\"\n";
                assert(false);
            }
            assert(summary.value("written").toInt() == 0);
            assert(snapshot(mount) == yBefore && "nothing written into stick Y");
            assert(snapshot(xAway) == xBefore && "nor into X");
            assert(!fs::exists(mount / "Seabass") && !fs::exists(xAway / "Seabass") && "no backup taken");
            assert(session->pendingCount() == 1 && "the change stays staged, to be discarded");
            session->discard();
            registry.closeSession(id);
            registry.setMediaController(nullptr);
            fs::remove_all(mount);
            fs::remove_all(xAway);
        };

        const auto syncPlan = [](const fs::path &root) -> std::unique_ptr<PendingChange> {
            domain::SyncPlan plan;
            plan.direction = domain::SyncPlan::Direction::ToB;
            plan.match.trackA.format = "engine";
            plan.match.trackB.format = "rekordbox";
            return std::make_unique<seabass::gui::SyncPlanChange>(seabass::gui::pathToQString(root / "PIONEER"),
                                                                  seabass::gui::pathToQString(root / "Engine Library"),
                                                                  plan, 1);
        };
        const auto playlistEdit = [](const fs::path &root) -> std::unique_ptr<PendingChange> {
            return std::make_unique<seabass::gui::CreatePlaylistChange>(
                seabass::gui::pathToQString(root / "PIONEER"), seabass::gui::pathToQString(root / "Engine Library"),
                std::string("Swapped"), QStringList{QStringLiteral("rekordbox"), QStringLiteral("engine")});
        };
        refusedOnY("a Sync Cue Points plan, Y another stick", "strong:Y", "", "another stick is there now", syncPlan);
        refusedOnY("a playlist edit, Y another stick", "strong:Y", "", "another stick is there now", playlistEdit);
        refusedOnY("a playlist edit, Y matched by label only", "weak:A3-16", "weak", "may be a different stick",
                   playlistEdit);
        std::cout << "case 13 (another stick where the session's was gets nothing written) OK\n";

        // Case 14: the same for a direct write (Clean Up's prune, Delete
        // Orphaned Files, a clone, Recordings): the page passes the id it
        // read the stick under, and another stick at the path refuses it
        // with nothing taken. The stick it read is written to.
        {
            const fs::path mount = scratch / "direct-a3";
            fs::create_directories(mount / "PIONEER");  // a stick: it holds a library (paths::isStickRoot)
            std::ofstream(mount / ".test-stick-id") << "strong:Y";
            seabass::gui::DirectWriteHold stale;
            const auto refused = stale.acquire({QStringLiteral("lib-direct")}, QStringLiteral("A3"), {},
                                               {seabass::gui::pathToQString(mount / "PIONEER")}, {QStringLiteral("X")});
            assert(refused && refused->kind == EditSessionRegistry::Refusal::Kind::NotTheStick);
            assert(refused->message.contains(QStringLiteral("another stick is there now")));
            assert(!stale.held() && "nothing taken");
            seabass::gui::DirectWriteHold current;
            assert(!current.acquire({QStringLiteral("lib-direct")}, QStringLiteral("A3"), {},
                                    {seabass::gui::pathToQString(mount / "PIONEER")}, {QStringLiteral("Y")}));
            assert(current.held());
            current.release();
            // A page that read a stick with no strong id is not refused on it.
            seabass::gui::DirectWriteHold unknown;
            assert(!unknown.acquire({QStringLiteral("lib-direct")}, QStringLiteral("A3"), {},
                                    {seabass::gui::pathToQString(mount / "PIONEER")}, {QString()}));
            unknown.release();
            fs::remove_all(mount);
            std::cout << "case 14 (a direct write meets the stick it read, or nothing) OK\n";
        }
        // Case 15: a stick known only weakly when the session recorded it
        // (the fallback's label and size) and strongly when it saves (the
        // stick list's filesystem id): two sources that do not agree on one
        // and the same stick. Not refused: identity refuses only on two
        // strong ids that differ.
        {
            const fs::path mount = scratch / "weak-then-strong";
            fs::remove_all(mount);
            fs::create_directories(mount / "PIONEER");  // a stick: it holds a library (paths::isStickRoot)
            std::ofstream(mount / ".test-stick-id") << "weak:A3-16000000000";
            EditSessionRegistry registry(lockStoreIn(locks));
            const QString id = QStringLiteral("lib-weak-strong");
            LibraryEditSession *session = registry.openSession(id, QStringLiteral("A3"),
                                                               seabass::gui::pathToQString(mount / "PIONEER"));
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:weak"))));
            std::ofstream(mount / ".test-stick-id", std::ios::trunc) << "strong:0123-4567";
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            waitForSave(finished, session);
            const QString error = finished.takeFirst().at(0).toMap().value("error").toString();
            if (!error.isEmpty()) {
                std::cerr << "a weak id then a strong one was refused: " << error.toStdString() << "\n";
                assert(false);
            }
            registry.closeSession(id);
            fs::remove_all(mount);
            std::cout << "case 15 (a weak id on either side never refuses) OK\n";
        }

        // Case 16: matched by label and size only on its return, then
        // discarded: the stick at the root verifies as this one by its
        // strong id, and the page stages again and saves.
        {
            const fs::path mount = scratch / "weak-return";
            fs::remove_all(mount);
            fs::create_directories(mount / "PIONEER");  // a stick: it holds a library (paths::isStickRoot)
            std::ofstream(mount / ".test-stick-id") << "strong:X";
            seabass::gui::MediaController media;
            EditSessionRegistry registry(lockStoreIn(locks));
            registry.setMediaController(&media);
            const QString id = QStringLiteral("lib-weak-return");
            LibraryEditSession *session = registry.openSession(id, QStringLiteral("A3"),
                                                               seabass::gui::pathToQString(mount / "PIONEER"));
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:first"))));
            emit media.stickRemoved(id, QStringLiteral("A3"));
            emit media.stickReturned(id, QStringLiteral("weak"), seabass::gui::pathToQString(mount));
            registry.acknowledgeStickReturned();
            assert(session->notTheStickReason().contains(QStringLiteral("may be a different stick")));
            session->discard();
            assert(session->notTheStickReason().isEmpty() && "verified on discard");
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:again"))));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            waitForSave(finished, session);
            const QString error = finished.takeFirst().at(0).toMap().value("error").toString();
            if (!error.isEmpty()) {
                std::cerr << "staging again after a verified return was refused: " << error.toStdString() << "\n";
                assert(false);
            }
            registry.closeSession(id);
            registry.setMediaController(nullptr);
            fs::remove_all(mount);
            std::cout << "case 16 (a discard after a verified return lets the page stage again) OK\n";
        }
        EditSessionRegistry::setStickIdentityProbeForTesting({});
    }

    // Case 17: opened folders, through the real stick list. Folder A has
    // changes staged, then folder B is opened, which takes A off the list.
    // A unlisted is unknown, not another stick: its save goes through.
    {
        const fs::path folderA = scratch / "folder-a";
        const fs::path folderB = scratch / "folder-b";
        for (const fs::path &folder : {folderA, folderB}) {
            fs::remove_all(folder);
            fs::create_directories(folder / "PIONEER" / "rekordbox");
            std::ofstream(folder / "PIONEER" / "rekordbox" / "export.pdb") << "x";
            fs::create_directories(folder / "Engine Library" / "Database2");
            std::ofstream(folder / "Engine Library" / "Database2" / "m.db") << "x";
        }
        seabass::gui::MediaController media;
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        assert(media.openFolder(seabass::gui::pathToQString(folderA)).isEmpty());
        const QString idA = registry.libraryIdForPath(seabass::gui::pathToQString(folderA / "PIONEER"));
        assert(!idA.isEmpty());
        LibraryEditSession *session = registry.openSession(idA, QStringLiteral("A"),
                                                           seabass::gui::pathToQString(folderA / "PIONEER"),
                                                           seabass::gui::pathToQString(folderA / "Engine Library"));
        assert(!registry.strongStickIdentityAt(seabass::gui::pathToQString(folderA)).isEmpty()
               && "precondition: a listed folder has a strong id");
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:folder"))));
        assert(media.openFolder(seabass::gui::pathToQString(folderB)).isEmpty());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        const QString error = finished.takeFirst().at(0).toMap().value("error").toString();
        if (!error.isEmpty()) {
            std::cerr << "folder A was refused after folder B was opened: " << error.toStdString() << "\n";
            assert(false);
        }
        registry.closeSession(idA);
        media.closeFolder(seabass::gui::pathToQString(folderB));
        registry.setMediaController(nullptr);
        std::cout << "case 17 (an opened folder no longer listed is unknown, not another stick) OK\n";
    }

    // Case 17b (#290): a session that holds no stick id of its own (the stick
    // was weak when it opened) says nothing about the stick, so the page's
    // own scan id still decides: another stick at the scanned path, with a
    // strong id that differs, is refused. Without an expected id, or with an
    // unknown one at the path, nothing is refused (fails open). On Windows
    // tst_LibraryHealthHub reached the same state by path spelling (the
    // test probe missed the backslashed session root), not by a weak stick.
    {
        const auto probed = std::make_shared<QString>(QStringLiteral("weak:w"));
        EditSessionRegistry::setStickIdentityProbeForTesting([probed](const QString &) {
            return EditSessionRegistry::ProbedIdentity{probed->section(QLatin1Char(':'), 1),
                                                       probed->startsWith(QStringLiteral("strong:"))};
        });
        const fs::path mount = scratch / "order-290";
        fs::remove_all(mount);
        fs::create_directories(mount / "PIONEER");
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-order-290");
        const QString pioneer = seabass::gui::pathToQString(mount / "PIONEER");
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("O"), pioneer);
        assert(session->notTheStickReason().isEmpty() && "precondition: the session has no verdict of its own");
        *probed = QStringLiteral("strong:B");
        assert(!registry.writeRefusalFor(id, pioneer, QStringLiteral("A")).isEmpty()
               && "a session with no verdict must not hide another stick at the scanned path");
        assert(registry.writeRefusalFor(id, pioneer, QStringLiteral("B")).isEmpty() && "the same stick");
        assert(registry.writeRefusalFor(id, pioneer, QString()).isEmpty() && "no expected id refuses nothing");
        *probed = QStringLiteral("weak:w");
        assert(registry.writeRefusalFor(id, pioneer, QStringLiteral("A")).isEmpty() && "an unknown id refuses nothing");
        registry.closeSession(id);
        fs::remove_all(mount);
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        std::cout << "case 17b (#290: a session without a verdict still checks the page's scan id) OK\n";
    }

    // Case 17c (#548): a session that learns which stick it is with the first
    // edit does so for one edit and for many at once.
    for (const bool many : {false, true}) {
        const auto probed = std::make_shared<QString>(QStringLiteral("weak:w"));
        EditSessionRegistry::setStickIdentityProbeForTesting([probed](const QString &) {
            return EditSessionRegistry::ProbedIdentity{probed->section(QLatin1Char(':'), 1),
                                                       probed->startsWith(QStringLiteral("strong:"))};
        });
        const fs::path mount = scratch / "learns-548";
        fs::remove_all(mount);
        fs::create_directories(mount / "PIONEER");
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-learns-548");
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("L"), seabass::gui::pathToQString(mount / "PIONEER"));
        *probed = QStringLiteral("strong:A");
        if (many) {
            std::vector<std::unique_ptr<seabass::gui::PendingChange>> batch;
            batch.push_back(std::make_unique<NoopChange>(QStringLiteral("test:one")));
            batch.push_back(std::make_unique<NoopChange>(QStringLiteral("test:two")));
            assert(session->stageAll(std::move(batch)));
        } else {
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:one"))));
        }
        assert(session->notTheStickReason().isEmpty());
        *probed = QStringLiteral("strong:B");
        assert(session->notTheStickReason().contains(QStringLiteral("another stick is there now")));
        session->discard();
        registry.closeSession(id);
        fs::remove_all(mount);
        EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
    std::cout << "case 17c (the first edit tells which stick it is, one or many) OK\n";

    // Case 18 (#155): a change left alone is a skip, counted in "skipped"
    // as every skip is, and counted again in "leftAlone", so the summary
    // dialog says the changed-after-the-scan reason only for the others.
    {
        using seabass::gui::ChangeOutcome;
        const fs::path folder = scratch / "left-alone";
        fs::remove_all(folder);
        fs::create_directories(folder);
        std::ofstream(folder / ".test-stick-id") << "strong:left-alone";
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-left-alone");
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("LA"),
                                                           seabass::gui::pathToQString(folder / "PIONEER"));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:written"))));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:skipped"), nullptr, ChangeOutcome::skip())));
        assert(session->stage(
            std::make_unique<NoopChange>(QStringLiteral("test:left-alone"), nullptr, ChangeOutcome::leaveAlone())));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        if (!summary.value("error").toString().isEmpty()) {
            std::cerr << "the left-alone save failed: " << summary.value("error").toString().toStdString() << "\n";
            assert(false);
        }
        std::cout << "  written " << summary.value("written").toInt() << ", skipped "
                  << summary.value("skipped").toInt() << ", left alone " << summary.value("leftAlone").toInt() << "\n";
        assert(summary.value("written").toInt() == 1 && summary.value("total").toInt() == 3);
        // The log its notes point at: the stick's own, as a URL.
        assert(summary.value("logUrl").toString().startsWith("file:")
               && summary.value("logUrl").toString().endsWith("/Seabass/seabass.log"));
        assert(summary.value("skipped").toInt() == 2 && "a left-alone change is still a skip");
        assert(summary.value("leftAlone").toInt() == 1 && "and is counted apart");
        registry.closeSession(id);
        fs::remove_all(folder);
        std::cout << "case 18 (#155: a left-alone change is counted apart from the other skips) OK\n";
    }

    // Case 18b (#410): a change that found what it was for there already
    // (a track the playlist holds) is neither written nor a skip: counted
    // apart in "alreadyDone", out of the total, so a save of only such
    // changes lands whole and says so, and the session names it.
    {
        const fs::path folder = scratch / "found-done";
        fs::remove_all(folder);
        fs::create_directories(folder);
        std::ofstream(folder / ".test-stick-id") << "strong:found-done";
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-found-done");
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("FD"),
                                                           seabass::gui::pathToQString(folder / "PIONEER"));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:written"))));
        assert(session->stage(std::make_unique<FoundDoneChange>(QStringLiteral("test:found-done"))));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        if (!summary.value("error").toString().isEmpty()) {
            std::cerr << "the found-done save failed: " << summary.value("error").toString().toStdString() << "\n";
            assert(false);
        }
        std::cout << "  written " << summary.value("written").toInt() << " of " << summary.value("total").toInt()
                  << ", skipped " << summary.value("skipped").toInt() << ", already done "
                  << summary.value("alreadyDone").toInt() << "\n";
        assert(summary.value("written").toInt() == 1 && summary.value("total").toInt() == 1);
        assert(summary.value("skipped").toInt() == 0 && "found done is no skip");
        assert(summary.value("alreadyDone").toInt() == 1 && "and is counted apart");
        assert(session->lastSkippedIds().contains(QStringLiteral("test:found-done")));
        assert(session->lastFoundDoneIds() == QStringList{QStringLiteral("test:found-done")});
        registry.closeSession(id);
        fs::remove_all(folder);
        std::cout << "case 18b (#410: a change found done is counted apart, neither written nor skipped) OK\n";
    }

    // Case 18c (#410 review): found done but with the order written on
    // the way: counted as "reordered", never as already there.
    {
        const fs::path folder = scratch / "reordered";
        fs::remove_all(folder);
        fs::create_directories(folder);
        std::ofstream(folder / ".test-stick-id") << "strong:reordered";
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-reordered");
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("RO"),
                                                           seabass::gui::pathToQString(folder / "PIONEER"));
        assert(session->stage(std::make_unique<FoundDoneChange>(QStringLiteral("test:found-done"))));
        assert(session->stage(std::make_unique<ReorderedChange>(QStringLiteral("test:reordered"))));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty());
        std::cout << "  written " << summary.value("written").toInt() << " of " << summary.value("total").toInt()
                  << ", skipped " << summary.value("skipped").toInt() << ", already done "
                  << summary.value("alreadyDone").toInt() << ", reordered " << summary.value("reordered").toInt()
                  << std::endl;
        assert(summary.value("written").toInt() == 0 && summary.value("total").toInt() == 0);
        assert(summary.value("skipped").toInt() == 0);
        assert(summary.value("alreadyDone").toInt() == 1 && "only the one merely there already");
        assert(summary.value("reordered").toInt() == 1 && "the reordered one apart");
        assert(session->lastFoundDoneIds() == QStringList{QStringLiteral("test:found-done")});
        assert(session->lastReorderedIds() == QStringList{QStringLiteral("test:reordered")});
        registry.closeSession(id);
        fs::remove_all(folder);
        std::cout << "case 18c (#410 review: found done with the order written is counted as reordered) OK\n";
    }

    // Case 19: a change that meets a damaged Engine row is skipped, and so
    // is the change of its unit after it (one that fails the save if it is
    // ever applied). Both are skips, counted in "skipped", and counted
    // again in "damagedRow", never in "leftAlone": the summary says the
    // damaged row of them, not that the stick changed after the scan or
    // that Sync was unsure.
    {
        const fs::path folder = scratch / "damaged-row";
        fs::remove_all(folder);
        fs::create_directories(folder);
        std::ofstream(folder / ".test-stick-id") << "strong:damaged-row";
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-damaged-row");
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("DR"),
                                                           seabass::gui::pathToQString(folder / "PIONEER"));
        const QStringList unit{QStringLiteral("unit:damaged")};
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:written"))));
        assert(session->stage(std::make_unique<DamagedRowChange>(QStringLiteral("test:damaged"), unit)));
        // Fails the save if applied: skipped only by the unit rule, never
        // by meeting a damaged row of its own.
        assert(session->stage(std::make_unique<FailsIfAppliedChange>(QStringLiteral("test:same-unit"), unit)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        if (!summary.value("error").toString().isEmpty()) {
            std::cerr << "the damaged-row save failed: " << summary.value("error").toString().toStdString() << "\n";
            assert(false);
        }
        std::cout << "  written " << summary.value("written").toInt() << ", skipped "
                  << summary.value("skipped").toInt() << ", left alone " << summary.value("leftAlone").toInt()
                  << ", damaged row " << summary.value("damagedRow").toInt() << "\n";
        assert(summary.value("written").toInt() == 1 && summary.value("total").toInt() == 3);
        assert(summary.value("skipped").toInt() == 2 && "a damaged-row skip is still a skip");
        assert(summary.value("damagedRow").toInt() == 2 && "both, the change that met the row and its unit");
        assert(summary.value("leftAlone").toInt() == 0 && "Sync was not unsure about them");
        registry.closeSession(id);
        fs::remove_all(folder);
        std::cout << "case 19 (a damaged-row skip is counted apart from the other skips) OK\n";
    }

    // Case 20 (#170): a direct write's hold keeps every other write of the
    // same library out of this process. Every DirectWriteHold::acquire
    // takes the hold exclusive: an exclusive request is refused while
    // anyone has the id, any request is refused while an exclusive holder
    // has it, and a Save is refused while a direct write holds the
    // library. Each refusal says so, and once the hold is left the writes
    // go through again. Written against the registry's plain enterDirectWrite
    // and DirectWriteHold::acquire only, so it fails before the fix.
    {
        const fs::path stick = scratch / "stick-exclusive";
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        // The singleton: DirectWriteHold::acquire enters it, not a local
        // registry, so the holds and the session must share this one.
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const QString id = QStringLiteral("lib-exclusive");
        QSignalSpy refusedSpy(registry, &EditSessionRegistry::directWriteRefused);

        // A plain (non-exclusive) hold refuses an exclusive request beside
        // it, which is what DirectWriteHold::acquire makes.
        assert(!registry->enterDirectWrite(id, QStringLiteral("EX")).has_value());
        seabass::gui::DirectWriteHold exclBesidePlain;
        const auto refused1 = exclBesidePlain.acquire({id}, QStringLiteral("EX"));
        assert(refused1.has_value() && !refused1->message.isEmpty() && "refused, with the sentence");
        assert(refused1->message.contains(QStringLiteral("writing to")));
        assert(!exclBesidePlain.held() && "nothing taken");
        assert(refusedSpy.count() == 1 && "the refusal was said");
        assert(refusedSpy.first().at(2).toString() == QStringLiteral("held") && "said as held");
        assert(registry->anyWriting());  // still just the one hold
        registry->leaveDirectWrite(id);
        assert(!registry->anyWriting());

        // An exclusive hold refuses any further request, and the
        // registry's own enterDirectWrite too.
        seabass::gui::DirectWriteHold first;
        assert(!first.acquire({id}, QStringLiteral("EX")).has_value());
        assert(first.held());
        seabass::gui::DirectWriteHold second;
        const auto refused2 = second.acquire({id}, QStringLiteral("EX"));
        assert(refused2.has_value() && refused2->message.contains(QStringLiteral("writing to")));
        assert(!second.held() && "nothing taken");
        assert(registry->enterDirectWrite(id, QStringLiteral("EX")).has_value());
        assert(refusedSpy.count() == 3);

        // A Save of the library is refused while the direct write holds
        // it, with the sentence, and writes nothing.
        LibraryEditSession *session = registry->openSession(id, QStringLiteral("EX"),
                                                            seabass::gui::pathToQString(stick / "PIONEER"));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:exclusive"))));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(finished.count() == 1 && "refused at once, like the other save refusals");
        QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("written").toInt() == 0);
        assert(summary.value("error").toString().contains(QStringLiteral("Another Seabass task is writing to")));
        assert(!session->writing());
        assert(session->pendingCount() == 1 && "the change stays staged, to be saved later");

        // Once the hold is left, the save goes through.
        first.release();
        assert(!registry->anyWriting());
        session->save();
        waitForSave(finished, session);
        assert(finished.count() == 1);
        summary = finished.takeFirst().at(0).toMap();
        if (!summary.value("error").toString().isEmpty()) {
            std::cerr << "the save after the hold was left reported: " << summary.value("error").toString().toStdString()
                      << "\n";
            assert(false);
        }
        assert(summary.value("written").toInt() == 1);
        registry->closeSession(id);
        fs::remove_all(stick);
        std::cout << "case 20 (#170: an exclusive direct-write hold keeps other writes and Save out) OK\n";
    }

    // Case 21 (#170): the other direction: a save in progress counts as
    // anyone having the library, so an exclusive direct write is refused
    // while the library's own save is writing, with the sentence, and is
    // granted once the save has finished.
    {
        const fs::path stick = scratch / "stick-save-writing";
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        // The singleton, as in case 20: DirectWriteHold::acquire enters it.
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const QString id = QStringLiteral("lib-save-writing");
        QSignalSpy refusedSpy(registry, &EditSessionRegistry::directWriteRefused);

        LibraryEditSession *session = registry->openSession(id, QStringLiteral("SW"),
                                                            seabass::gui::pathToQString(stick / "PIONEER"));
        std::atomic<bool> release{false};
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:save-writing"), &release)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(session->writing() && "the save is really running");

        seabass::gui::DirectWriteHold hold;
        using Kind = seabass::gui::DirectWriteHold::Kind;
        // A listen pass or a backup (ExclusiveOfWrites) as much as a restore.
        for (const Kind kind : {Kind::Exclusive, Kind::ExclusiveOfWrites}) {
            const auto refused = hold.acquire({id}, QStringLiteral("SW"), {}, {}, {}, kind);
            assert(refused.has_value() && refused->kind == EditSessionRegistry::Refusal::Kind::HeldInProcess
                   && "refused while the save writes");
            assert(refused->message.contains(QStringLiteral("Another Seabass task is writing to"))
                   && "with the sentence");
            assert(!hold.held() && "nothing taken");
            assert(refusedSpy.count() == 1 && "the refusal was said");
            assert(refusedSpy.takeFirst().at(2).toString() == QStringLiteral("held") && "said as held");
        }

        release = true;
        waitForSave(finished, session);
        assert(!session->writing() && "the save has finished");

        // Once the save has finished, the exclusive hold is granted.
        assert(!hold.acquire({id}, QStringLiteral("SW")).has_value());
        assert(hold.held());
        hold.release();
        registry->closeSession(id);
        fs::remove_all(stick);
        std::cout << "case 21 (#170: a save in progress keeps an exclusive direct write out) OK\n";
    }

    // Case 22 (#231): a shared hold is a read. It nests with other readers,
    // keeps an exclusive direct write out (saying why), is refused
    // without a dialog while an exclusive one has the library, and is no
    // write: not counted, and a save runs beside it. Its cookie stays while
    // it is held, though the library's session lets go of its own lock, and
    // goes with the last reader; a write hold keeps its cookie the same way.
    {
        using Hold = seabass::gui::DirectWriteHold;
        const fs::path stick = scratch / "stick-shared";
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const QString id = QStringLiteral("lib-shared");
        QSignalSpy refusedSpy(registry, &EditSessionRegistry::directWriteRefused);
        EditSessionRegistry other(
            std::make_unique<FileLibraryEditLockStore>(FileLibraryEditLockStore::defaultDirectory()));
        const auto cookieThere = [&] { return other.isLockedByOther(id); };

        Hold reader;
        assert(!reader.acquire({id}, QStringLiteral("SH"), {}, {}, {}, Hold::Kind::Shared).has_value());
        assert(!registry->anyWriting() && registry->writesRunning() == 0 && !registry->anyEditing());
        assert(registry->holdingActivity().isEmpty());
        assert(cookieThere() && "another instance keeps off too");
        Hold second;
        assert(!second.acquire({id}, QStringLiteral("SH"), {}, {}, {}, Hold::Kind::Shared).has_value());

        LibraryEditSession *session = registry->openSession(id, QStringLiteral("SH"),
                                                            seabass::gui::pathToQString(stick / "PIONEER"));
        // The caller's name for the stick gives way to the known one.
        Hold writer;
        const auto refused = writer.acquire({id}, QStringLiteral("NEW NAME"));
        assert(refused.has_value() && refused->kind == EditSessionRegistry::Refusal::Kind::HeldInProcess);
        assert(refused->message
               == QStringLiteral("A recording from SH is being saved as FLAC right now. Nothing was written."));
        assert(!writer.held() && refusedSpy.count() == 1);
        refusedSpy.clear();

        // A write that minds no reader is let in, and lets one in.
        assert(!writer.acquire({id}, QStringLiteral("SH"), {}, {}, {}, Hold::Kind::ExclusiveOfWrites).has_value());
        assert(registry->writesRunning() == 1);
        Hold third;
        assert(!third.acquire({id}, QStringLiteral("SH"), {}, {}, {}, Hold::Kind::Shared).has_value());
        third.release();
        Hold otherWriter;
        assert(otherWriter.acquire({id}, QStringLiteral("SH"), {}, {}, {}, Hold::Kind::ExclusiveOfWrites).has_value());
        refusedSpy.clear();
        writer.release();
        assert(registry->writesRunning() == 0 && cookieThere() && "the readers still need the cookie");

        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:shared"))));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1
               && "a save runs beside a reader");

        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:shared-again"))));
        session->discard();
        registry->closeSession(id);
        assert(!registry->hasSession(id) && "the session let go of its lock and went");
        assert(cookieThere() && "the cookie stays: the readers still hold the library");
        const std::unique_ptr<Hold> handedOver = reader.handOver();
        second.release();
        assert(cookieThere());
        handedOver->release();
        assert(!cookieThere() && "and goes with the last reader");

        Hold exclusive;
        assert(!exclusive.acquire({id}, QStringLiteral("SH")).has_value());
        const auto refusedRead = reader.acquire({id}, QStringLiteral("SH"), {}, {}, {}, Hold::Kind::Shared);
        assert(refusedRead.has_value() && refusedRead->kind == EditSessionRegistry::Refusal::Kind::HeldInProcess);
        assert(refusedRead->message == QStringLiteral("Another Seabass task is writing to SH right now."));
        assert(refusedSpy.isEmpty() && "a refused reader says it itself");
        session = registry->openSession(id, QStringLiteral("SH"), seabass::gui::pathToQString(stick / "PIONEER"));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:beside-a-write"))));
        session->discard();
        registry->closeSession(id);
        assert(!registry->hasSession(id));
        assert(cookieThere() && "the cookie stays: the write hold still needs it");
        exclusive.release();
        assert(!cookieThere() && "and goes with it");
        fs::remove_all(stick);
        std::cout << "case 22 (#231: a shared hold reads: no write, keeps its cookie, keeps exclusive ones out) OK\n";
    }

    // Case 23 (#278): a save that failed after its backup was made. When
    // the stick could not be put back either, the stick's note of the save
    // stays, so a session opened later (the next start of Seabass) still
    // offers Undo Last Save. When it went back whole, the stick is as it
    // was: its backups are discarded and the note goes with them.
    {
        const auto failedSave = [&](const char *name, bool blockTheRollback) {
            const fs::path stick = scratch / name;
            fs::remove_all(stick);
            const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P001" / "ANLZ0000.EXT";
            fs::create_directories(anlz.parent_path());
            std::ofstream(anlz, std::ios::binary) << "before the save";
            const std::string backupDir =
                seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick));
            EditSessionRegistry registry(lockStoreIn(locks));
            const QString id = QString::fromLatin1(name);
            LibraryEditSession *session =
                registry.openSession(id, QStringLiteral("NB"), seabass::gui::pathToQString(stick / "PIONEER"));
            // A non-empty folder where the file was: no rollback can put
            // the file back over it, root or not.
            const auto block = [&] {
                fs::remove(anlz);
                fs::create_directories(anlz);
                std::ofstream(anlz / "in-the-way") << "x";
            };
            assert(session->stage(std::make_unique<WritesThenFailsChange>(
                QStringLiteral("test:fails"), anlz, blockTheRollback ? std::function<void()>(block) : nullptr)));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            waitForSave(finished, session);
            assert(finished.count() == 1);
            const QVariantMap summary = finished.takeFirst().at(0).toMap();
            assert(!summary.value("error").toString().isEmpty() && "the save failed");
            assert(session->canUndo() == blockTheRollback
                   && "only a save that could not go back keeps a backup to offer in this run");
            const bool noted = !seabass::infrastructure::backup::interruptedSaveRecords(backupDir).empty();
            const bool interrupted = session->interruptedSave();
            session->discard();
            registry.closeSession(id);
            assert(!registry.hasSession(id));

            LibraryEditSession *later =
                registry.openSession(id, QStringLiteral("NB"), seabass::gui::pathToQString(stick / "PIONEER"));
            const bool offeredLater = later->canUndo();
            const bool interruptedLater = later->interruptedSave();
            registry.closeSession(id);
            std::error_code ec;
            fs::remove_all(stick, ec);
            struct Seen
            {
                bool noted, interrupted, offeredLater, interruptedLater;
            };
            return Seen{noted, interrupted, offeredLater, interruptedLater};
        };

        const auto stuck = failedSave("stick-278-stuck", true);
        if (!stuck.noted) {
            std::cerr << "case 23: the note of a save that could not go back was removed\n";
        }
        assert(stuck.noted && "the note of a save that could not go back stays on the stick");
        assert(stuck.interrupted && "and the page can say the save did not finish");
        assert(stuck.offeredLater && "so a session opened later still offers Undo Last Save");
        assert(stuck.interruptedLater);

        const auto back = failedSave("stick-278-back", false);
        assert(!back.noted && "a save that went back whole is not an interrupted one");
        assert(!back.interrupted);
        assert(!back.offeredLater && !back.interruptedLater);
        std::cout << "case 23 (#278: a save that could not go back is still offered for undo later) OK\n";
    }

    // Case 24: a save started in the background (an import copying its
    // tracks while the user carries on). writingPassively holds for the
    // whole save and turns false with writing; meanwhile a stage() is
    // refused with a reason, the stick is not ejected, and closing the
    // window has something to say. writing turns false only once every
    // file the save wrote is closed. A plain save() is not passive.
    {
        const fs::path stick = scratch / "stick-passive";
        fs::remove_all(stick);
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P002";
        fs::create_directories(anlz);
        seabass::gui::MediaController media;
        seabass::application::DetectedStick fake;
        fake.devicePath = "/dev/seabass-test-none";
        fake.mountPoint = seabass::pathToUtf8(stick);
        fake.label = "PASSIVE";
        fake.mounted = true;
        media.sticksModel()->setSticks({fake});
        const QString device = QStringLiteral("/dev/seabass-test-none");
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        const QString id = QStringLiteral("lib-passive");
        LibraryEditSession *session =
            registry.openSession(id, QStringLiteral("PASSIVE"), seabass::gui::pathToQString(stick / "PIONEER"));
        assert(session->stickName() == "USB Stick PASSIVE");
        assert(registry.passiveWriteCloseText().isEmpty() && "nothing copies yet");
        assert(media.ejectRefusalFor(device).isEmpty() && "nothing writes yet");

        seabass::infrastructure::setDeferredCloseDelayForTesting(300);
        std::atomic<bool> release{false};
        assert(session->stage(std::make_unique<DurableWriteChange>(QStringLiteral("test:passive"), anlz, &release)));
        bool passiveWhileWriting = true;
        bool closesPendingAtEnd = false;
        bool wasWriting = false;
        QObject::connect(session, &LibraryEditSession::stateChanged, [&] {
            if (session->writing()) {
                passiveWhileWriting = passiveWhileWriting && session->writingPassively();
            } else if (wasWriting) {
                closesPendingAtEnd = seabass::infrastructure::deferredClosesPending() != 0;
                passiveWhileWriting = passiveWhileWriting && !session->writingPassively();
            }
            wasWriting = session->writing();
        });
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        QSignalSpy refused(session, &LibraryEditSession::writeRefused);
        session->saveInBackground();
        if (!session->writingPassively()) {
            std::cerr << "case 24: saveInBackground() did not write passively\n";
        }
        assert(session->writing() && session->writingPassively());

        const QString closeText = registry.passiveWriteCloseText();
        assert(closeText
               == "Seabass is copying tracks to USB Stick PASSIVE. The window stays open until the copy is done. "
                  "Close it then, or cancel the copy first.");

        const QString refusal = "Not changed: Seabass is copying tracks to USB Stick PASSIVE and writes one change "
                                "at a time. Try again when the copy is done, or cancel the copy.";
        assert(!session->stage(std::make_unique<NoopChange>(QStringLiteral("test:late"))));
        assert(refused.count() == 1 && refused.at(0).at(0).toString() == refusal);
        std::vector<std::unique_ptr<PendingChange>> batch;
        batch.push_back(std::make_unique<NoopChange>(QStringLiteral("test:late-batch")));
        assert(!session->stageAll(std::move(batch)));
        assert(refused.count() == 2 && refused.at(1).at(0).toString() == refusal);

        const QString ejectText = "USB Stick PASSIVE is not ejected: Seabass is copying tracks to it. Eject it when "
                                  "the copy is done, or cancel the copy first.";
        assert(media.ejectRefusalFor(device) == ejectText);
        media.unmountStick(device);
        assert(media.errorMessage() == ejectText && "the eject is refused with a reason");
        assert(!media.busy() && "and nothing is unmounted");
        // An eject the user asked for before pressing Save is a different
        // thing: it waits for the stick's lock and runs once the copy is
        // done. That is how a foreground save has always behaved, not a
        // regression of the background copy.

        release = true;
        waitForSave(finished, session);
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty());
        assert(summary.value("passive").toBool() && "the summary says the save ran in the background");
        assert(passiveWhileWriting && "writingPassively held exactly as long as writing");
        assert(!closesPendingAtEnd && "writing turned false only after every close");
        assert(!session->writingPassively());
        assert(registry.passiveWriteCloseText().isEmpty());
        assert(media.ejectRefusalFor(device).isEmpty() && "the stick may go once the copy is done");
        seabass::infrastructure::setDeferredCloseDelayForTesting(0);

        // A plain save writes in the foreground: not passive, and an eject
        // meanwhile is refused in the words of a save.
        std::atomic<bool> releasePlain{false};
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:plain"), &releasePlain)));
        session->save();
        assert(session->writing() && !session->writingPassively());
        // Asked for a background save meanwhile (Ctrl+S on the import
        // page): the running save stays what it was.
        session->saveInBackground();
        if (session->writingPassively()) {
            std::cerr << "case 24: saveInBackground() during a plain save marked it passive\n";
        }
        assert(session->writing() && !session->writingPassively());
        assert(registry.passiveWriteCloseText().isEmpty());
        assert(media.ejectRefusalFor(device)
               == "USB Stick PASSIVE is not ejected: Seabass is saving changes to it. Eject it when the save is done, "
                  "or cancel the save first.");
        releasePlain = true;
        waitForSave(finished, session);
        assert(finished.count() == 1);
        assert(!finished.takeFirst().at(0).toMap().value("passive").toBool());

        registry.closeSession(id);
        registry.setMediaController(nullptr);
        assert(media.ejectRefusalFor(device).isEmpty() && "a registry let go of asks nothing any more");
        std::cout << "case 24 (a background save: passive throughout, refusals, no eject, closes drained) OK\n";
    }

    // Case 24b (#387): a background save the page tags "dedup" (Clean Up
    // Duplicates). The window's close text and the eject and stage refusals
    // name it; the save goes on when its page is gone (the session is let go
    // of while it writes); its summary carries the tag for the window to
    // report; the stick is found again by its library id; and a later
    // untagged background save carries none.
    {
        const fs::path stick = scratch / "stick-dedup";
        fs::remove_all(stick);
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P003";
        fs::create_directories(anlz);
        seabass::gui::MediaController media;
        seabass::application::DetectedStick fake;
        fake.devicePath = "/dev/seabass-test-none2";
        fake.mountPoint = seabass::pathToUtf8(stick);
        fake.label = "DEDUP";
        fake.identity.hardwareSerial = "DEDUPSERIAL1";
        fake.identity.label = "DEDUP";
        fake.mounted = true;
        fake.rekordboxPath = seabass::pathToUtf8(stick);
        media.sticksModel()->setSticks({fake});
        EditSessionRegistry registry(lockStoreIn(locks));
        registry.setMediaController(&media);
        const QString id = QStringLiteral("lib-dedup");
        LibraryEditSession *session =
            registry.openSession(id, QStringLiteral("DEDUP"), seabass::gui::pathToQString(stick / "PIONEER"));
        assert(registry.mountedStickFor(QStringLiteral("no-such-id")).isEmpty() && "an id nobody has finds nothing");
        {
            const QString realId = registry.libraryIdForPath(seabass::gui::pathToQString(stick));
            assert(!realId.isEmpty());
            const QString strong = registry.strongStickIdentityAt(seabass::gui::pathToQString(stick));
            assert(!strong.isEmpty() && "a stick with a hardware serial has a strong id");
            const QVariantMap found = registry.mountedStickFor(realId, strong);
            assert(found.value("stickLabel").toString() == "DEDUP" && "found by its id, not by a path");
            assert(found.value("rekordboxPath").toString() == seabass::gui::pathToQString(stick));
            // A look-alike in its place: the same label and size (so the same library id)
            // but another stick. It is not the one that was saved.
            seabass::application::DetectedStick lookAlike = fake;
            lookAlike.devicePath = "/dev/seabass-test-none3";
            lookAlike.identity.hardwareSerial = "OTHERSERIAL2";
            media.sticksModel()->setSticks({lookAlike});
            assert(!registry.mountedStickFor(realId).isEmpty() && "by the id alone the look-alike is found");
            assert(registry.mountedStickFor(realId, strong).isEmpty() && "by the strong id taken at the save it is not");
            media.sticksModel()->setSticks({fake});
        }
        std::atomic<bool> release{false};
        assert(session->stage(std::make_unique<DurableWriteChange>(QStringLiteral("test:dedup"), anlz, &release)));
        session->setBackgroundTag(QStringLiteral("dedup"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->saveInBackground();
        session->setBackgroundTag({});  // the page is gone: what it said at the start is what counts
        assert(session->writing() && session->writingPassively());
        assert(registry.backgroundSaves().size() == 1 && registry.backgroundSaves().at(0).value<QObject *>() == session
               && "the window's bar lists it");
        assert(registry.passiveWriteCloseText()
               == "Seabass is cleaning up duplicates on USB Stick DEDUP. The window stays open until it is done. "
                  "Close it then, or press Cancel on the bar at the bottom of the window first.");
        assert(registry.ejectRefusal(seabass::gui::pathToQString(stick)).contains("Cancel on the bar"));
        {
            // A direct writer (a backup restore, a clone) beside it is refused, in words that name the clean-up.
            QSignalSpy refusedWriter(&registry, &EditSessionRegistry::directWriteRefused);
            const auto refusal = registry.enterDirectWrite(id, QStringLiteral("DEDUP"),
                                                           EditSessionRegistry::HoldKind::Exclusive, true);
            assert(refusal.has_value() && refusedWriter.count() == 1);
            assert(refusedWriter.at(0).at(1).toString().contains("cleaning up duplicates")
                   && refusedWriter.at(0).at(1).toString().contains("Cancel on the bar"));
        }
        QSignalSpy refused(session, &LibraryEditSession::writeRefused);
        assert(!session->stage(std::make_unique<NoopChange>(QStringLiteral("test:second"))));
        assert(refused.count() == 1 && refused.at(0).at(0).toString().contains("does one clean-up at a time")
               && "a second one is refused with a message");
        registry.closeSession(id);  // the page leaves while it writes
        assert(registry.hasSession(id) && session->writing() && "the save does not end with its page");
        release = true;
        waitForSave(finished, session);
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty());
        assert(summary.value("backgroundTag").toString() == "dedup" && "the summary says what was saved");
        assert(registry.passiveWriteCloseText().isEmpty());
        assert(registry.backgroundSaves().isEmpty() && "nothing left for the bar");

        std::atomic<bool> releaseAgain{false};
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:untagged"), &releaseAgain)));
        session->saveInBackground();
        releaseAgain = true;
        waitForSave(finished, session);
        assert(finished.count() == 1);
        assert(finished.takeFirst().at(0).toMap().value("backgroundTag").toString().isEmpty()
               && "a background save nobody tagged carries none");
        // Cancel on the bar stops after the group being written: the first lands, the others stay pending.
        {
            std::atomic<bool> releaseFirst{false};
            std::atomic<bool> firstStarted{false};
            assert(session->stage(
                std::make_unique<StartedChange>(QStringLiteral("test:cancel-1"), &releaseFirst, &firstStarted)));
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:cancel-2"))));
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:cancel-3"))));
            session->setBackgroundTag(QStringLiteral("dedup"));
            session->saveInBackground();
            assert(session->writing() && session->writingPassively());
            assert(seabass::tests::waitUntil([&] { return firstStarted.load(); }) && "the first group is being written");
            session->cancelWrite();  // what the bar's Cancel calls
            assert(session->cancelRequested());
            releaseFirst = true;
            waitForSave(finished, session);
            assert(finished.count() == 1);
            const QVariantMap stopped = finished.takeFirst().at(0).toMap();
            assert(stopped.value("cancelled").toBool() && "the save says it was stopped");
            assert(stopped.value("written").toInt() == 1 && "after the group being written");
            assert(session->pendingCount() == 0 && "the groups it did not reach are not left staged unseen");
            assert(stopped.value("notes").toString().contains("2 groups were not cleaned up. Run Clean Up Duplicates again")
                   && "and the summary says so");
            session->setBackgroundTag({});
        }
        registry.setMediaController(nullptr);
        std::cout << "case 24b (a tagged background save: named in the close and refusals, outlives its page) OK\n";
    }

    // Case 25: a background save meets a change staged without the user
    // (a prepare that finished, a setting reconciled): refused, and no
    // writeRefused, so no page opens a dialog nobody asked for. Then the
    // stick is pulled while the save writes: the save ends in a summary
    // with its error (the page shows the dialog, not "Imported N"), still
    // marked passive, and writingPassively is false again.
    {
        const fs::path stick = scratch / "stick-passive-pulled";
        fs::remove_all(stick);
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P003";
        fs::create_directories(anlz);
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-passive-pulled");
        LibraryEditSession *session =
            registry.openSession(id, QStringLiteral("PULLED"), seabass::gui::pathToQString(stick / "PIONEER"));
        std::atomic<bool> release{false};
        assert(session->stage(std::make_unique<DurableWriteChange>(QStringLiteral("test:pulled"), anlz, &release)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        QSignalSpy refused(session, &LibraryEditSession::writeRefused);
        session->saveInBackground();
        assert(session->writing() && session->writingPassively());

        assert(!session->stage(std::make_unique<NoopChange>(QStringLiteral("test:quiet")), false));
        std::vector<std::unique_ptr<PendingChange>> batch;
        batch.push_back(std::make_unique<NoopChange>(QStringLiteral("test:quiet-batch")));
        assert(!session->stageAll(std::move(batch), false));
        if (refused.count() != 0) {
            std::cerr << "case 25: a quiet stage emitted writeRefused " << refused.count() << " time(s)\n";
        }
        assert(refused.count() == 0 && "a stage nobody asked for is refused quietly");
        assert(!session->hasChange(QStringLiteral("test:quiet")) && !session->hasChange(QStringLiteral("test:quiet-batch")));

        fs::remove_all(stick / "PIONEER" / "USBANLZ");
        registry.onStickRemoved(id, QStringLiteral("PULLED"));
        release = true;
        waitForSave(finished, session);
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        std::cerr << "case 25: pulled: " << summary.value("error").toString().toStdString() << "\n";
        assert(!summary.value("error").toString().isEmpty() && "a pulled stick is a failed save, said in the dialog");
        assert(summary.value("written").toInt() != summary.value("total").toInt() || summary.value("total").toInt() == 0);
        assert(summary.value("passive").toBool() && "still the background copy's summary");
        if (session->writingPassively()) {
            std::cerr << "case 25: writingPassively stayed set after the save ended\n";
        }
        assert(!session->writing() && !session->writingPassively());
        registry.closeSession(id);
        std::cout << "case 25 (a quiet stage during a background save says nothing; a stick pulled mid copy ends in "
                     "the summary, passive cleared) OK\n";
    }

    // Case 26: an eject asked for while the queue mounts another stick
    // waits its turn. A background save that starts on its stick meanwhile
    // is still guarded when the turn comes: the eject is refused with the
    // reason, and nothing is unmounted.
    {
        const fs::path stick = scratch / "stick-queued-eject";
        const fs::path otherStick = scratch / "stick-queued-other";
        fs::remove_all(stick);
        fs::remove_all(otherStick);
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P004";
        fs::create_directories(anlz);
        fs::create_directories(otherStick);
        seabass::application::DetectedStick fake;
        fake.devicePath = "/dev/seabass-test-queued";
        fake.mountPoint = seabass::pathToUtf8(stick);
        fake.label = "QUEUED";
        fake.mounted = true;
        seabass::application::DetectedStick other;
        other.devicePath = "/dev/seabass-test-other";
        other.mountPoint = seabass::pathToUtf8(otherStick);
        other.label = "OTHER";
        other.mounted = true;
        seabass::infrastructure::media::setStandInSticksForTesting(
            [fake, other] { return std::vector<seabass::application::DetectedStick>{fake, other}; });
        auto releaseMount = std::make_shared<std::atomic<bool>>(false);
        auto mountsRun = std::make_shared<std::atomic<int>>(0);
        auto unmountsRun = std::make_shared<std::atomic<int>>(0);
        seabass::gui::MediaController::setMediaTaskForTesting(
            [releaseMount, mountsRun, unmountsRun](bool mount, const QString &) {
                seabass::gui::MediaTaskResult result;
                if (mount) {
                    ++*mountsRun;
                    while (!releaseMount->load()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                } else {
                    ++*unmountsRun;
                }
                result.success = true;
                return result;
            });
        {
            seabass::gui::MediaController media;
            media.detectNow();
            EditSessionRegistry registry(lockStoreIn(locks));
            registry.setMediaController(&media);
            const QString id = QStringLiteral("lib-queued-eject");
            LibraryEditSession *session =
                registry.openSession(id, QStringLiteral("QUEUED"), seabass::gui::pathToQString(stick / "PIONEER"));
            const QString device = QStringLiteral("/dev/seabass-test-queued");

            media.mountStick(QStringLiteral("/dev/seabass-test-other"));
            assert(media.busy() && "the other stick's mount holds the queue");
            media.unmountStick(device);
            assert(media.errorMessage().isEmpty() && "nothing writes yet: the eject waits its turn");

            std::atomic<bool> release{false};
            assert(session->stage(std::make_unique<DurableWriteChange>(QStringLiteral("test:queued"), anlz, &release)));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->saveInBackground();
            assert(session->writing() && session->writingPassively());

            releaseMount->store(true);
            assert(seabass::tests::waitUntil([&] {
                       return !media.busy() && (unmountsRun->load() != 0 || !media.errorMessage().isEmpty());
                   })
                   && "the eject is answered once the mount is done");
            const QString ejectText = "USB Stick QUEUED is not ejected: Seabass is copying tracks to it. Eject it "
                                      "when the copy is done, or cancel the copy first.";
            if (unmountsRun->load() != 0 || media.errorMessage() != ejectText) {
                std::cerr << "case 26: unmounts run " << unmountsRun->load() << ", said: "
                          << media.errorMessage().toStdString() << "\n";
            }
            assert(mountsRun->load() >= 1);
            assert(unmountsRun->load() == 0 && "the eject did not run while the copy writes");
            assert(media.errorMessage() == ejectText && "and it is refused with the reason");

            release = true;
            waitForSave(finished, session);
            assert(finished.count() == 1);
            registry.closeSession(id);
            registry.setMediaController(nullptr);
        }
        seabass::gui::MediaController::setMediaTaskForTesting(nullptr);
        seabass::infrastructure::media::setStandInSticksForTesting(nullptr);
        std::cout << "case 26 (an eject queued behind another stick's mount is asked again when its turn comes: "
                     "refused while a background save writes) OK\n";
    }

    // Case 26b: an eject stops the prefetches on its stick itself (#371)
    // and unmounts once they let go; none starts meanwhile. A failed
    // eject has them run again; after one that worked they wait for the
    // stick. One that hangs does not keep the eject from being tried, nor
    // does the stick pulled while the eject waits: the row, and a quit,
    // would wait for that eject for good.
    for (const std::string how : {"works", "fails", "hangs", "pulled"}) {
        const fs::path stick = scratch / "stick-eject-prefetch";
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        seabass::application::DetectedStick fake;
        fake.devicePath = "/dev/seabass-test-prefetched";
        fake.mountPoint = seabass::pathToUtf8(stick);
        fake.label = "PREFETCHED";
        fake.mounted = true;
        seabass::infrastructure::media::setStandInSticksForTesting(
            [fake] { return std::vector<seabass::application::DetectedStick>{fake}; });
        auto &prefetches = seabass::application::PrefetchRegistry::instance();
        const std::string catalog = seabass::pathToUtf8(stick / "PIONEER");
        auto unmountsRun = std::make_shared<std::atomic<int>>(0);
        auto startedMeanwhile = std::make_shared<std::atomic<bool>>(false);
        seabass::gui::MediaController::setMediaTaskForTesting([=, &prefetches](bool, const QString &) {
            ++*unmountsRun;
            int other = 0;
            *startedMeanwhile =
                prefetches.begin(catalog, seabass::application::CancellationToken(), &other, "other", [] {}).admitted();
            prefetches.forgetOwner(&other);
            seabass::gui::MediaTaskResult result;
            result.success = how != "fails";
            return result;
        });
        {
            seabass::gui::MediaController media;
            media.detectNow();
            int owner = 0;
            std::atomic<int> reruns{0};
            seabass::application::CancellationToken stop;
            auto ticket = prefetches.begin(catalog, stop, &owner, "catalog", [&reruns] { ++reruns; });
            assert(ticket.admitted());
            media.unmountStick(QStringLiteral("/dev/seabass-test-prefetched"));
            assert(media.errorMessage().isEmpty() && "a prefetch is no reason to refuse");
            assert(seabass::tests::waitUntil([&] { return stop.cancelled(); }) && "it is told to stop");
            media.noteEjectHeldForTesting(QStringLiteral("/dev/seabass-test-prefetched"), QStringLiteral("PREFETCHED"),
                                          QStringLiteral("Preview"), false);
            assert(media.ejectHeldStickHas(QString::fromStdString(catalog)) && !media.ejectHeldStickHas(QStringLiteral("/elsewhere")));
            media.dismissHeldEject();
            if (how == "pulled") {
                prefetches.stickGone(seabass::pathToUtf8(stick));
                // Aborts here if the eject still waits; an ordinary end of
                // the test would wait for it too.
                assert(seabass::tests::waitUntil([&] { return unmountsRun->load() == 1 && !media.busy(); })
                       && "pulled: the eject ends while the prefetch still reads");
            } else if (how != "hangs") {
                seabass::tests::waitUntil([] { return false; }, 300);
                assert(unmountsRun->load() == 0 && "and waited for");
                ticket.release();
            }
            assert(seabass::tests::waitUntil([&] { return unmountsRun->load() == 1 && !media.busy(); }) && "then the eject runs");
            assert(!startedMeanwhile->load() && "no other starts meanwhile");
            assert(reruns.load() == (how == "fails" ? 1 : 0));
            ticket.release();
            prefetches.forgetOwner(&owner);
        }
        seabass::gui::MediaController::setMediaTaskForTesting(nullptr);
        seabass::infrastructure::media::setStandInSticksForTesting(nullptr);
        std::cout << "case 26b (an eject stops the prefetches on its stick: " << how << ") OK\n";
    }

    // Case 27: the imports waiting in the import queues of every page are
    // counted together, for the window's quit guard; an owner's 0 forgets
    // it, and only a change of the total is signalled.
    {
        EditSessionRegistry registry(lockStoreIn(locks));
        QSignalSpy changed(&registry, &EditSessionRegistry::queuedImportsChanged);
        QObject first;
        QObject second;
        assert(registry.queuedImports() == 0);
        registry.setQueuedImports(&first, 2);
        registry.setQueuedImports(&second, 1);
        if (registry.queuedImports() != 3) {
            std::cerr << "case 27: queuedImports " << registry.queuedImports() << ", expected 3\n";
            return 1;
        }
        registry.setQueuedImports(&first, 2);
        assert(changed.count() == 2 && "the same count again is no change");
        registry.setQueuedImports(&first, 0);
        assert(registry.queuedImports() == 1);
        registry.setQueuedImports(&second, 0);
        assert(registry.queuedImports() == 0 && changed.count() == 4);
        std::cout << "case 27 (queued imports counted over every queue) OK\n";
    }

    // Case 28: one click saved in two halves, and the second half stops
    // the way a pulled stick or a crash leaves it: failed, its own roll
    // back failed too. The stick's note of the save in progress names the
    // records of both halves, the first half's first, so a session opened
    // after a restart (a new registry: nothing kept in memory) takes it up
    // and Undo Last Save puts the stick back as it was before the click.
    // `both` is backed up by each half; the first half's copy is the one
    // from before the click, so it must be restored last.
    {
        const fs::path stick = scratch / "stick-two-halves-interrupted";
        fs::remove_all(stick);
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P001";
        fs::create_directories(anlz);
        const fs::path both = anlz / "ANLZ0000.DAT";
        const fs::path blocked = anlz / "ANLZ0000.EXT";
        std::ofstream(both, std::ios::binary) << "before the click";
        std::ofstream(blocked, std::ios::binary) << "before the click";
        const std::string backupDir =
            seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick));
        const QString id = QStringLiteral("stick-two-halves-interrupted");
        const auto readFile = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        };
        {
            EditSessionRegistry registry(lockStoreIn(locks));
            LibraryEditSession *session =
                registry.openSession(id, QStringLiteral("TH"), seabass::gui::pathToQString(stick / "PIONEER"));
            // A non-empty folder where the file was: no roll back can put
            // the file back over it.
            const auto block = [&] {
                fs::remove(blocked);
                fs::create_directories(blocked);
                std::ofstream(blocked / "in-the-way") << "x";
            };
            assert(session->stage(std::make_unique<WritesChange>(QStringLiteral("test:first-half"),
                                                                 std::vector<fs::path>{both}, "written by the first half")));
            assert(session->stage(std::make_unique<TreeWritesThenFailsChange>(
                QStringLiteral("test:second-half"), std::vector<fs::path>{both, blocked}, block)));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            waitForSave(finished, session);
            assert(finished.count() == 1);
            const QVariantMap summary = finished.takeFirst().at(0).toMap();
            assert(!summary.value("error").toString().isEmpty() && "the second half failed");

            // Every record on the stick is one of this click's, and the
            // note names them all, in the order they were made.
            std::vector<std::string> made;
            for (const auto &record : seabass::infrastructure::backup::FilesystemBackupStore(backupDir).list()) {
                made.push_back(record.id);
            }
            const std::vector<std::string> noted = seabass::infrastructure::backup::interruptedSaveRecords(backupDir);
            std::vector<std::string> inMemory;
            for (const auto &backup : session->lastSaveBackups()) {
                inMemory.push_back(backup.id.toStdString());
            }
            const auto join = [](const std::vector<std::string> &ids) {
                std::string text;
                for (const std::string &one : ids) {
                    text += one + " ";
                }
                return text;
            };
            std::cerr << "case 28: records " << join(made) << "| noted " << join(noted) << "| in memory "
                      << join(inMemory) << "\n";
            if (made.size() < 2 || noted.size() != made.size()) {
                std::cerr << "case 28: the note does not name the records of both halves\n";
                return 1;
            }
            assert(noted == inMemory && "the note and this session's undo name the same records, in one order");
            assert(session->canUndo() && session->interruptedSave());
            session->discard();
            registry.closeSession(id);
        }
        // The folder put in the way goes, as the user clearing the stick
        // would; the files are as the failed save left them.
        fs::remove_all(blocked);
        std::ofstream(blocked, std::ios::binary) << "written by the second half";
        assert(readFile(both) != "before the click" && "precondition: the click changed the stick");
        {
            EditSessionRegistry registry(lockStoreIn(locks));
            LibraryEditSession *later =
                registry.openSession(id, QStringLiteral("TH"), seabass::gui::pathToQString(stick / "PIONEER"));
            assert(later->canUndo() && later->interruptedSave() && "the session after the restart takes the note up");
            QSignalSpy undone(later, &LibraryEditSession::saveFinished);
            later->undoLastSave();
            waitForSave(undone, later);
            assert(undone.count() == 1);
            QVariantMap summary = undone.takeFirst().at(0).toMap();
            // Found after a restart, nothing proves the files are
            // Seabass's own: one question, answered yes (#413).
            if (!summary.value("undoQuestion").toString().isEmpty()) {
                later->undoLastSaveOverAsked();
                waitForSave(undone, later);
                assert(undone.count() == 1);
                summary = undone.takeFirst().at(0).toMap();
            }
            if (!summary.value("error").toString().isEmpty()) {
                std::cerr << "case 28: the undo failed: " << summary.value("error").toString().toStdString() << "\n";
                return 1;
            }
            if (readFile(both) != "before the click" || readFile(blocked) != "before the click") {
                std::cerr << "case 28: after the undo the files read \"" << readFile(both) << "\" and \""
                          << readFile(blocked) << "\", not as before the click\n";
                return 1;
            }
            registry.closeSession(id);
        }
        std::error_code ec;
        fs::remove_all(stick, ec);
        std::cout << "case 28 (an interrupted second half: the note names both halves, a later session undoes the "
                     "click) OK\n";
    }

    // Case 29: after a save that failed, Seabass started again offers Undo
    // Last Save only when the stick could not be put back (#271). A folder
    // in the file's place keeps it from going back. Not export.pdb: the save
    // that follows reads that one first, and "half" is none (#428).
    for (const bool goesBack : {true, false}) {
        const fs::path stick = scratch / (goesBack ? "stick-back" : "stick-stuck");
        const fs::path file = stick / "PIONEER" / "rekordbox" / "exportExt.pdb";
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
            waitForSave(finished, session);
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
            std::ofstream(file, std::ios::binary) << "half";
            // A second save that fails and goes back whole leaves the
            // first one's undo on offer, here and next time.
            assert(again->stage(std::make_unique<FailingChange>(
                file, [&file]() { std::ofstream(file, std::ios::binary) << "after"; })));
            {
                QSignalSpy finished(again, &LibraryEditSession::saveFinished);
                again->save();
                waitForSave(finished, again);
                assert(finished.takeFirst().at(0).toMap().value("rolledBack").toBool());
            }
            assert(again->canUndo() && again->interruptedSave());
            again->discard();
            EditSessionRegistry third(lockStoreIn(locks));
            assert(third.openSession(QStringLiteral("lib-l"), QStringLiteral("L"), pioneer)->canUndo());
            QSignalSpy undone(again, &LibraryEditSession::saveFinished);
            again->undoLastSave();
            waitForSave(undone, again);
            QVariantMap summary = undone.takeFirst().at(0).toMap();
            // The file the cut-off save wrote, changed since ("half"):
            // asked about, answered yes (#413).
            if (!summary.value("undoQuestion").toString().isEmpty()) {
                again->undoLastSaveOverAsked();
                waitForSave(undone, again);
                summary = undone.takeFirst().at(0).toMap();
            }
            assert(summary.value("error").toString().isEmpty());
            assert(!again->canUndo() && !again->interruptedSave());
        }
        std::ifstream in(file, std::ios::binary);
        assert(std::string(std::istreambuf_iterator<char>(in), {}) == "before");
    }
    std::cout << "case 29 (a save that could not go back is offered for undo next time, one that did is not) OK\n";

    // Case 30: an exception out of the save loop, with a change written:
    // the undo is offered, here and next time.
    {
        const fs::path stick = scratch / "stick-thrown";
        const fs::path file = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const QString pioneer = seabass::gui::pathToQString(stick / "PIONEER");
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << "before";
        EditSessionRegistry registry(lockStoreIn(locks));
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib-t"), QStringLiteral("T"), pioneer);
        assert(session->stage(std::make_unique<FailingChange>(
            file, [&file]() { std::ofstream(file, std::ios::binary) << "after"; }, false)));
        assert(session->stage(std::make_unique<ThrowingChange>()));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        assert(finished.takeFirst().at(0).toMap().value("error").toString().contains(QLatin1String("thrown on purpose")));
        assert(session->canUndo() && session->interruptedSave());
        EditSessionRegistry next(lockStoreIn(locks));
        assert(next.openSession(QStringLiteral("lib-t"), QStringLiteral("T"), pioneer)->canUndo());
        session->discard();
        // Refused while another task writes the stick: still offered, and
        // not left behind as a change to save.
        {
            assert(registry.tryEnterDirectWrite(QStringLiteral("lib-t"), QStringLiteral("T")));
            session->undoLastSave();
            std::cerr << "  refused with: "
                      << (finished.isEmpty() ? "(no answer)"
                                             : finished.first().at(0).toMap().value("error").toString().toStdString())
                      << ", pending " << session->pendingCount() << "\n";
            assert(finished.count() == 1 && !finished.takeFirst().at(0).toMap().value("error").toString().isEmpty());
            assert(session->pendingCount() == 0 && !session->dirty() && session->canUndo());
            registry.leaveDirectWrite(QStringLiteral("lib-t"));
        }
        session->undoLastSave();
        waitForSave(finished, session);
        // The change wrote its file outside Seabass's durable writes, so
        // nothing proves it is Seabass's own: asked, answered yes (#413).
        if (!finished.isEmpty() && !finished.first().at(0).toMap().value("undoQuestion").toString().isEmpty()) {
            finished.clear();
            session->undoLastSaveOverAsked();
            waitForSave(finished, session);
        }
        std::ifstream in(file, std::ios::binary);
        assert(std::string(std::istreambuf_iterator<char>(in), {}) == "before");
        std::cout << "case 30 (an exception out of the save loop keeps the undo) OK\n";
    }

    // Case 31 (#402): a full stick backup or a restore holds its stick in
    // StickJobGate for as long as its DirectWriteHold lasts, however that
    // ends. Eject of that stick is refused, naming the job, and so is a
    // repair (the same exclusive acquire the repair makes), with what to
    // do next.
    {
        using Hold = seabass::gui::DirectWriteHold;
        using seabass::infrastructure::StickJobGate;
        const fs::path stick = scratch / "stick-backup-job";
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        const QString root = seabass::gui::pathToQString(stick);
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const QString id = QStringLiteral("lib-backup-job");
        QSignalSpy refusedSpy(registry, &EditSessionRegistry::directWriteRefused);
        assert(registry->ejectRefusal(root).isEmpty() && "nothing has the stick yet");

        // As StickBackupController::backUp() takes it with the archive on
        // the computer: the stick's library is then one it only reads.
        Hold backup;
        assert(!backup.acquire({id}, QStringLiteral("BJ"), {}, {root}, {QString()}, Hold::Kind::ExclusiveOfWrites, {id},
                               QStringLiteral("backup"), root)
                    .has_value());
        assert(backup.holdsStickJob() && StickJobGate::instance().holds(stick / "Seabass" / "caches"));
        const QString ejectText = registry->ejectRefusal(root);
        if (ejectText != QStringLiteral("Seabass is backing up BJ right now. Eject it when the backup is done, "
                                        "or cancel the backup.")) {
            std::cerr << "eject said: " << ejectText.toStdString() << "\n";
        }
        assert(ejectText
               == QStringLiteral(
                   "Seabass is backing up BJ right now. Eject it when the backup is done, or cancel the backup."));
        // One wording (#342): the click's refusal is the button's hover text.
        assert(ejectText == registry->jobRefusal(id, QStringLiteral("eject"), root));
        assert(registry->formatRefusal(root) == registry->jobRefusal(id, QStringLiteral("format"), root));
        // A backup only reads its stick (#342): Browse and every read stay open.
        assert(registry->readRefusedPlaces().isEmpty() && !StickJobGate::instance().readsRefused(stick));
        assert(registry->jobRefusal(id, QStringLiteral("browse"), root).isEmpty());
        assert(registry->readRefusal(root, QStringLiteral("leave")).isEmpty());

        // The repair's acquire, as library_consistency_controller makes it.
        Hold repair;
        const auto refused = repair.acquire({id}, QString(), {}, {root}, {QString()}, Hold::Kind::Exclusive);
        assert(refused.has_value() && refused->kind == EditSessionRegistry::Refusal::Kind::HeldInProcess);
        const QString repairText = QStringLiteral(
            "Seabass is backing up BJ right now. Nothing was written. Try again when the backup is done, or cancel "
            "the backup.");
        if (refused->message != repairText) {
            std::cerr << "repair refused with: " << refused->message.toStdString() << "\n";
        }
        assert(refused->message == repairText && "the repair is refused naming the backup");
        assert(refused->message
                   == EditSessionRegistry::jobRefusalSentence(QStringLiteral("backup"), QStringLiteral("BJ"),
                                                              QStringLiteral("write"))
               && "in the one wording (#342)");
        assert(refusedSpy.count() == 1 && refusedSpy.takeFirst().at(1).toString() == repairText
               && "and the window's dialog says the same");
        assert(registry->directWriteHoldRefusal(id) == repairText && "as does a save");
        assert(!repair.held() && !repair.holdsStickJob());

        // A hold handed over keeps the stick; the one it came from has none.
        std::unique_ptr<Hold> handed = backup.handOver();
        assert(!backup.holdsStickJob() && handed->holdsStickJob() && StickJobGate::instance().holds(stick));
        handed->release(true);
        assert(!StickJobGate::instance().holds(stick) && "let go of with the locks");
        assert(registry->ejectRefusal(root).isEmpty() && "the stick may go once the backup is done");

        // A restore that ends by its hold going away (a throw, a page
        // closed) lets go of the stick too, and says it is a restore.
        {
            Hold restore;
            assert(!restore.acquire({id}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {}, QStringLiteral("restore"),
                                    root)
                        .has_value());
            assert(StickJobGate::instance().holds(stick));
            assert(registry->ejectRefusal(root)
                   == QStringLiteral("Seabass is restoring a backup to stick-backup-job right now. Eject it when "
                                     "the restore is done."));
            assert(registry->ejectRefusal(root) == registry->jobRefusal(QString(), QStringLiteral("eject"), root));
        }
        assert(!StickJobGate::instance().holds(stick) && "the hold destroyed, the stick is free");
        assert(registry->ejectRefusal(root).isEmpty());
        // A restore to a blank drive: no library, so no lock, and Eject is
        // refused all the same.
        {
            Hold blank;
            assert(!blank.acquire({QString()}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                  QStringLiteral("restore"), root)
                        .has_value());
            assert(registry->ejectRefusal(root)
                   == QStringLiteral("Seabass is restoring a backup to stick-backup-job right now. Eject it when "
                                     "the restore is done."));
            assert(registry->ejectRefusal(root) == registry->jobRefusal(QString(), QStringLiteral("eject"), root));
        }
        assert(registry->ejectRefusal(root).isEmpty());

        // A restore whose backup is on another stick: the hold names the
        // job for each of its libraries, "to" the target and "from" the
        // archive's stick; that stick is held too, and not ejected.
        {
            const fs::path target = scratch / "stick-restore-target";
            const fs::path source = scratch / "stick-restore-archive";
            fs::create_directories(target / "PIONEER");
            fs::create_directories(source / "Seabass Backups");
            const QString targetRoot = seabass::gui::pathToQString(target);
            const QString sourceRoot = seabass::gui::pathToQString(source);
            const QString targetId = QStringLiteral("lib-restore-target");
            const QString sourceId = QStringLiteral("lib-restore-archive");
            Hold restore;
            assert(!restore.acquire({targetId, sourceId}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                    QStringLiteral("restore"), targetRoot, sourceRoot)
                        .has_value());
            const QString toTarget = registry->directWriteHoldRefusal(targetId);
            const QString fromSource = registry->directWriteHoldRefusal(sourceId);
            if (toTarget != QStringLiteral("Seabass is restoring a backup to lib-restore-target right now. Nothing was "
                                           "written. Try again when the restore is done.")
                || fromSource != QStringLiteral("Seabass is restoring a backup from lib-restore-archive right now. "
                                                "Nothing was written. Try again when the restore is done.")) {
                std::cerr << "target: " << toTarget.toStdString() << "\nsource: " << fromSource.toStdString() << "\n";
            }
            assert(toTarget.startsWith(QStringLiteral("Seabass is restoring a backup to lib-restore-target right now."))
                   && toTarget.endsWith(QStringLiteral("Try again when the restore is done.")));
            assert(fromSource.startsWith(
                       QStringLiteral("Seabass is restoring a backup from lib-restore-archive right now."))
                   && fromSource.endsWith(QStringLiteral("Try again when the restore is done."))
                   && "the archive's library names the restore as what reads from it");
            const QString ejectSource = registry->ejectRefusal(sourceRoot);
            if (ejectSource != QStringLiteral("Seabass is restoring a backup from stick-restore-archive right now. "
                                              "Eject it when the restore is done.")) {
                std::cerr << "eject of the archive's stick said: " << ejectSource.toStdString() << "\n";
            }
            assert(ejectSource
                   == QStringLiteral("Seabass is restoring a backup from stick-restore-archive right now. Eject it "
                                     "when the restore is done."));
            assert(registry->ejectRefusal(targetRoot).startsWith(QStringLiteral("Seabass is restoring a "
                                                                              "backup to ")));
            // Nothing on the target is read either (#342), its source stays
            // readable: the hold refuses reads only on the stick restored to.
            assert(registry->readRefusedPlaces() == QStringList{targetRoot});
            assert(StickJobGate::instance().readsRefused(target / "PIONEER")
                   && !StickJobGate::instance().readsRefused(source / "Seabass Backups"));
            const QString browse = registry->jobRefusal(targetId, QStringLiteral("browse"), targetRoot);
            if (!browse.endsWith(QStringLiteral(" right now. Browse it when the restore is done."))) {
                std::cerr << "browse of the target said: " << browse.toStdString() << "\n";
            }
            assert(browse.startsWith(QStringLiteral("Seabass is restoring a backup to "))
                   && browse.endsWith(QStringLiteral(" right now. Browse it when the restore is done.")));
            assert(registry->jobRefusal(sourceId, QStringLiteral("browse"), sourceRoot).isEmpty()
                   && "the source is browsed meanwhile");
            assert(registry->readRefusal(sourceRoot, QStringLiteral("leave")).isEmpty());
            const QString leave = registry->readRefusal(targetRoot + QStringLiteral("/PIONEER"), QStringLiteral("leave"));
            assert(leave.startsWith(QStringLiteral("Seabass is restoring a backup to "))
                   && leave.endsWith(QStringLiteral("so this page closes. Open it again when the restore is done.")));
            restore.release();
            assert(registry->readRefusedPlaces().isEmpty() && registry->readRefusal(targetRoot, QStringLiteral("leave")).isEmpty());
            assert(registry->ejectRefusal(sourceRoot).isEmpty() && registry->ejectRefusal(targetRoot).isEmpty());

            // While a copy replaces what is on the backup's stick, a restore
            // from there does not start (#623): it would read files as they
            // are replaced, and keep the stick closed after the copy.
            Hold copy;
            assert(!copy.acquire({QStringLiteral("lib-copied-from"), sourceId}, QString()).has_value());
            copy.refuseReadsForCopyOnto(sourceRoot);
            Hold early;
            const auto refused = early.acquire({targetId}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                               QStringLiteral("restore"), targetRoot, sourceRoot);
            assert(refused.has_value() && "a restore from the stick copied onto does not start");
            if (refused->message
                != QStringLiteral("Seabass is copying a library onto stick-restore-archive right now. Restore the "
                                  "backup on it when the copy is done, or cancel the copy.")) {
                std::cerr << "restore from the copy's target said: " << refused->message.toStdString() << "\n";
                assert(false && "says why, and when");
            }
            assert(!early.held() && !early.holdsStickJob() && !StickJobGate::instance().holds(target));
            copy.release();
            assert(registry->readRefusedPlaces().isEmpty() && !StickJobGate::instance().holds(source)
                   && "the copy over, its stick is read again");
            assert(!early.acquire({targetId}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                  QStringLiteral("restore"), targetRoot, sourceRoot)
                        .has_value());
            early.release();
            fs::remove_all(target);
            fs::remove_all(source);
        }

        // A write to a blank drive a restore is writing: no library, so no
        // lock refuses it; the gate does, with what to do next.
        {
            const fs::path blankDrive = scratch / "stick-blank";
            fs::create_directories(blankDrive);
            const QString blankRoot = seabass::gui::pathToQString(blankDrive);
            Hold restore;
            assert(!restore.acquire({QString()}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                    QStringLiteral("restore"), blankRoot)
                        .has_value());
            refusedSpy.clear();
            Hold writer;
            const auto blocked = writer.acquire({QString()}, QString(), {}, {blankRoot}, {QString()},
                                                Hold::Kind::Exclusive);
            assert(blocked.has_value() && blocked->kind == EditSessionRegistry::Refusal::Kind::HeldInProcess);
            if (blocked->message != QStringLiteral("Seabass is restoring a backup to stick-blank right now. Nothing was "
                                                   "written. Try again when the restore is done.")) {
                std::cerr << "the write to the blank drive was refused with: " << blocked->message.toStdString() << "\n";
            }
            assert(blocked->message
                   == QStringLiteral("Seabass is restoring a backup to stick-blank right now. Nothing was written. Try "
                                     "again when the restore is done."));
            assert(blocked->message
                       == EditSessionRegistry::jobRefusalSentence(QStringLiteral("restore"), QStringLiteral("stick-blank"),
                                                                  QStringLiteral("write"))
                   && "in the one wording (#342)");
            assert(refusedSpy.count() == 1 && "and the window says so");
            restore.release();
            assert(!writer.acquire({QString()}, QString(), {}, {blankRoot}, {QString()}, Hold::Kind::Exclusive)
                        .has_value()
                   && "granted once the restore is over");
            writer.release();
            fs::remove_all(blankDrive);
        }
        // A save of a library on a stick a restore has, though the
        // restore holds no lock on its id: refused before anything is
        // written, with the job's sentence, not SQLite's "unable to open
        // database file" from the gate halfway through.
        {
            const fs::path held = scratch / "stick-held-unlocked";
            fs::create_directories(held / "PIONEER");
            const QString heldId = QStringLiteral("lib-held-unlocked");
            LibraryEditSession *session =
                registry->openSession(heldId, QStringLiteral("HU"), seabass::gui::pathToQString(held / "PIONEER"));
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:held-unlocked"))));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            {
                const auto job = seabass::infrastructure::holdStickForJob(held, "restore");
                session->save();
                waitForSave(finished, session);
                assert(finished.count() == 1);
                const QVariantMap summary = finished.takeFirst().at(0).toMap();
                const QString error = summary.value("error").toString();
                if (error != QStringLiteral("Seabass is restoring a backup to HU right now. Your changes stay staged; "
                                            "press Save when the restore is done.")) {
                    std::cerr << "the save on the restored stick said: " << error.toStdString() << ", written "
                              << summary.value("written").toInt() << "\n";
                }
                assert(error
                       == QStringLiteral("Seabass is restoring a backup to HU right now. Your changes stay staged; "
                                            "press Save when the restore is done."));
                assert(summary.value("written").toInt() == 0 && session->pendingCount() == 1 && "nothing written");
                // The padlock on Save says the sentence the save is refused with (#342).
                assert(registry->jobRefusal(heldId, QStringLiteral("save")) == error);
                assert(registry->jobRefusal(QStringLiteral("lib-not-held"), QStringLiteral("save")).isEmpty());
            }
            assert(registry->jobRefusal(heldId, QStringLiteral("save")).isEmpty() && "no padlock once the restore is over");
            session->save();
            waitForSave(finished, session);
            const QVariantMap after = finished.takeFirst().at(0).toMap();
            assert(after.value("error").toString().isEmpty() && after.value("written").toInt() == 1
                   && "saved once the restore is over");
            registry->closeSession(heldId);
            fs::remove_all(held);
        }
        fs::remove_all(stick);
        std::cout << "case 31 (#402: a backup or a restore keeps Eject and a repair out, and lets go however it ends) OK\n";
    }

    // Case 32 (#342): a full stick backup is no write for anyWriting and
    // writesRunning (it never writes the library): the player goes on to
    // the next track, waveforms load and the window closes as usual. A
    // restore writes the stick, and counts. Both are a stick job
    // (stickJobRunning), also a restore to a blank drive with no lock,
    // and each change of that is announced.
    {
        using Hold = seabass::gui::DirectWriteHold;
        const fs::path stick = scratch / "stick-anywriting";
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        const QString root = seabass::gui::pathToQString(stick);
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const QString id = QStringLiteral("lib-anywriting");
        assert(!registry->anyWriting() && registry->writesRunning() == 0 && !registry->stickJobRunning());
        QSignalSpy changes(registry, &EditSessionRegistry::stateChanged);
        {
            Hold backup;
            assert(!backup.acquire({id}, QStringLiteral("AW"), {}, {root}, {QString()}, Hold::Kind::ExclusiveOfWrites,
                                   {id}, QStringLiteral("backup"), root)
                        .has_value());
            if (registry->anyWriting() || registry->writesRunning() != 0) {
                std::cerr << "a backup counted as a write: anyWriting " << registry->anyWriting() << ", writesRunning "
                          << registry->writesRunning() << "\n";
            }
            assert(!registry->anyWriting() && "a backup is no write");
            assert(registry->writesRunning() == 0 && "nor counted among the writes");
            assert(registry->stickJobRunning() && "but it is a stick job");
            assert(registry->holdingActivity() == QStringLiteral("operation") && "the DJ software guard still words it");
        }
        assert(!registry->stickJobRunning() && !registry->anyWriting());
        {
            Hold restore;
            assert(!restore.acquire({id}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {}, QStringLiteral("restore"),
                                    root)
                        .has_value());
            assert(registry->anyWriting() && registry->writesRunning() == 1 && "a restore writes the stick");
            assert(registry->stickJobRunning());
        }
        assert(!registry->anyWriting() && !registry->stickJobRunning());
        // A restore to a blank drive takes no lock: only the gate knows,
        // and the registry still says so.
        changes.clear();
        {
            Hold blank;
            assert(!blank.acquire({QString()}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                  QStringLiteral("restore"), root)
                        .has_value());
            assert(registry->stickJobRunning() && changes.count() >= 1 && "announced");
            // The drive is locked under the id the command line reads off
            // it (refuseIfLockedByGui), so another process sees it (#342).
            const auto info = seabass::infrastructure::system::readStickHardwareInfo(
                seabass::pathToUtf8(stick), seabass::pathToUtf8(stick.filename()));
            assert(!info.stickIdentifier.empty());
            FileLibraryEditLockStore cliStore(FileLibraryEditLockStore::defaultDirectory());
            const auto seen = cliStore.probe(info.stickIdentifier, "seabass-cli");
            if (seen.status != seabass::application::EditLockStatus::HeldByOther) {
                std::cerr << "the command line does not see the restore onto the blank drive " << info.stickIdentifier
                          << "\n";
            }
            assert(seen.status == seabass::application::EditLockStatus::HeldByOther);
            changes.clear();
        }
        {
            FileLibraryEditLockStore cliStore(FileLibraryEditLockStore::defaultDirectory());
            const auto info = seabass::infrastructure::system::readStickHardwareInfo(
                seabass::pathToUtf8(stick), seabass::pathToUtf8(stick.filename()));
            assert(cliStore.probe(info.stickIdentifier, "seabass-cli").status
                       != seabass::application::EditLockStatus::HeldByOther
                   && "let go of with the restore");
        }
        assert(!registry->stickJobRunning() && changes.count() >= 1 && "and its end too");
        fs::remove_all(stick);
        std::cout << "case 32 (#342: a backup is no write for anyWriting, a restore is; both are stick jobs) OK\n";
    }

    // Case 33 (#342): a restore is a write only on the stick it writes.
    // Restoring onto stick A, a reader of stick B (the player's
    // waveforms and queue, Beat Grids' rows) is not held: writePlaces
    // names A, writingAt says no for B and yes for A. anyWriting keeps its
    // meaning for the whole window (quit, close, the DJ software guard).
    // The stick a backup is read from is a write place only when the
    // restore writes there too. A save is a write on its own stick, and a
    // direct write that names no stick holds every reader, as before.
    {
        using Hold = seabass::gui::DirectWriteHold;
        const fs::path stickA = scratch / "stick-places-a";
        const fs::path stickB = scratch / "stick-places-b";
        const fs::path stickC = scratch / "stick-places-c";
        for (const fs::path &stick : {stickA, stickB, stickC}) {
            fs::remove_all(stick);
            fs::create_directories(stick / "PIONEER");
        }
        const QString rootA = seabass::gui::pathToQString(stickA);
        const QString rootB = seabass::gui::pathToQString(stickB);
        const QString rootC = seabass::gui::pathToQString(stickC);
        const QString pioneerA = rootA + QStringLiteral("/PIONEER");
        const QString pioneerB = rootB + QStringLiteral("/PIONEER");
        const QString engineB = rootB + QStringLiteral("/Engine Library");
        const auto say = [](const QStringList &places) { return places.join(QStringLiteral(", ")).toStdString(); };
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        assert(registry->writePlaces().isEmpty() && !registry->writingAt(pioneerB));
        {
            // As RestoreStickBackupController takes it, its archive on the
            // computer: the archive's library only read, no source stick.
            Hold restore;
            assert(!restore.acquire({QStringLiteral("lib-places-a"), QStringLiteral("lib-places-archive")}, QString(),
                                    {}, {}, {}, Hold::Kind::Exclusive, {QStringLiteral("lib-places-archive")},
                                    QStringLiteral("restore"), rootA, QString())
                        .has_value());
            if (registry->writePlaces() != QStringList{rootA}) {
                std::cerr << "a restore onto A: writePlaces " << say(registry->writePlaces()) << "\n";
            }
            assert(registry->writePlaces() == QStringList{rootA} && "the restore writes A, and only A");
            assert(!registry->writingAt(pioneerB) && !registry->writingAt(engineB) && "stick B is read as usual");
            assert(registry->writingAt(pioneerA) && registry->writingAt(rootA) && "stick A waits for the restore");
            assert(!registry->writingAt(QString()) && "a path on no library is held by nothing placed");
            assert(registry->anyWriting() && "the window still knows a write runs (quit, close)");
        }
        assert(registry->writePlaces().isEmpty() && !registry->writingAt(pioneerA));
        {
            // A stick whose name starts with A's ("stick-places-a" and
            // "stick-places-ab") is another stick: the places are compared
            // by path component, not by string. And a target spelled with
            // a trailing separator is the same stick as without.
            const QString rootAB = rootA + QStringLiteral("b");
            Hold restore;
            assert(!restore.acquire({QStringLiteral("lib-places-a")}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                    QStringLiteral("restore"), rootA + QStringLiteral("/"))
                        .has_value());
            assert(registry->writingAt(pioneerA) && registry->writingAt(rootA) && "A, spelled with a trailing slash");
            assert(!registry->writingAt(rootAB) && !registry->writingAt(rootAB + QStringLiteral("/PIONEER"))
                   && "a stick named with A's name as its prefix is not A");
            assert(!seabass::gui::writePlacesCover({rootA}, rootAB + QStringLiteral("/PIONEER")));
            assert(!seabass::gui::writePlacesCover({rootAB}, pioneerA));
            assert(seabass::gui::writePlacesCover({rootA + QStringLiteral("/")}, pioneerA));
        }
        assert(registry->writePlaces().isEmpty());
        {
            // A write that ends drops the read copies of its own stick's
            // databases, another one still running or not, and only those
            // (#505). One that names no stick drops them all.
            using seabass::infrastructure::StickReadSnapshots;
            const fs::path relative = fs::path("rekordbox") / "exportLibrary.db";
            const auto copyOf = [&](const fs::path &stick, bool make) {
                return StickReadSnapshots::instance().snapshotOf(stick / "PIONEER" / relative, relative, make);
            };
            for (const fs::path &stick : {stickA, stickB}) {
                fs::create_directories(stick / "PIONEER" / "rekordbox");
                std::ofstream(stick / "PIONEER" / relative, std::ios::binary) << std::string(4096, 'x');
            }
            Hold everywhere;
            assert(!everywhere.acquire({QStringLiteral("lib-places-plain")}, QString()).has_value());
            std::shared_ptr<const seabass::infrastructure::DatabaseReadCopy> held;
            {
                Hold restore;
                assert(!restore.acquire({QStringLiteral("lib-places-a")}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                        QStringLiteral("restore"), rootA)
                            .has_value());
                held = copyOf(stickA, true);
                assert(held && copyOf(stickB, true));
            }
            assert(!copyOf(stickA, false) && "the copy of the stick written is not handed out again");
            assert(fs::exists(held->path()) && "and stays for the read that has it");
            assert(copyOf(stickB, false) && "the other stick's is kept");
            everywhere.release();
            assert(!copyOf(stickB, false) && "a write that names no stick ends for all");
        }
        {
            // The backup read from stick C: only read there, so C is free.
            Hold restore;
            assert(!restore.acquire({QStringLiteral("lib-places-a"), QStringLiteral("lib-places-c")}, QString(), {}, {},
                                    {}, Hold::Kind::Exclusive, {QStringLiteral("lib-places-c")},
                                    QStringLiteral("restore"), rootA, rootC)
                        .has_value());
            assert(registry->writePlaces() == QStringList{rootA} && "a stick only read from is no write place");
            assert(!registry->writingAt(rootC + QStringLiteral("/PIONEER")));
        }
        {
            // The backup on its own library's stick C: the restore writes
            // there too, so C waits as well.
            Hold restore;
            assert(!restore.acquire({QStringLiteral("lib-places-a"), QStringLiteral("lib-places-c")}, QString(), {}, {},
                                    {}, Hold::Kind::Exclusive, {}, QStringLiteral("restore"), rootA, rootC)
                        .has_value());
            const QStringList places = registry->writePlaces();
            assert(places.size() == 2 && places.contains(rootA) && places.contains(rootC));
            assert(!registry->writingAt(pioneerB) && registry->writingAt(rootC + QStringLiteral("/PIONEER")));
        }
        {
            // A restore to a blank drive takes no lock: the gate still
            // names the drive.
            Hold blank;
            assert(!blank.acquire({QString()}, QString(), {}, {}, {}, Hold::Kind::Exclusive, {},
                                  QStringLiteral("restore"), rootA)
                        .has_value());
            assert(registry->writePlaces() == QStringList{rootA} && "a blank drive being restored to is written");
            assert(!registry->writingAt(pioneerB));
        }
        {
            // A backup writes no library: nowhere.
            Hold backup;
            assert(!backup.acquire({QStringLiteral("lib-places-a")}, QString(), {}, {rootA}, {QString()},
                                   Hold::Kind::ExclusiveOfWrites, {QStringLiteral("lib-places-a")},
                                   QStringLiteral("backup"), rootA)
                        .has_value());
            assert(registry->writePlaces().isEmpty() && !registry->writingAt(pioneerA));
        }
        {
            // A direct write naming no stick (a clone, a format, ...):
            // every reader waits, as with anyWriting.
            Hold plain;
            assert(!plain.acquire({QStringLiteral("lib-places-plain")}, QString()).has_value());
            assert(registry->writePlaces() == QStringList{QString()} && registry->writingAt(pioneerB)
                   && registry->writingAt(QString()));
        }
        assert(registry->writePlaces().isEmpty());

        // A save writes its own stick.
        {
            EditSessionRegistry local(lockStoreIn(locks));
            LibraryEditSession *session =
                local.openSession(QStringLiteral("lib-places-save"), QStringLiteral("B"), pioneerB);
            std::atomic<bool> release{false};
            assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:places"), &release)));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            assert(session->writing());
            if (!local.writingAt(pioneerB) || local.writingAt(pioneerA)) {
                std::cerr << "a save on B: writePlaces " << say(local.writePlaces()) << "\n";
            }
            assert(local.writingAt(pioneerB) && local.writingAt(engineB) && "B's own save holds B's readers");
            assert(!local.writingAt(pioneerA) && "and nobody else's");
            release = true;
            waitForSave(finished, session);
            assert(local.writePlaces().isEmpty());
            local.closeSession(QStringLiteral("lib-places-save"));
        }
        for (const fs::path &stick : {stickA, stickB, stickC}) {
            fs::remove_all(stick);
        }
        std::cout << "case 33 (#342: a restore is a write only on its own stick, a save on its own) OK\n";
    }

    // Case 34 (#371): every hold on a stick keeps Eject out, not only a
    // backup or a restore: a clone, a speed test, a recording being kept,
    // a format, a repair, a new Engine library. Pulled from under them, the
    // copy is cut short, the stick half formatted or half repaired. The
    // refusal names what runs and says what to do next, in the wording a
    // backup's has, and is gone with the hold.
    {
        using Hold = seabass::gui::DirectWriteHold;
        const fs::path stick = scratch / "stick-held-eject";
        const fs::path other = scratch / "stick-held-eject-other";
        fs::remove_all(stick);
        fs::remove_all(other);
        fs::create_directories(stick / "PIONEER");
        fs::create_directories(other / "PIONEER");
        const QString root = seabass::gui::pathToQString(stick);
        const QString otherRoot = seabass::gui::pathToQString(other);
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const QString id = QStringLiteral("lib-held-eject");
        const QString otherId = QStringLiteral("lib-held-eject-other");
        const auto expectEject = [&](const QString &mount, const QString &want, const char *what) {
            const QString got = registry->ejectRefusal(mount);
            if (got != want) {
                std::cerr << what << ": eject said \"" << got.toStdString() << "\", wanted \"" << want.toStdString()
                          << "\"\n";
            }
            assert(got == want);
        };
        assert(registry->ejectRefusal(root).isEmpty() && "nothing has the stick yet");

        // Each as its controller takes it: the activity, the hold kind and
        // the stick's root (or a library path on it) as the write path. A
        // format names no write path, only its drive's mount points
        // (FormatUsbController::format).
        struct Case
        {
            const char *activity;
            Hold::Kind kind;
            QString writePath;
            QString want;
            QStringList places = {};
        };
        const std::vector<Case> cases = {
            {"speedTest", Hold::Kind::Exclusive, root,
             QStringLiteral("Seabass is measuring the speed of HE right now. Eject it when the measurement is done, "
                            "or cancel it first.")},
            {"repair", Hold::Kind::Exclusive, root,
             QStringLiteral("Seabass is checking and repairing HE right now. Eject it when the repair is done.")},
            {"format", Hold::Kind::Exclusive, QString(),
             QStringLiteral("Seabass is formatting HE right now. Eject it when the format is done."), {root}},
            {"engineLibrary", Hold::Kind::Exclusive, root + QStringLiteral("/PIONEER"),
             QStringLiteral("Seabass is creating a new library on HE right now. Eject it when that is done, or cancel "
                            "it first.")},
            {"recordings", Hold::Kind::Exclusive, root,
             QStringLiteral("Seabass is deleting recordings on HE right now. Eject it when that is done, or cancel it "
                            "first.")},
            {"matching", Hold::Kind::ExclusiveOfWrites, root,
             QStringLiteral("Seabass is listening to tracks on HE for Matching right now. Eject it when it is done, "
                            "or cancel listening first.")},
            {"keepRecording", Hold::Kind::Shared, root,
             QStringLiteral("Seabass is keeping a recording from HE right now. Eject it when that is done, or cancel "
                            "it first.")},
            {"", Hold::Kind::Exclusive, root,
             QStringLiteral("Seabass is writing to HE right now. Eject it when that is done, or cancel it first.")},
        };
        for (const Case &c : cases) {
            {
                Hold hold;
                hold.setActivity(QString::fromLatin1(c.activity), c.places);
                const QStringList writePaths = c.writePath.isEmpty() ? QStringList() : QStringList{c.writePath};
                const QStringList strongIds = c.writePath.isEmpty() ? QStringList() : QStringList{QString()};
                assert(!hold.acquire({id}, QStringLiteral("HE"), {}, writePaths, strongIds, c.kind).has_value());
                expectEject(root, c.want, c.activity);
                assert(registry->ejectRefusal(otherRoot).isEmpty() && "another stick may go");
            }
            assert(registry->ejectRefusal(root).isEmpty() && "the stick may go once the hold is let go of");
        }

        // A clone holds both sticks: the target is written, the source read.
        {
            Hold clone;
            clone.setActivity(QStringLiteral("clone"), {}, {QStringLiteral("SRC"), QStringLiteral("TGT")});
            assert(!clone.acquire({otherId, id}, QStringLiteral("SRC"), {}, {otherRoot, root}, {QString(), QString()},
                                  Hold::Kind::Exclusive, {otherId})
                        .has_value());
            expectEject(otherRoot,
                        QStringLiteral("Seabass is copying SRC to another stick right now. Eject it when the copy is "
                                       "done, or cancel the copy first."),
                        "clone source");
            expectEject(root,
                        QStringLiteral("Seabass is copying a library onto TGT right now. Eject it when the copy is "
                                       "done, or cancel the copy first."),
                        "clone target");
        }
        assert(registry->ejectRefusal(root).isEmpty() && registry->ejectRefusal(otherRoot).isEmpty());

        // Two holds side by side on one library (a recording being kept, then
        // Matching listening): Eject names one that still runs, the older
        // one first, and the one left once the other goes.
        {
            Hold keep;
            keep.setActivity(QStringLiteral("keepRecording"));
            assert(!keep.acquire({id}, QStringLiteral("HE"), {}, {root}, {QString()}, Hold::Kind::Shared).has_value());
            const QString keeping = QStringLiteral("Seabass is keeping a recording from HE right now. Eject it when "
                                                   "that is done, or cancel it first.");
            const QString listening = QStringLiteral("Seabass is listening to tracks on HE for Matching right now. "
                                                     "Eject it when it is done, or cancel listening first.");
            {
                Hold listen;
                listen.setActivity(QStringLiteral("matching"));
                assert(!listen.acquire({id}, QStringLiteral("HE"), {}, {root}, {QString()},
                                       Hold::Kind::ExclusiveOfWrites)
                            .has_value());
                expectEject(root, keeping, "both, the older first");
            }
            expectEject(root, keeping, "the recording left");
            Hold listen;
            listen.setActivity(QStringLiteral("matching"));
            assert(!listen.acquire({id}, QStringLiteral("HE"), {}, {root}, {QString()}, Hold::Kind::ExclusiveOfWrites)
                        .has_value());
            keep.release();
            expectEject(root, listening, "Matching left");
        }
        assert(registry->ejectRefusal(root).isEmpty());

        // A format of a blank drive holds no library: it is noted by its
        // whole disk, so Eject of a partition of that disk mounted meanwhile
        // still says what runs; another drive is free.
        {
            seabass::gui::MediaController media;
            seabass::application::DetectedStick blank;
            blank.devicePath = "/dev/seabass-fmt1";
            blank.mountPoint = seabass::pathToUtf8(stick);
            blank.label = "BLANK";
            blank.mounted = true;
            seabass::application::DetectedStick elsewhere;
            elsewhere.devicePath = "/dev/seabass-fmtother1";
            elsewhere.mountPoint = seabass::pathToUtf8(other);
            elsewhere.label = "OTHER";
            elsewhere.mounted = true;
            media.sticksModel()->setSticks({blank, elsewhere});
            registry->setMediaController(&media);
            {
                Hold format;
                format.setActivity(QStringLiteral("format"), {QStringLiteral("/dev/seabass-fmt")},
                                   {QStringLiteral("BLANK")});
                assert(!format.acquire({QString()}, QStringLiteral("BLANK")).has_value());
                expectEject(root, QStringLiteral("Seabass is formatting BLANK right now. Eject it when the format is "
                                                 "done."),
                            "blank format");
                assert(registry->ejectRefusal(otherRoot).isEmpty() && "another drive is free");
                assert(registry->heldLibraries() > 0 && "the row is asked again");
            }
            assert(registry->ejectRefusal(root).isEmpty() && "free once the format is done");
            registry->setMediaController(nullptr);
        }

        // A hold handed over (a write that outlives its page) keeps the stick.
        {
            Hold page;
            page.setActivity(QStringLiteral("speedTest"));
            assert(!page.acquire({id}, QStringLiteral("HE"), {}, {root}, {QString()}).has_value());
            std::unique_ptr<Hold> handed = page.handOver();
            page.release();
            assert(!registry->ejectRefusal(root).isEmpty() && "the handed-over hold still has the stick");
            handed->release(true);
        }
        assert(registry->ejectRefusal(root).isEmpty());
        std::cout << "case 34 (#371: every hold on a stick keeps Eject out, naming what runs) OK\n";
    }

    // Case 35 (#425): changes left alone because the stick changed since
    // they were chosen are told by id, of both halves of a save, and as
    // each is told off the list; one left alone for another reason is not.
    {
        using seabass::gui::ChangeOutcome;
        using seabass::gui::LeftAloneReason;
        const fs::path folder = scratch / "changed-since";
        fs::remove_all(folder);
        fs::create_directories(folder);
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-changed-since");
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("CS"),
                                                           seabass::gui::pathToQString(folder / "PIONEER"));
        const ChangeOutcome changed = ChangeOutcome::leaveAlone(LeftAloneReason::ChangedSinceStaged);
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:first"), nullptr, changed)));
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:other"), nullptr, ChangeOutcome::leaveAlone())));
        assert(session->stage(std::make_unique<TreeNoopChange>(QStringLiteral("test:tree"), nullptr, changed)));
        QStringList toldAsChanged;
        QObject::connect(session, &LibraryEditSession::changeApplied, session, [&](const QString &changeId) {
            if (session->lastChangedSinceStagedIds().contains(changeId)) {
                toldAsChanged << changeId;
            }
        });
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty());
        assert(summary.value("skipped").toInt() == 3);
        const QStringList both{QStringLiteral("test:first"), QStringLiteral("test:tree")};
        assert(session->lastChangedSinceStagedIds() == both && "both halves, and not the other one");
        assert(toldAsChanged == both && "known when each is told");
        registry.closeSession(id);
        fs::remove_all(folder);
        std::cout << "case 35 (#425: changed since it was chosen, told by id over both halves) OK" << std::endl;
    }

    // Case 36 (#425): Undo Last Save right after a save whose left-alone
    // edit was staged again: the edit goes and the save is undone. Once the
    // user has staged that edit himself it is his, and undo waits for it as
    // for any other. An undo that does not run says the edit is gone.
    {
        const fs::path stick = scratch / "undo-staged-again";
        fs::remove_all(stick);
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P001";
        fs::create_directories(anlz);
        const fs::path file = anlz / "ANLZ0000.DAT";
        std::ofstream(file, std::ios::binary) << "before the save";
        const auto held = [&] {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        };
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-undo-staged-again");
        LibraryEditSession *session =
            registry.openSession(id, QStringLiteral("USA"), seabass::gui::pathToQString(stick / "PIONEER"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        const auto saveOne = [&] {
            assert(session->stage(std::make_unique<WritesChange>(QStringLiteral("test:lands"),
                                                                 std::vector<fs::path>{file}, "saved")));
            session->save();
            waitForSave(finished, session);
            assert(finished.takeFirst().at(0).toMap().value("error").toString().isEmpty());
            assert(held() == "saved" && session->canUndo());
        };
        const QString again = QStringLiteral("test:again");

        saveOne();
        assert(session->stageAgain(std::make_unique<NoopChange>(again)));
        assert(session->pendingCount() == 1 && session->canUndo() && "staged again, and undo is still offered");
        assert(!session->stageAgain(std::make_unique<NoopChange>(again)) && "one staged already stays");
        session->undoLastSave();
        waitForSave(finished, session);
        const QVariantMap undone = finished.takeFirst().at(0).toMap();
        if (!undone.value("error").toString().isEmpty()) {
            std::cerr << "the undo failed: " << undone.value("error").toString().toStdString() << std::endl;
            assert(false);
        }
        assert(held() == "before the save" && "the save is undone");
        assert(session->pendingCount() == 0 && "and what it had left over is off the list");
        assert(undone.value("notes").toString()
                   == QStringLiteral("The edit staged again after that save was taken back with it. Set it again if you still "
                                     "want it.")
               && "said, as its being staged was");

        // With nothing staged again the undo has nothing to add.
        saveOne();
        session->undoLastSave();
        waitForSave(finished, session);
        assert(!finished.takeFirst().at(0).toMap().value("notes").toString().contains(QStringLiteral("staged again")));
        assert(held() == "before the save");

        // The user's own from here: undo leaves it, and does not run.
        saveOne();
        assert(session->stageAgain(std::make_unique<NoopChange>(again)));
        assert(session->stage(std::make_unique<NoopChange>(again)));
        session->undoLastSave();
        assert(!session->writing() && finished.isEmpty() && "undo waits for an edit the user made");
        assert(session->pendingCount() == 1 && held() == "saved");
        session->discard();

        // The backup is gone: the undo cannot run, and says what it dropped.
        assert(session->canUndo());
        assert(session->stageAgain(std::make_unique<NoopChange>(again)));
        for (const auto &record : session->lastSaveBackups()) {
            fs::remove_all(seabass::gui::pathFromQString(record.backupDir) / seabass::gui::pathFromQString(record.id));
        }
        session->undoLastSave();
        waitForSave(finished, session);
        const QVariantMap refused = finished.takeFirst().at(0).toMap();
        assert(!refused.value("error").toString().isEmpty() && held() == "saved");
        assert(refused.value("notes").toString().contains(
            QStringLiteral("One edit that was staged again after the last save is not staged any more.")));
        session->discard();

        // An edit staged again after a delete is still written before it: a
        // playlist's tracks go last (PendingChange::appliesLast), and the
        // edit would find its track gone.
        const auto applied = std::make_shared<QStringList>();
        const QString goesLast = QStringLiteral("test:goes-last");
        assert(session->stage(std::make_unique<OrderedChange>(goesLast, true, applied)));
        assert(session->stageAgain(std::make_unique<OrderedChange>(again, false, applied)));
        session->save();
        waitForSave(finished, session);
        assert(finished.takeFirst().at(0).toMap().value("error").toString().isEmpty());
        assert((*applied == QStringList{again, goesLast}));
        registry.closeSession(id);
        fs::remove_all(stick);
        std::cout << "case 36 (#425: Undo Last Save over an edit staged again) OK" << std::endl;
    }

    // Case 37 (#564): stageAll() puts a change staged again where stage()
    // does: behind the others when it asks for it
    // (PendingChange::restagedGoesLast), else in the old one's place. The
    // order staged is the order the save writes in.
    {
        const fs::path stick = scratch / "stage-all-order";
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-stage-all-order");
        LibraryEditSession *session =
            registry.openSession(id, QStringLiteral("SAO"), seabass::gui::pathToQString(stick / "PIONEER"));
        const auto applied = std::make_shared<QStringList>();
        // One owner for all of them (PendingChange::owner: up to the ':').
        const auto edit = [&](const char *name, bool restagedLast, bool last = false) {
            return std::make_shared<OrderedChange>(QStringLiteral("test:") + QLatin1String(name), last, applied, restagedLast);
        };
        using Batch = std::vector<std::shared_ptr<PendingChange>>;
        const auto expect = [&](const char *what, const QStringList &order) {
            if (session->pendingIds() != order) {
                std::cerr << "case 37, " << what << ": " << session->pendingIds().join(QLatin1Char(' ')).toStdString()
                          << std::endl;
                assert(false);
            }
        };
        assert(session->stageAll(Batch{edit("a", true), edit("b", true), edit("c", false), edit("d", false)}));
        expect("staged", {"test:a", "test:b", "test:c", "test:d"});
        assert(session->stageAll(Batch{edit("a", true), edit("c", false)}));
        expect("one that goes last, one that keeps its place", {"test:b", "test:c", "test:d", "test:a"});
        assert(session->stageAll(Batch{edit("a", true), edit("b", true)}));
        expect("two that go last, in the batch's order", {"test:c", "test:d", "test:a", "test:b"});
        assert(session->stageAll(Batch{edit("e", true), edit("a", true), edit("e", true)}));
        expect("one twice in a batch counts where it was named last", {"test:c", "test:d", "test:b", "test:a", "test:e"});
        assert(session->stageAll(Batch{edit("z", true, true), edit("b", true)}));
        expect("b stays ahead of what is written last", {"test:c", "test:d", "test:a", "test:e", "test:b", "test:z"});
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(finished, session);
        assert(finished.takeFirst().at(0).toMap().value("error").toString().isEmpty());
        assert((*applied == QStringList{"test:c", "test:d", "test:a", "test:e", "test:b", "test:z"}) && "and written in that order");
        registry.closeSession(id);

        // As stage() does, a batch notes which stick it is for where the
        // stick list did not know it yet when the page was opened.
        const auto identity = std::make_shared<QString>();
        EditSessionRegistry::setStickIdentityProbeForTesting(
            [identity](const QString &) { return EditSessionRegistry::ProbedIdentity{*identity, !identity->isEmpty()}; });
        session = registry.openSession(id, QStringLiteral("SAO"), seabass::gui::pathToQString(stick / "PIONEER"));
        *identity = QStringLiteral("X");
        assert(session->stageAll(Batch{edit("f", true)}));
        *identity = QStringLiteral("Y");
        QSignalSpy refused(session, &LibraryEditSession::saveFinished);
        session->save();
        waitForSave(refused, session);
        const QString why = refused.takeFirst().at(0).toMap().value("error").toString();
        if (!why.contains(QStringLiteral("another stick is there now"))) {
            std::cerr << "case 37, another stick: \"" << why.toStdString() << "\"" << std::endl;
            assert(false);
        }
        assert(!applied->contains(QStringLiteral("test:f")) && "nothing is written to it");
        session->discard();
        registry.closeSession(id);
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        fs::remove_all(stick);
        std::cout << "case 37 (#564: a batch is staged in the order one by one gives) OK" << std::endl;
    }

    // Case 38 (#564): an edit staged again goes last, but never behind the
    // delete or the rename of its playlist staged after it: those follow it,
    // with what relies on them. Nothing else changes its place.
    {
        const fs::path stick = scratch / "stage-again-names";
        fs::remove_all(stick);
        fs::create_directories(stick / "PIONEER");
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = QStringLiteral("lib-stage-again-names");
        LibraryEditSession *session =
            registry.openSession(id, QStringLiteral("SAN"), seabass::gui::pathToQString(stick / "PIONEER"));
        const auto named = [](const char *name) { return QStringLiteral("test:") + QLatin1String(name); };
        const auto edit = [&](const char *name, const char *playlist, const QStringList &keys = {}) {
            return std::make_unique<NamedChange>(named(name), QLatin1String(playlist), QStringList(), QStringList(), keys);
        };
        const auto gone = [&](const char *name, const char *playlist) {
            return std::make_unique<NamedChange>(named(name), QLatin1String(playlist),
                                                 QStringList{QLatin1String(playlist)}, QStringList());
        };
        const auto renamed = [&](const char *name, const char *from, const char *to, bool folder = false) {
            return std::make_unique<NamedChange>(named(name), QLatin1String(from), QStringList{QLatin1String(from)},
                                                 QStringList{QLatin1String(to)}, QStringList(), folder);
        };
        const auto made = [&](const char *name, const char *playlist) {
            return std::make_unique<NamedChange>(named(name), QLatin1String(playlist), QStringList(),
                                                 QStringList{QLatin1String(playlist)});
        };
        const auto stage = [&](std::unique_ptr<PendingChange> change) { assert(session->stage(std::move(change))); };
        const auto expect = [&](const char *what, const QStringList &order) {
            if (session->pendingIds() != QStringList(order).replaceInStrings(QRegularExpression(QStringLiteral("^")),
                                                                             QStringLiteral("test:"))) {
                std::cerr << "case 38, " << what << ": " << session->pendingIds().join(QLatin1Char(' ')).toStdString()
                          << std::endl;
                assert(false);
            }
        };
        for (const bool batch : {false, true}) {
            const auto again = [&](std::unique_ptr<PendingChange> change) {
                if (!batch) {
                    stage(std::move(change));
                    return;
                }
                std::vector<std::unique_ptr<PendingChange>> one;
                one.push_back(std::move(change));
                assert(session->stageAll(std::move(one)));
            };
            stage(edit("a", "P"));
            stage(edit("b", "Q"));
            stage(gone("delete P", "P"));
            stage(edit("c", "Q"));
            again(edit("b", "Q"));
            expect("nothing to follow it", {"a", "delete P", "c", "b"});
            again(edit("a", "P"));
            expect("its playlist's delete follows", {"c", "b", "a", "delete P"});
            session->discard();

            // Inside a folder that is renamed.
            stage(edit("a", "F/P"));
            stage(renamed("rename F", "F", "G", true));
            stage(edit("into G/P", "G/P"));
            stage(edit("b", "FF"));
            again(edit("a", "F/P"));
            expect("the folder's rename follows", {"b", "a", "rename F", "into G/P"});
            session->discard();

            // A rename, and all that is said by the new name.
            stage(made("make N", "N"));
            stage(edit("a", "P"));
            stage(renamed("rename P", "P", "R"));
            stage(edit("into R", "R"));
            stage(edit("b", "Q"));
            stage(edit("out of N", "N", {QStringLiteral("test:into R")}));
            stage(edit("into N", "N"));
            stage(gone("delete R", "R"));
            again(edit("a", "P"));
            expect("a chain of names", {"make N", "b", "a", "rename P", "into R", "out of N", "into N", "delete R"});
            session->discard();

            // Both halves of a move follow, though the add names nothing
            // that is renamed: a cancel between them lets the second land.
            stage(edit("y into F", "F"));
            stage(edit("y out of P", "P", {QStringLiteral("test:y into F")}));
            stage(renamed("rename P", "P", "R"));
            stage(edit("z into G", "G"));
            stage(edit("z out of R", "R", {QStringLiteral("test:z into G")}));
            again(edit("y into F", "F"));
            again(edit("y out of P", "P", {QStringLiteral("test:y into F")}));
            expect("a move goes whole", {"y into F", "y out of P", "rename P", "z into G", "z out of R"});
            session->discard();

            // Into one playlist, both: its own add stays ahead of it.
            stage(edit("y into G", "G"));
            stage(edit("y out of P", "P", {QStringLiteral("test:y into G")}));
            stage(renamed("rename P", "P", "R"));
            stage(edit("z into G", "G"));
            stage(edit("z out of R", "R", {QStringLiteral("test:z into G")}));
            again(edit("y into G", "G"));
            again(edit("y out of P", "P", {QStringLiteral("test:y into G")}));
            expect("not its own add", {"y into G", "y out of P", "rename P", "z into G", "z out of R"});
            session->discard();

            // A name that only reads as if it were inside.
            stage(edit("a", "Set"));
            stage(renamed("rename Set", "Set", "Old"));
            stage(made("make Set/2", "Set/2"));
            stage(edit("into Set/2", "Set/2"));
            stage(edit("into Old/2", "Old/2"));
            again(edit("a", "Set"));
            expect("a name with a slash", {"make Set/2", "into Set/2", "into Old/2", "a", "rename Set"});
            session->discard();

            // Deleted and made anew by its name: the delete is not of the
            // playlist it edits, and stays ahead.
            stage(gone("delete P", "P"));
            stage(made("make P", "P"));
            stage(edit("a", "P"));
            stage(edit("b", "Q"));
            again(edit("a", "P"));
            expect("the one ahead stays ahead", {"delete P", "make P", "b", "a"});
            session->discard();
        }

        // Several at once: what follows goes behind all of them.
        const auto again = [&](std::vector<std::unique_ptr<PendingChange>> changes) {
            assert(session->stageAll(std::move(changes)));
        };
        {
            stage(edit("y into G", "G"));
            stage(edit("y out of P", "P", {QStringLiteral("test:y into G")}));
            stage(gone("delete G", "G"));
            std::vector<std::unique_ptr<PendingChange>> move;
            move.push_back(edit("y into G", "G"));
            move.push_back(edit("y out of P", "P", {QStringLiteral("test:y into G")}));
            again(std::move(move));
            expect("both halves, then the delete", {"y into G", "y out of P", "delete G"});
            session->discard();
        }
        // One of them edits the playlist by the name another's rename gives it.
        for (const bool turned : {false, true}) {
            stage(edit("a", "P"));
            stage(edit("b", "Q"));
            stage(renamed("rename P", "P", "R"));
            stage(edit("c", "R"));
            stage(edit("d", "Q"));
            stage(gone("delete R", "R"));
            std::vector<std::unique_ptr<PendingChange>> two;
            two.push_back(turned ? edit("c", "R") : edit("a", "P"));
            two.push_back(turned ? edit("a", "P") : edit("c", "R"));
            again(std::move(two));
            expect("each behind the name it edits", {"b", "d", "a", "rename P", "c", "delete R"});
            session->discard();
        }
        // The first goes with the second's rename, and stays behind its add.
        {
            stage(edit("x out of X", "X"));
            stage(renamed("rename X", "X", "F"));
            stage(edit("y into F", "F"));
            stage(edit("y out of P", "P", {QStringLiteral("test:y into F")}));
            std::vector<std::unique_ptr<PendingChange>> two;
            two.push_back(edit("y out of P", "P", {QStringLiteral("test:y into F")}));
            two.push_back(edit("x out of X", "X"));
            again(std::move(two));
            expect("a unit goes whole", {"x out of X", "rename X", "y into F", "y out of P"});
            session->discard();
        }
        registry.closeSession(id);
        fs::remove_all(stick);
        std::cout << "case 38 (#564: a playlist's delete stays behind its edits) OK" << std::endl;
    }

    // Case 39 (#626): the sticks the open pages read. Another one at a
    // page's place is noticed, for a page under the one in front too, until
    // the page is closed; the same stick back is the page's again.
    {
        const auto at = std::make_shared<std::map<QString, QString>>();
        EditSessionRegistry::setStickIdentityProbeForTesting([at](const QString &root) {
            const auto it = at->find(root);
            return it == at->end() ? EditSessionRegistry::ProbedIdentity{}
                                   : EditSessionRegistry::ProbedIdentity{it->second, true};
        });
        EditSessionRegistry registry(lockStoreIn(locks));
        const fs::path mount = scratch / "swapped-626";
        const fs::path elsewhere = scratch / "swapped-626-elsewhere";
        fs::create_directories(mount / "PIONEER");
        fs::create_directories(mount / "Engine Library");
        fs::create_directories(elsewhere);
        const QString root = seabass::gui::pathToQString(mount);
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

        (*at)[root] = QStringLiteral("A");
        registry.setOpenPages(browseOnly);
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty());

        const QString here = registry.libraryIdForPath(pioneer);
        const QString there = QStringLiteral("lib-626-elsewhere");
        assert(!here.isEmpty() && registry.sessionFor(here) != nullptr);
        assert(registry.writeRefusalFor(here, pioneer, QString()).isEmpty());

        // Swapped, and never seen gone. The page listed again keeps A.
        (*at)[root] = QStringLiteral("B");
        registry.setOpenPages(browseOnly);
        assert(registry.anotherStickAt(pioneer) && registry.anotherStickAt(engine) && registry.anotherStickAt(root));
        assert(registry.swappedStick().value(QStringLiteral("label")).toString() == QLatin1String("MAIN"));
        assert(!registry.anotherStickAt(seabass::gui::pathToQString(elsewhere)));
        // Asked for now, by the page's path: no session, whoever asks, and
        // no direct write. Another stick's library is not concerned.
        assert(registry.sessionFor(registry.libraryIdForPath(pioneer)) == nullptr);
        assert(registry.sessionFor(registry.libraryIdForPath(engine)) == nullptr);
        assert(registry.sessionFor(there) != nullptr);
        assert(registry.writeRefusalFor(here, pioneer, QString()).contains(QStringLiteral("another stick is there now")));
        assert(registry.writeRefusalFor(there, seabass::gui::pathToQString(elsewhere), QString()).isEmpty());
        // Under a page of its own, opened on B.
        registry.setOpenPages(browseOnly + QVariantList{entry(&onTop, pioneer, "SPARE")});
        assert(registry.anotherStickAt(pioneer));
        assert(registry.swappedStick().value(QStringLiteral("label")).toString() == QLatin1String("MAIN"));
        assert(registry.sessionFor(here) == nullptr && "the page under it still has A's rows");

        // A pulled, or not to be told apart: not another one.
        at->clear();
        assert(!registry.anotherStickAt(pioneer));
        // A back, here and at another place, once the page opened on B is
        // closed: with A there, that one is on another stick.
        (*at)[root] = QStringLiteral("A");
        assert(registry.anotherStickAt(pioneer) && "the page on top has B's rows");
        registry.setOpenPages(browseOnly);
        assert(!registry.anotherStickAt(pioneer));
        assert(registry.sessionFor(here) != nullptr && "the same stick back works on");
        at->clear();
        (*at)[seabass::gui::pathToQString(elsewhere)] = QStringLiteral("A");
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty());

        // Back at the start page: B is a stick like any other.
        at->clear();
        (*at)[root] = QStringLiteral("B");
        assert(registry.anotherStickAt(pioneer));
        registry.setOpenPages({});
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty());
        assert(registry.sessionFor(here) != nullptr && "at once");
        registry.setOpenPages(browseOnly);
        assert(!registry.anotherStickAt(pioneer) && "a page opened on B");
        assert(registry.sessionFor(here) != nullptr);
        registry.setOpenPages({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        fs::remove_all(mount);
        fs::remove_all(elsewhere);
        std::cout << "case 39 (#626: another stick where an open page's was) OK" << std::endl;
    }

    // Case 40 (#626): an exact copy has the volume number of the stick it was
    // copied from, and so its library id. The USB serial tells the two apart,
    // for the open page and for the changes staged. Where one tells none, or
    // a stick has no number at all, nothing is refused.
    {
        const auto probed = std::make_shared<EditSessionRegistry::ProbedIdentity>();
        const auto atSecond = std::make_shared<EditSessionRegistry::ProbedIdentity>();
        EditSessionRegistry::setStickIdentityProbeForTesting([probed, atSecond](const QString &root) {
            return root.contains(QStringLiteral("copies-626-second")) ? *atSecond : *probed;
        });
        const auto stick = [](const char *serial) {
            return EditSessionRegistry::ProbedIdentity{QStringLiteral("5E96-EE7A"), true, QString::fromUtf8(serial)};
        };
        const fs::path mount = scratch / "copies-626";
        fs::remove_all(mount);
        fs::create_directories(mount / "PIONEER");
        const QString pioneer = seabass::gui::pathToQString(mount / "PIONEER");
        EditSessionRegistry registry(lockStoreIn(locks));
        QObject browse;
        const QVariantList pages{QVariantMap{{QStringLiteral("page"), QVariant::fromValue(&browse)},
                                             {QStringLiteral("path"), pioneer},
                                             {QStringLiteral("label"), QStringLiteral("MAIN")}}};
        *probed = stick("ONE");
        registry.setOpenPages(pages);
        const QString id = registry.libraryIdForPath(pioneer);
        LibraryEditSession *session = registry.openSession(id, QStringLiteral("MAIN"), pioneer);
        assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("test:one"))));
        assert(session->notTheStickReason().isEmpty() && !registry.anotherStickAt(pioneer));

        *probed = stick("TWO");
        assert(registry.anotherStickAt(pioneer) && "the page sees the copy");
        assert(registry.sessionFor(id) == nullptr);
        assert(session->notTheStickReason().contains(QStringLiteral("another stick is there now"))
               && "what was staged for the one is not saved onto its copy");
        assert(session->notTheStickReason().contains(QStringLiteral("your changes are kept"))
               && session->notTheStickReason().contains(QStringLiteral("the same card reader or adapter"))
               && session->pendingCount() == 1 && "a card in another reader comes to this too: nothing is lost");
        *probed = stick("");
        assert(!registry.anotherStickAt(pioneer) && session->notTheStickReason().isEmpty() && "no serial says nothing");
        *probed = {};
        assert(!registry.anotherStickAt(pioneer) && session->notTheStickReason().isEmpty() && "no number says nothing");
        *probed = stick("ONE");
        assert(!registry.anotherStickAt(pioneer) && session->notTheStickReason().isEmpty() && "the same one back");

        // The copy opened from the start page is edited as itself, not in
        // what is left of the first one's session.
        session->discard();
        registry.setOpenPages({});
        session->release();
        assert(session->refs() == 0 && registry.hasSession(id));
        *probed = stick("TWO");
        LibraryEditSession *second = registry.openSession(id, QStringLiteral("COPY"), pioneer);
        assert(second && second->notTheStickReason().isEmpty());
        assert(second->stage(std::make_unique<NoopChange>(QStringLiteral("test:two"))));
        second->discard();
        registry.closeSession(id);

        // Both in at once, and an idle session of the first one left.
        *probed = stick("ONE");
        *atSecond = stick("TWO");
        const fs::path mount2 = scratch / "copies-626-second";
        fs::create_directories(mount2 / "PIONEER");
        registry.openSession(id, QStringLiteral("MAIN"), pioneer)->release();
        LibraryEditSession *copy =
            registry.openSession(id, QStringLiteral("COPY"), seabass::gui::pathToQString(mount2 / "PIONEER"));
        assert(copy && copy->notTheStickReason().isEmpty() && "the copy's page is not refused");
        registry.closeSession(id);
        fs::remove_all(mount2);

        // Formatted by Seabass, from a page above this one: a new number, and
        // no other stick. Another one in its place still is.
        *probed = stick("ONE");
        registry.setOpenPages(pages);
        const seabass::application::StickIdentity was = registry.stickIdentityAt(registry.mountPointForPath(pioneer));
        *probed = {QStringLiteral("NEW-NUMBER"), true, QStringLiteral("ONE")};
        assert(registry.anotherStickAt(pioneer) && "not by Seabass: nobody can tell");
        registry.driveFormatted(was);
        assert(!registry.anotherStickAt(pioneer) && registry.swappedStick().isEmpty() && "formatted, the page goes on");
        *probed = {QStringLiteral("OTHER"), true, QStringLiteral("TWO")};
        assert(registry.anotherStickAt(pioneer) && "another one, by its serial");
        *probed = {QStringLiteral("NEW-NUMBER"), true, QStringLiteral("ONE")};
        registry.setOpenPages(pages);
        *probed = {QStringLiteral("OTHER"), true, QString()};
        registry.setOpenPages(pages);
        assert(registry.anotherStickAt(pioneer) && "the page is held to the new number from then on");
        registry.setOpenPages({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        fs::remove_all(mount);
        std::cout << "case 40 (#626: two copies with one volume number) OK" << std::endl;
    }

    // Case 41 (#628): a stick changed elsewhere while its page stayed open.
    // Only the page that read it before is old, until it reads again. What
    // Seabass wrote itself, and a stick back as it was, make no page old.
    {
        const fs::path mount = scratch / "old-rows-628";
        fs::remove_all(mount);
        fs::create_directories(mount / "PIONEER" / "rekordbox");
        const fs::path pdb = mount / "PIONEER" / "rekordbox" / "export.pdb";
        const auto write = [&pdb](const std::string &content) { std::ofstream(pdb, std::ios::binary) << content; };
        write("as the page read it");
        const QString root = seabass::gui::pathToQString(mount);
        const QString pioneer = seabass::gui::pathToQString(mount / "PIONEER");
        const auto at = std::make_shared<QString>(QStringLiteral("A"));
        EditSessionRegistry::setStickIdentityProbeForTesting(
            [at](const QString &) { return EditSessionRegistry::ProbedIdentity{*at, true}; });
        EditSessionRegistry registry(lockStoreIn(locks));
        const QString id = registry.libraryIdForPath(pioneer);
        QObject browse;
        QObject later;
        QObject track;  // shows what `browse` read
        const auto open = [&](const std::vector<QObject *> &pages) {
            QVariantList list;
            for (QObject *page : pages) {
                list.push_back(QVariantMap{{QStringLiteral("page"), QVariant::fromValue(page)},
                                           {QStringLiteral("path"), pioneer},
                                           {QStringLiteral("label"), QStringLiteral("MAIN")},
                                           {QStringLiteral("showsReadBelow"), page == &track}});
            }
            registry.setOpenPages(list);
        };
        const auto settled = [&registry] {
            const bool done = seabass::tests::waitUntil([&registry] { return registry.openPagesLookedAtForTesting(); });
            assert(done);
        };
        const auto pull = [&] { registry.onStickRemoved(id, QStringLiteral("MAIN")); };
        const auto back = [&](const QString &where) {
            registry.onStickReturned(id, QStringLiteral("strong"), where);
            settled();
        };
        QSignalSpy told(&registry, &EditSessionRegistry::oldRowsChanged);

        open({&browse});
        settled();
        pull();
        back(root);
        assert(!registry.rowsAreOld(&browse) && told.isEmpty() && "back as it was");

        pull();
        write("as a player left it");  // as long as before
        back(root);
        assert(registry.rowsAreOld(&browse) && told.count() == 1);
        open({&browse, &later});
        settled();
        assert(registry.rowsAreOld(&browse) && !registry.rowsAreOld(&later) && "that one read what is there now");
        pull();
        back(root);
        assert(registry.rowsAreOld(&browse) && told.count() == 1 && "still, and said once");
        registry.pageReadsAgain(&browse);
        settled();
        assert(!registry.rowsAreOld(&browse) && told.count() == 2);
        pull();
        back(root);
        assert(!registry.rowsAreOld(&browse) && "it has read that by now");

        // Written by Seabass: its pages follow that themselves.
        assert(!registry.enterDirectWrite(id, QStringLiteral("MAIN")).has_value());
        write("as Seabass wrote it, longer than before");
        registry.leaveDirectWrite(id);
        settled();
        pull();
        back(root);
        assert(!registry.rowsAreOld(&browse) && !registry.rowsAreOld(&later));

        // Another library's stick, and this one back at another place.
        pull();
        write("changed once more, at another place");
        registry.onStickReturned(QStringLiteral("lib-other"), QStringLiteral("strong"), root);
        settled();
        assert(!registry.rowsAreOld(&browse) && "not this stick");
        back(seabass::gui::pathToQString(scratch / "old-rows-628-elsewhere"));
        assert(!registry.rowsAreOld(&browse) && "the page's paths are not there");
        back(root);
        assert(registry.rowsAreOld(&browse) && registry.rowsAreOld(&later));

        // Closed, and a new one opened.
        open({});
        assert(!registry.rowsAreOld(&browse));
        open({&browse});
        settled();
        assert(!registry.rowsAreOld(&browse));

        const auto fresh = [&registry](QObject *page) { return !registry.rowsAreOld(page) && !registry.rowsMayBeOld(page); };
        const auto readAgain = [&](QObject *page) {
            registry.pageReadsAgain(page);
            settled();
            assert(fresh(page));
        };
        // A page that shows what the page under it read is as old as that.
        open({&browse, &track});
        settled();
        assert(fresh(&track));
        open({&browse});
        pull();
        write("a player's again");
        back(root);
        assert(registry.rowsAreOld(&browse));
        const auto toldBefore = told.count();
        open({&browse, &track});
        assert(registry.rowsAreOld(&track) && told.count() == toldBefore + 1 && "it shows that read, not one of now");
        settled();
        assert(registry.rowsAreOld(&track));
        open({&browse});
        readAgain(&browse);
        // Opened while the one under it is still being compared.
        pull();
        write("a player's, once more");
        registry.onStickReturned(id, QStringLiteral("strong"), root);
        open({&browse, &track});
        settled();
        assert(registry.rowsAreOld(&browse) && registry.rowsAreOld(&track));
        open({&browse});
        readAgain(&browse);

        // Written by Seabass at the return, before the stick was compared:
        // what the player changed beside that is still said.
        pull();
        write("a player's, beside ours");
        registry.onStickReturned(id, QStringLiteral("strong"), root);
        assert(!registry.enterDirectWrite(id, QStringLiteral("MAIN")).has_value());
        registry.leaveDirectWrite(id);
        settled();
        assert(!fresh(&browse) && "not taken for what the page read");
        assert(registry.rowsMayBeOld(&browse) && !registry.rowsAreOld(&browse) && "nobody can tell any more");
        readAgain(&browse);

        // Pulled before it was stamped: the page's first, and after our write.
        open({});
        open({&browse});
        pull();
        write("a player's, and no stamp to compare with");
        back(root);
        assert(registry.rowsMayBeOld(&browse) && "not silent");
        pull();
        back(root);
        assert(registry.rowsMayBeOld(&browse) && "nor after a later trip");
        readAgain(&browse);
        assert(!registry.enterDirectWrite(id, QStringLiteral("MAIN")).has_value());
        write("ours, and out at once");
        registry.leaveDirectWrite(id);
        pull();
        back(root);
        assert(!registry.rowsAreOld(&browse) && "our own write is not said to be another's");
        assert(registry.rowsMayBeOld(&browse));
        readAgain(&browse);

        // The page began to read again before the return was heard of here.
        pull();
        write("read by the page already");
        registry.pageReadsAgain(&browse);
        back(root);
        assert(fresh(&browse));
        pull();
        write("and changed after that");
        back(root);
        assert(registry.rowsAreOld(&browse) && "compared with what it read then");
        readAgain(&browse);

        // A save or an eject is not held up: the stamp waits for it.
        {
            auto writing = seabass::application::PrefetchRegistry::instance().beginWrite(seabass::pathToUtf8(mount));
            assert(writing.clear());
            registry.pageReadsAgain(&browse);
            assert(!seabass::tests::waitUntil([&registry] { return registry.openPagesLookedAtForTesting(); }, 300));
        }
        settled();

        // Another second stick picked on the page: the line about the one it
        // no longer reads goes, and is told.
        const fs::path second = scratch / "old-rows-628-second";
        fs::remove_all(second);
        fs::create_directories(second / "PIONEER");
        const auto entryAt = [&browse](const QString &path) {
            return QVariantMap{{QStringLiteral("page"), QVariant::fromValue(&browse)}, {QStringLiteral("path"), path}};
        };
        const QString secondPioneer = seabass::gui::pathToQString(second / "PIONEER");
        registry.setOpenPages({entryAt(secondPioneer), entryAt(pioneer)});
        settled();
        pull();
        write("a player's, on the stick picked first");
        back(root);
        assert(registry.rowsAreOld(&browse));
        const auto toldOfFirst = told.count();
        registry.setOpenPages({entryAt(secondPioneer)});
        assert(fresh(&browse) && told.count() == toldOfFirst + 1 && "said, or the line stays");
        settled();
        assert(told.count() == toldOfFirst + 1);
        open({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        fs::remove_all(mount);
        fs::remove_all(second);
        std::cout << "case 41 (#628: a page whose stick was changed elsewhere) OK" << std::endl;
    }

    std::cout << "edit_session_registry_test: all cases passed\n";
    return 0;
}
