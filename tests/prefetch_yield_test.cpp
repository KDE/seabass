// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Background prefetches give way to a save (#229). On Windows a file
// another handle has open cannot be replaced, and the catalog read a save
// started in the background made the Undo right after it fail. Linux lets
// the replace through, so this does not look for the sharing violation:
// it looks at the order. The stand-in reader below records when it has
// the stick's files open and when it lets go, and the staged change
// records when it replaces them. The rule: a save stops the prefetch on
// its stick and replaces nothing until the prefetch has let go; one asked
// for while the save runs starts once it is over; a prefetch that cannot
// stop at once (a stand-in for load_database(), which no token
// interrupts) is waited for, the page says so, and Cancel ends the wait
// with nothing changed. A stick pulled while the save waits is waited for
// instead of the read stuck on it: the same stick back, checked, and the
// save carries on; anything else, and it ends with nothing changed.
//
// Then what the review of the first version found (11 to 17): another
// stick back at the place, the write lock over a remount, Discard after a
// second pull, the hot-journal rule, the engine-update read, a closed
// folder library, catalog paths ending in a separator.
//
// Run with the fixture folder; a case number after it runs that case
// alone.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/prefetch_registry.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "gui/edit/carry_on_check.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::LibraryEditSession;
using seabass::infrastructure::local::FileLibraryEditLockStore;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace
{

// What happened, in order, across every thread.
class Events
{
public:
    void add(const std::string &event)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_events.push_back(event);
        }
        m_cv.notify_all();
    }
    std::vector<std::string> all()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_events;
    }
    void clear()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_events.clear();
    }
    int count(const std::string &event)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<int>(std::count(m_events.begin(), m_events.end(), event));
    }
    // Index of the first `event` at or after `from`, or -1.
    int indexOf(const std::string &event, int from = 0)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (int i = from; i < static_cast<int>(m_events.size()); ++i) {
            if (m_events[i] == event) {
                return i;
            }
        }
        return -1;
    }
    bool waitFor(const std::string &event, int times = 1, std::chrono::milliseconds limit = seabass::tests::HangLimit)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, limit, [&] {
            return std::count(m_events.begin(), m_events.end(), event) >= times;
        });
    }
    void print()
    {
        for (const std::string &event : all()) {
            std::cerr << "  " << event << "\n";
        }
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::vector<std::string> m_events;
};

// How the next read the stand-in makes behaves.
enum class Reader {
    Quick,     // opens, reads, closes
    Stoppable, // holds the files until its token is set, as a reader that checks it per track
    Stubborn,  // holds them until the test lets go, whatever the token says (load_database())
};

struct Stand
{
    Events events;
    std::mutex mutex;
    std::condition_variable cv;
    Reader next = Reader::Quick;
    bool letGo = false;
    std::atomic<bool> sawCancel{false};
    std::function<void()> readsOn;  // a Stubborn read, once let go

    void setNext(Reader reader)
    {
        std::lock_guard<std::mutex> lock(mutex);
        next = reader;
        letGo = false;
    }
    void release()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            letGo = true;
        }
        cv.notify_all();
    }

    // The catalog cache's stage: one read of the catalog's files.
    void read(const std::string &what, const seabass::application::CancellationToken &cancel)
    {
        Reader reader;
        {
            std::lock_guard<std::mutex> lock(mutex);
            reader = next;
            next = Reader::Quick;  // the rest of this pass, and a rerun, read at once
        }
        events.add("open " + what);
        if (reader == Reader::Stoppable) {
            // A reader's per-track check.
            while (!cancel.cancelled()) {
                std::this_thread::sleep_for(1ms);
            }
        } else if (reader == Reader::Stubborn) {
            std::unique_lock<std::mutex> lock(mutex);
            cv.wait(lock, [this] { return letGo; });
            lock.unlock();
            if (readsOn) {
                readsOn();
            }
        }
        if (cancel.cancelled()) {
            sawCancel = true;
        }
        events.add("close " + what);
        cancel.throwIfCancelled();
    }
};

// Staged on the session: records the moment it replaces the stick's
// files, and can do something first (ask for a prefetch, wait a little).
class ReplaceChange : public seabass::gui::PendingChange
{
public:
    ReplaceChange(Events &events, std::function<void()> before = {}, QString id = QStringLiteral("test:replace"),
                  std::vector<std::string> writes = {})
        : m_events(events), m_before(std::move(before)), m_id(std::move(id)), m_writes(std::move(writes))
    {
    }
    // The files it says it will overwrite, as a cue change names a
    // track's analysis files.
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &) const override
    {
        std::vector<seabass::gui::BackupTarget> targets;
        for (const std::string &file : m_writes) {
            targets.push_back({file, "test"});
        }
        return targets;
    }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("replace"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        if (m_before) {
            m_before();
        }
        m_events.add("replace");
        return seabass::gui::ChangeOutcome::success();
    }

private:
    Events &m_events;
    std::function<void()> m_before;
    QString m_id;
    std::vector<std::string> m_writes;
};

// Cancelled once the undo copy is made and before the first change.
class CancelledChange : public ReplaceChange
{
public:
    using ReplaceChange::ReplaceChange;
    void beforeSave(seabass::gui::SaveContext &ctx) override
    {
        seabass::application::CancellationToken token = ctx.cancel();
        token.cancel();
    }
};

bool waitForLabel(LibraryEditSession *session, const QString &part, int ms = seabass::tests::HangLimitMs)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!session->writeLabel().contains(part)) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        QSignalSpy changed(session, &LibraryEditSession::writeProgressChanged);
        changed.wait(200);
    }
    return true;
}

QVariantMap saveAndWait(LibraryEditSession *session, int ms = seabass::tests::HangLimitMs)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    if (finished.count() == 0) {
        finished.wait(ms);
    }
    assert(finished.count() == 1);
    return finished.takeFirst().at(0).toMap();
}

const QString Waiting = QStringLiteral("Waiting for Seabass to finish reading");

}  // namespace

int main(int argc, char **argv)
{
    seabass::testing::everyScratchFolderIsAStick();
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_prefetch_yield_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    // The fixture stick, so the check before a carry-on reads real
    // catalogs: rekordbox's export.pdb and analysis files, Engine's m.db.
    assert(argc > 1 && "the fixture folder (tests/fixtures/anonymized_library)");
    const fs::path fixture = argv[1];
    const std::string only = argc > 2 ? argv[2] : "";
    const auto wanted = [&only](const char *which) { return only.empty() || only == which; };
    const fs::path stick = scratch / "stick";
    const fs::path pioneer = stick / "PIONEER";
    fs::create_directories(stick);
    fs::copy(fixture / "rekordbox", pioneer, fs::copy_options::recursive);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const std::string catalog = seabass::pathToUtf8(pioneer);

    Stand stand;
    LibraryCatalogCache cache(
        [&stand](LibraryCatalogCache::Detail, const std::string &format, const std::string &,
                 std::vector<seabass::domain::Track> &, LibraryCatalogCache::StageNotes &,
                 seabass::application::ProgressReporter &, seabass::application::CancellationToken cancel) {
            stand.read(format, cancel);
        },
        [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; });

    // The stick's strong identity, as the stick list would have it: what
    // the session takes when it opens, and what a save that waits for its
    // pulled stick compares the one that comes back with.
    const QString stickQ = seabass::gui::pathToQString(stick);
    QString stickThere = QStringLiteral("uuid-E");
    EditSessionRegistry::setStickIdentityProbeForTesting([&](const QString &root) {
        return seabass::application::pathIsAtOrUnder(root.toStdString(), stickQ.toStdString())
                   ? EditSessionRegistry::ProbedIdentity{stickThere, true}
                   : EditSessionRegistry::ProbedIdentity{};
    });
    EditSessionRegistry registry(std::make_unique<FileLibraryEditLockStore>(scratch / "locks"));
    seabass::gui::MediaController media;
    registry.setMediaController(&media);
    LibraryEditSession *session =
        registry.openSession(QStringLiteral("lib-229"), QStringLiteral("E"), seabass::gui::pathToQString(pioneer),
                             seabass::gui::pathToQString(stick / "Engine Library"));
    assert(session != nullptr);

    // A prefetch that stopped before its stage finished leaves nothing
    // cached, so asking again reads again; invalidating keeps each case's
    // prefetch a real read whatever the case before left in the cache.
    const auto freshPrefetch = [&](Reader reader) {
        cache.waitUntilPrefetchIdle();
        cache.invalidate("rekordbox", catalog);
        stand.events.clear();
        stand.sawCancel = false;
        stand.setNext(reader);
        cache.prefetch("rekordbox", catalog);
        const bool opened = stand.events.waitFor("open rekordbox");
        assert(opened && "the prefetch started");
        (void)opened;
    };

    // Case 1: a save stops the prefetch reading its stick, and replaces
    // the files only once the prefetch has closed them; then the prefetch
    // reads the stick again, as it is after the save.
    if (wanted("1")) {
        freshPrefetch(Reader::Stoppable);
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        const QVariantMap summary = saveAndWait(session);
        const int close = stand.events.indexOf("close rekordbox");
        const int replace = stand.events.indexOf("replace");
        if (!(close >= 0 && replace > close)) {
            std::cerr << "case 1: the save replaced the files while the prefetch had them open:\n";
            stand.events.print();
        }
        assert(close >= 0 && replace > close && "closed before the replace");
        assert(stand.sawCancel && "the prefetch was told to stop");
        assert(summary.value("error").toString().isEmpty());
        assert(summary.value("written").toInt() == 1);
        const bool reran = stand.events.waitFor("open rekordbox", 2);
        assert(reran && stand.events.indexOf("open rekordbox", replace) > replace && "it read the stick again after");
        (void)reran;
        std::cout << "case 1 (a save stops the prefetch on its stick and replaces once it has let go; it reruns after) OK\n";
    }

    // Case 2: a prefetch asked for while the save runs starts after it.
    if (wanted("2")) {
        cache.waitUntilPrefetchIdle();
        cache.invalidate("rekordbox", catalog);
        stand.events.clear();
        stand.setNext(Reader::Quick);
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events, [&] {
            cache.prefetch("rekordbox", catalog);
            stand.events.add("asked");
            // Time enough for a prefetch let through to open the files.
            std::this_thread::sleep_for(300ms);
        })));
        const QVariantMap summary = saveAndWait(session);
        assert(summary.value("error").toString().isEmpty());
        const bool ran = stand.events.waitFor("open rekordbox");
        const int replace = stand.events.indexOf("replace");
        const int open = stand.events.indexOf("open rekordbox");
        if (!(ran && replace >= 0 && open > replace)) {
            std::cerr << "case 2: the prefetch asked for during the save did not wait for it:\n";
            stand.events.print();
        }
        assert(ran && replace >= 0 && open > replace && "deferred until the save was over, then run");
        (void)ran;
        std::cout << "case 2 (a prefetch asked for during the save starts once it is over) OK\n";
    }

    // Case 3: a prefetch that cannot stop at once (inside a call no token
    // interrupts) is waited for: the save says so, writes nothing while
    // the files are open, and finishes normally once it lets go.
    if (wanted("3")) {
        freshPrefetch(Reader::Stubborn);
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        const bool shown = waitForLabel(session, Waiting);
        if (!shown) {
            std::cerr << "case 3: the save never said it was waiting (label \"" << session->writeLabel().toStdString()
                      << "\"):\n";
            stand.events.print();
        }
        assert(shown && "the page says what the save waits for");
        assert(session->writeLabel().contains(QStringLiteral("USB Stick E")));
        assert(stand.events.count("replace") == 0 && finished.count() == 0 && "nothing replaced while it waits");
        stand.release();
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty());
        assert(summary.value("written").toInt() == 1);
        assert(stand.events.indexOf("replace") > stand.events.indexOf("close rekordbox"));
        std::cout << "case 3 (a prefetch that cannot stop at once is waited for, shown, and the save completes) OK\n";
    }

    // Case 4: Cancel while the save waits ends it at once, with nothing
    // written and the change still staged.
    if (wanted("4")) {
        freshPrefetch(Reader::Stubborn);
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(waitForLabel(session, Waiting));
        session->cancelWrite();
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        if (finished.count() != 1) {
            std::cerr << "case 4: Cancel did not end the waiting save\n";
        }
        assert(finished.count() == 1 && "ended while the prefetch still holds the files");
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("cancelled").toBool());
        assert(summary.value("written").toInt() == 0);
        assert(stand.events.count("replace") == 0);
        assert(session->pendingCount() == 1 && "nothing lost: still staged");
        stand.release();
        session->discard();
        std::cout << "case 4 (Cancel ends the wait with nothing written) OK\n";
    }

    // The stick pulled while a save waits on a prefetch stuck reading it,
    // as MediaController::detect() reports it: StickEvents first, then
    // the edit session registry.
    const auto pull = [&] {
        seabass::gui::StickEvents::instance().announceStickGone(stickQ);
        emit media.stickRemoved(QStringLiteral("lib-229"), QStringLiteral("E"));
    };
    // `strength` as the stick list matched it with the stick that went;
    // `id` the strong identity of what is there now.
    const auto plugBackAs = [&](const QString &strength, const QString &id) {
        stickThere = id;
        seabass::gui::StickEvents::instance().announceStickBack(stickQ, strength, id);
        emit media.stickReturned(QStringLiteral("lib-229"), strength, stickQ);
    };
    const auto plugBack = [&](const QString &strength) {
        plugBackAs(strength, strength == QLatin1String("weak") ? QString() : QStringLiteral("uuid-E"));
    };
    const QString Removed = QStringLiteral("USB Stick E was removed. Nothing was changed.");
    // A save of one change, waiting on a stuck prefetch, its stick pulled.
    const auto pulledWhileWaitingWith = [&](QSignalSpy &finished, const std::function<void()> &stageChanges) {
        freshPrefetch(Reader::Stubborn);
        stageChanges();
        session->save();
        assert(waitForLabel(session, Waiting));
        pull();
        const bool said = waitForLabel(session, Removed);
        if (!said) {
            std::cerr << "the save did not say the stick was removed (label \"" << session->writeLabel().toStdString()
                      << "\")\n";
        }
        assert(said);
        assert(registry.stickRemovedSession() == session && "the stick removed notice is up");
        // Waits for the stick, not for the read stuck on the dead device.
        QSignalSpy(session, &LibraryEditSession::writeProgressChanged).wait(300);
        assert(finished.count() == 0 && stand.events.count("replace") == 0);
    };
    const auto pulledWhileWaiting = [&](QSignalSpy &finished) {
        pulledWhileWaitingWith(finished, [&] { assert(session->stage(std::make_unique<ReplaceChange>(stand.events))); });
    };

    // Case 5: the same stick comes back (its hardware identity): the
    // notice closes by itself, the stick is checked, and the save carries
    // on and lands, without being asked again. The read that was stuck on
    // the dead device is not waited for; once it ends, the prefetch reads
    // the stick again.
    if (wanted("5")) {
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaiting(finished);
        plugBack(QStringLiteral("hardware"));
        assert(registry.stickRemovedSession() == nullptr && "the notice closed by itself");
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1 && "carried on while the stuck read still hangs");
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        if (!summary.value("error").toString().isEmpty()) {
            std::cerr << "case 5: the save said \"" << summary.value("error").toString().toStdString() << "\"\n";
        }
        assert(summary.value("error").toString().isEmpty());
        assert(summary.value("written").toInt() == 1);
        assert(stand.events.count("replace") == 1);
        assert(stand.events.count("close rekordbox") == 0 && "the stuck read was not waited for");
        stand.release();
        const bool reran = stand.events.waitFor("open rekordbox", 2);
        assert(reran && "the prefetch read the stick again");
        (void)reran;
        std::cout << "case 5 (pulled during the wait, the same stick back: checked, and the save carries on) OK\n";
    }

    // Case 6: what comes back cannot be told apart from another stick
    // (only its label and size match): no carry-on; the save ends with
    // nothing changed and the change still staged. Once the stick is
    // verified, the same save goes through.
    if (wanted("6")) {
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaiting(finished);
        plugBack(QStringLiteral("weak"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        const QString error = summary.value("error").toString();
        if (!error.contains(QStringLiteral("USB Stick E was removed; nothing was changed"))) {
            std::cerr << "case 6: the save said \"" << error.toStdString() << "\"\n";
        }
        assert(error.contains(QStringLiteral("USB Stick E was removed; nothing was changed")));
        assert(summary.value("written").toInt() == 0);
        assert(stand.events.count("replace") == 0);
        assert(session->pendingCount() == 1 && "still staged");
        stand.release();
        cache.waitUntilPrefetchIdle();
        plugBack(QStringLiteral("hardware"));
        registry.acknowledgeStickReturned();
        const QVariantMap retry = saveAndWait(session);
        if (!retry.value("error").toString().isEmpty()) {
            std::cerr << "case 6: the retry said \"" << retry.value("error").toString().toStdString() << "\"\n";
        }
        assert(retry.value("error").toString().isEmpty() && retry.value("written").toInt() == 1);
        std::cout << "case 6 (an unverified stick back: no carry-on, nothing changed; verified, the save goes through) OK\n";
    }

    // Case 7: the same stick comes back with its Engine database damaged:
    // no carry-on, and the save says what it found and where to go.
    if (wanted("7")) {
        const fs::path database = stick / "Engine Library" / "Database2" / "m.db";
        const fs::path kept = scratch / "m.db.kept";
        fs::copy_file(database, kept, fs::copy_options::overwrite_existing);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaiting(finished);
        {
            // Pages past the header overwritten, as a pull mid-write can.
            std::fstream damage(database, std::ios::in | std::ios::out | std::ios::binary);
            damage.seekp(4096);
            const std::string junk(8192, '\x5a');
            damage.write(junk.data(), static_cast<std::streamsize>(junk.size()));
        }
        plugBack(QStringLiteral("hardware"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        const QString error = summary.value("error").toString();
        std::cout << "case 7: the save said \"" << error.toStdString() << "\"\n";
        assert(error.contains(QStringLiteral("USB Stick E was removed and is back, but m.db failed SQLite's quick check")));
        assert(error.contains(QStringLiteral("Nothing was changed. Run Check and Repair on the stick, or restore it from a backup.")));
        assert(summary.value("written").toInt() == 0);
        assert(stand.events.count("replace") == 0);
        assert(session->pendingCount() == 1);
        stand.release();
        fs::copy_file(kept, database, fs::copy_options::overwrite_existing);
        const QVariantMap retry = saveAndWait(session);
        assert(retry.value("error").toString().isEmpty() && retry.value("written").toInt() == 1);
        std::cout << "case 7 (the same stick back with a damaged database: no carry-on, says what it found) OK\n";
    }

    // Case 8: Discard Changes on the notice while the save waits for the
    // stick: the save stops having written nothing, and the changes go.
    if (wanted("8")) {
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaiting(finished);
        session->discard();
        registry.acknowledgeStickReturned();
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        assert(stand.events.count("replace") == 0);
        assert(session->pendingCount() == 0 && "discarded once the save stopped");
        // Its end says so: the changes go only after it (Save on quit
        // must not call them still staged).
        assert(finished.takeFirst().at(0).toMap().value("discarded").toBool() && "the save's end says they were discarded");
        stand.release();
        plugBack(QStringLiteral("hardware"));
        std::cout << "case 8 (Discard Changes while the save waits for its stick: nothing written, changes gone) OK\n";
    }

    // Case 9: a read the user asked for is not a prefetch: the save does
    // not stop it. This is the rule of the other systems, where a save does
    // not wait for the user's reads; on Windows it does (readsHoldUpWrites()
    // is on there, case 18 covers that), so it is switched off here.
    if (wanted("9")) {
        const bool readsHoldUpWrites = seabass::application::PrefetchRegistry::readsHoldUpWrites();
        seabass::application::PrefetchRegistry::setReadsHoldUpWritesForTesting(false);
        cache.waitUntilPrefetchIdle();
        cache.invalidate("rekordbox", catalog);
        stand.events.clear();
        stand.sawCancel = false;
        stand.setNext(Reader::Stubborn);
        seabass::application::CancellationToken userToken;
        std::thread user([&] {
            try {
                cache.tracksFor("rekordbox", catalog, LibraryCatalogCache::Detail::Tracks,
                                seabass::application::NullProgressReporter::instance(), userToken);
            } catch (...) {
            }
        });
        assert(stand.events.waitFor("open rekordbox"));
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        const QVariantMap summary = saveAndWait(session);
        assert(summary.value("error").toString().isEmpty());
        assert(!userToken.cancelled() && !stand.sawCancel && "the user's read was left alone");
        stand.release();
        user.join();
        seabass::application::PrefetchRegistry::setReadsHoldUpWritesForTesting(readsHoldUpWrites);
        std::cout << "case 9 (a read the user asked for is not stopped by a save) OK\n";
    }

    // Case 10: the check before a carry-on, on the whole fixture stick,
    // clean, and how long it takes.
    if (wanted("10")) {
        const auto started = std::chrono::steady_clock::now();
        const std::vector<std::string> found = seabass::gui::stickProblemsBeforeCarryingOn(
            seabass::pathToUtf8(pioneer), seabass::pathToUtf8(stick / "Engine Library"));
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        for (const std::string &problem : found) {
            std::cerr << "case 10: found " << problem << "\n";
        }
        assert(found.empty());
        std::cout << "case 10 (the carry-on check finds the fixture stick clean, in " << took.count() << " ms) OK\n";
    }

    // Case 11 (review 1): another stick comes back at the place, one the
    // stick list matched as a return (it had awaited it too) with a
    // hardware identity: it is not this save's stick, and nothing is
    // written to it.
    if (wanted("11")) {
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaiting(finished);
        plugBackAs(QStringLiteral("hardware"), QStringLiteral("uuid-OTHER"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        if (finished.count() != 1 || stand.events.count("replace") != 0) {
            std::cerr << "case 11: another stick at the place was written (or the save never ended)\n";
            stand.events.print();
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().contains(QStringLiteral("nothing was changed")));
        assert(summary.value("written").toInt() == 0 && stand.events.count("replace") == 0);
        stand.release();
        cache.waitUntilPrefetchIdle();
        // The right stick back: as case 6, nothing left over.
        pull();
        plugBack(QStringLiteral("hardware"));
        registry.acknowledgeStickReturned();
        session->discard();
        std::cout << "case 11 (another stick back at the place: nothing written to it) OK\n";
    }

    // Case 12 (review 2): the write lock taken before the wait was on the
    // filesystem that went. Here the OS lock behind it is let go of while
    // the save waits, standing for a lock on a filesystem that is gone,
    // which keeps nobody out on the one that comes back; the save's lock
    // object stays, holding nothing. A second task taking the lock while
    // the save writes after the return is refused only if the save took
    // the lock again on the filesystem that came back. This deleted the
    // held lock file instead, which Windows refuses to do (#229).
    if (wanted("12")) {
        const std::string lockDir = seabass::infrastructure::backup::backupDirForCatalogPath(catalog);
        std::atomic<int> secondGotIt{-1};
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaitingWith(finished, [&] {
            assert(session->stage(std::make_unique<ReplaceChange>(stand.events, [&] {
                try {
                    auto second = seabass::infrastructure::backup::acquireStickLocks({lockDir});
                    secondGotIt = 1;
                } catch (const seabass::infrastructure::backup::StickBusyError &) {
                    secondGotIt = 0;
                }
            })));
        });
        // Exactly the save's lock: with none let go of, the save's own lock
        // would keep the second task out whether it took it again or not.
        const std::size_t dropped = seabass::infrastructure::backup::StickWriteLock::dropHeldLocksForTesting();
        if (dropped != 1) {
            std::cerr << "case 12: " << dropped << " stick locks were let go of, not the save's one" << std::endl;
        }
        assert(dropped == 1 && "the save's lock, and only it, is let go of");
        plugBack(QStringLiteral("hardware"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1);
        if (secondGotIt != 0) {
            std::cerr << "case 12: a second task took the stick lock while the save wrote after the return\n";
        }
        assert(secondGotIt == 0 && "the save holds the lock of the filesystem that came back");
        stand.release();
        cache.waitUntilPrefetchIdle();
        std::cout << "case 12 (after the return the save holds the stick lock again) OK\n";
    }

    // Case 24: the save was handed its lock by a caller that writes after
    // it (an import that copied its files ahead), and the stick was
    // pulled and came back. The lock taken again on the stick that came
    // back goes back to that caller, which holds it until it lets go:
    // nobody writes in between.
    if (wanted("24")) {
        using seabass::infrastructure::backup::StickWriteLock;
        const std::string lockDir = seabass::infrastructure::backup::backupDirForCatalogPath(catalog);
        auto held = std::make_shared<std::vector<std::unique_ptr<StickWriteLock>>>();
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaitingWith(finished, [&] {
            *held = seabass::infrastructure::backup::acquireStickLocks({lockDir});
            session->setHeldStickLocks(held);
            assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        });
        plugBack(QStringLiteral("hardware"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1);
        const auto lockFree = [&] {
            try {
                auto other = seabass::infrastructure::backup::acquireStickLocks({lockDir});
                return true;
            } catch (const seabass::infrastructure::backup::StickBusyError &) {
                return false;
            }
        };
        if (held->empty()) {
            std::cerr << "case 24: the lock taken again after the return was not handed back\n";
        }
        assert(!held->empty() && "the caller holds the lock taken again");
        assert(!lockFree() && "nobody else takes the stick before the caller lets go");
        held.reset();
        assert(lockFree() && "let go of with the caller's hold");
        stand.release();
        cache.waitUntilPrefetchIdle();
        std::cout << "case 24 (a lock handed to the save is handed back after the stick returned) OK\n";
    }

    // Case 25: the stick comes back, and another task took its write lock
    // meanwhile: the save writes nothing and says the stick is held
    // (stickBusy), as the first lock attempt does, so a caller that waits
    // for the lock to come free (an import's Save owed) knows it.
    if (wanted("25")) {
        const std::string lockDir = seabass::infrastructure::backup::backupDirForCatalogPath(catalog);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaiting(finished);
        const std::size_t dropped = seabass::infrastructure::backup::StickWriteLock::dropHeldLocksForTesting();
        assert(dropped == 1 && "the save's lock, and only it, is let go of");
        auto other = seabass::infrastructure::backup::acquireStickLocks({lockDir});
        plugBack(QStringLiteral("hardware"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        std::cout << "case 25: the save said \"" << summary.value("error").toString().toStdString()
                  << "\", stickBusy " << summary.value("stickBusy").toBool() << "\n";
        assert(summary.value("error").toString().contains(QStringLiteral("another Seabass task is writing it now")));
        assert(summary.value("written").toInt() == 0 && stand.events.count("replace") == 0);
        if (!summary.value("stickBusy").toBool()) {
            std::cerr << "case 25: the lock found held after the return was not said as stickBusy\n";
        }
        assert(summary.value("stickBusy").toBool());
        other.clear();
        stand.release();
        cache.waitUntilPrefetchIdle();
        session->discard();
        std::cout << "case 25 (the lock held by another task after the return is said as stickBusy) OK\n";
    }

    // Case 13 (review 5): the save carried on and is writing when the
    // stick is pulled a second time; Discard Changes on that notice does
    // not stop a save that has already written.
    if (wanted("13")) {
        std::mutex gate;
        std::condition_variable gateCv;
        bool open = false;
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaitingWith(finished, [&] {
            assert(session->stage(std::make_unique<ReplaceChange>(
                stand.events,
                [&] {
                    stand.events.add("writing");
                    std::unique_lock<std::mutex> lock(gate);
                    gateCv.wait(lock, [&] { return open; });
                },
                QStringLiteral("test:replace-1"))));
            assert(session->stage(std::make_unique<ReplaceChange>(stand.events, std::function<void()>(),
                                                                  QStringLiteral("test:replace-2"))));
        });
        plugBack(QStringLiteral("hardware"));
        assert(stand.events.waitFor("writing"));
        pull();
        session->discard();
        // Back while the save still writes: this return is not one the
        // save waited for, so the notice stays for the user to close.
        plugBack(QStringLiteral("hardware"));
        if (registry.stickRemovedSession() != session) {
            std::cerr << "case 13: the notice of the second pull closed by itself\n";
        }
        assert(registry.stickRemovedSession() == session);
        {
            std::lock_guard<std::mutex> lock(gate);
            open = true;
        }
        gateCv.notify_all();
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        if (summary.value("written").toInt() != 2) {
            std::cerr << "case 13: the save wrote " << summary.value("written").toInt() << " of 2, cancelled "
                      << summary.value("cancelled").toBool() << "\n";
        }
        assert(summary.value("written").toInt() == 2 && !summary.value("cancelled").toBool());
        stand.release();
        cache.waitUntilPrefetchIdle();
        plugBack(QStringLiteral("hardware"));
        registry.acknowledgeStickReturned();
        std::cout << "case 13 (Discard after a second pull leaves a save that is writing alone) OK\n";
    }

    // Case 14 (review 9): a journal SQLite does not call hot is no
    // leftover: journal_mode=PERSIST keeps one after every commit with
    // its header zeroed. One with a header is.
    if (wanted("14")) {
        const fs::path journal = stick / "Engine Library" / "Database2" / "m.db-journal";
        {
            std::ofstream out(journal, std::ios::binary);
            const std::string zeroed(512, '\0');
            out.write(zeroed.data(), static_cast<std::streamsize>(zeroed.size()));
        }
        const auto problems = [&] {
            return seabass::gui::stickProblemsBeforeCarryingOn(seabass::pathToUtf8(pioneer),
                                                               seabass::pathToUtf8(stick / "Engine Library"));
        };
        const std::vector<std::string> persisted = problems();
        for (const std::string &problem : persisted) {
            std::cerr << "case 14: a zeroed journal was called " << problem << "\n";
        }
        assert(persisted.empty());
        {
            std::fstream header(journal, std::ios::in | std::ios::out | std::ios::binary);
            const unsigned char magic[8] = {0xd9, 0xd5, 0x05, 0xf9, 0x20, 0xa1, 0x63, 0xd7};
            header.write(reinterpret_cast<const char *>(magic), sizeof magic);
        }
        const std::vector<std::string> hot = problems();
        assert(hot.size() == 1 && hot.front().find("m.db-journal") != std::string::npos);
        fs::remove(journal);
        std::cout << "case 14 (only a hot journal counts as an unfinished write) OK\n";
    }

    // Cases 18 and 19 (Sebastian, after the review): the same stick back,
    // but written elsewhere while it was away: nothing is written. Case 5
    // is the other half: unchanged, it carries on.
    const fs::path engineDb = stick / "Engine Library" / "Database2" / "m.db";
    const auto changedElsewhere = [&](const char *which, const std::function<void()> &whileAway) {
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaiting(finished);
        whileAway();
        plugBack(QStringLiteral("hardware"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        const QString error = summary.value("error").toString();
        if (!error.contains(QStringLiteral("was changed elsewhere while Seabass waited"))) {
            std::cerr << "case " << which << ": the save said \"" << error.toStdString() << "\", wrote "
                      << summary.value("written").toInt() << "\n";
        }
        assert(error.contains(QStringLiteral("USB Stick E was changed elsewhere while Seabass waited")));
        assert(error.contains(QStringLiteral("m.db")) && error.contains(QStringLiteral("Seabass wrote nothing.")));
        assert(summary.value("written").toInt() == 0 && stand.events.count("replace") == 0);
        assert(session->pendingCount() == 1);
        stand.release();
        cache.waitUntilPrefetchIdle();
        session->discard();
    };
    const auto exec = [](sqlite3 *db, const char *sql) {
        char *message = nullptr;
        const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &message);
        if (rc != SQLITE_OK) {
            std::cerr << sql << ": " << (message ? message : "") << "\n";
        }
        sqlite3_free(message);
        assert(rc == SQLITE_OK);
    };
    if (wanted("18")) {
        changedElsewhere("18", [&] {
            sqlite3 *db = nullptr;
            assert(sqlite3_open(seabass::pathToUtf8(engineDb).c_str(), &db) == SQLITE_OK);
            exec(db, "INSERT INTO sqlite_sequence(name, seq) VALUES ('elsewhere', 1)");
            sqlite3_close(db);
        });
        std::cout << "case 18 (the same stick back with a row added to m.db elsewhere: nothing written) OK\n";
    }
    // The database in WAL mode, a writer elsewhere holding it open: its
    // commit only grows the -wal, the database file as it was.
    if (wanted("19")) {
        const fs::path kept = scratch / "m.db.before-wal";
        fs::copy_file(engineDb, kept, fs::copy_options::overwrite_existing);
        sqlite3 *writer = nullptr;
        assert(sqlite3_open(seabass::pathToUtf8(engineDb).c_str(), &writer) == SQLITE_OK);
        exec(writer, "PRAGMA journal_mode=WAL");
        exec(writer, "PRAGMA wal_autocheckpoint=0");
        exec(writer, "INSERT INTO sqlite_sequence(name, seq) VALUES ('before', 1)");
        const fs::path wal = seabass::pathFromUtf8(seabass::pathToUtf8(engineDb) + "-wal");
        const auto walBefore = fs::file_size(wal);
        const auto dbBefore = fs::file_size(engineDb);
        changedElsewhere("19", [&] {
            exec(writer, "INSERT INTO sqlite_sequence(name, seq) VALUES ('elsewhere', 2)");
            assert(fs::file_size(wal) > walBefore && fs::file_size(engineDb) == dbBefore && "only the -wal grew");
        });
        sqlite3_close(writer);
        fs::remove(wal);
        fs::remove(seabass::pathFromUtf8(seabass::pathToUtf8(engineDb) + "-shm"));
        fs::copy_file(kept, engineDb, fs::copy_options::overwrite_existing);
        std::cout << "case 19 (the same stick back with its -wal grown elsewhere: nothing written) OK\n";
    }

    // Case 20: a player wrote memory cues into an analysis file the save
    // is about to write, without touching export.pdb: in place, the same
    // size, its time put back. Nothing is written.
    if (wanted("20")) {
        fs::path anlz;
        for (const auto &entry : fs::recursive_directory_iterator(pioneer / "USBANLZ")) {
            if (entry.is_regular_file() && entry.path().extension() == ".EXT") {
                anlz = entry.path();
                break;
            }
        }
        assert(!anlz.empty());
        const std::string kept = [&] {
            std::ifstream in(anlz, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        }();
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulledWhileWaitingWith(finished, [&] {
            assert(session->stage(std::make_unique<ReplaceChange>(stand.events, std::function<void()>(),
                                                                  QStringLiteral("test:replace"),
                                                                  std::vector<std::string>{seabass::pathToUtf8(anlz)})));
        });
        {
            const auto time = fs::last_write_time(anlz);
            std::fstream cue(anlz, std::ios::in | std::ios::out | std::ios::binary);
            cue.seekp(static_cast<std::streamoff>(kept.size() / 2));
            cue.put(static_cast<char>(kept[kept.size() / 2] ^ 0x5a));
            cue.close();
            fs::last_write_time(anlz, time);
        }
        plugBack(QStringLiteral("hardware"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        const QString error = summary.value("error").toString();
        if (!error.contains(QStringLiteral("was changed elsewhere while Seabass waited"))) {
            std::cerr << "case 20: the save said \"" << error.toStdString() << "\", wrote "
                      << summary.value("written").toInt() << "\n";
        }
        assert(error.contains(QStringLiteral("was changed elsewhere while Seabass waited")));
        assert(error.contains(QStringLiteral("(1 analysis file)")));
        assert(summary.value("written").toInt() == 0 && stand.events.count("replace") == 0);
        stand.release();
        cache.waitUntilPrefetchIdle();
        session->discard();
        std::ofstream(anlz, std::ios::binary | std::ios::trunc).write(kept.data(), static_cast<std::streamsize>(kept.size()));
        std::cout << "case 20 (an analysis file the save writes changed elsewhere, same size and time: nothing written) OK\n";
    }

    // Cases 15 and 16 read through the catalog cache the app reads
    // through, the stand-in's.
    LibraryCatalogCache::setInstanceForTesting(&cache);

    // Case 15 (review 4): the badge's read of a stick that appeared (the
    // engine-update read, MediaController::requestEngineUpdate) is a
    // prefetch: a save stops it and replaces nothing until it has closed
    // the stick's files. The stick is opened as a folder, which is how a
    // test lists one.
    if (wanted("15") || wanted("16")) {
        cache.waitUntilPrefetchIdle();
        cache.invalidate("rekordbox", catalog);
        cache.invalidate("engine", seabass::pathToUtf8(stick / "Engine Library"));
        stand.events.clear();
        stand.sawCancel = false;
        stand.setNext(Reader::Stubborn);
        const QString refused = media.openFolder(stickQ);
        if (!refused.isEmpty()) {
            std::cerr << "case 15: the folder did not open: " << refused.toStdString() << "\n";
        }
        assert(refused.isEmpty());
        const bool opened = stand.events.waitFor("open rekordbox");
        assert(opened && "the engine-update read started");
        (void)opened;
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        const bool waits = waitForLabel(session, Waiting);
        if (!waits) {
            std::cerr << "case 15: the save did not wait for the engine-update read:\n";
            stand.events.print();
        }
        assert(waits && stand.events.count("replace") == 0);
        stand.release();
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1);
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        assert(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1);
        assert(stand.events.indexOf("replace") > stand.events.indexOf("close rekordbox"));
        std::cout << "case 15 (the engine-update read gives way to a save, closed before the replace) OK\n";

        // Case 16 (review 6): a save waiting to write a folder library
        // that is closed ends, nothing written, instead of waiting for
        // the folder to come back.
        cache.waitUntilPrefetchIdle();
        freshPrefetch(Reader::Stubborn);
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        QSignalSpy ended(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(waitForLabel(session, Waiting));
        media.closeFolder(stickQ);
        if (ended.count() == 0) {
            ended.wait(seabass::tests::HangLimitMs);
        }
        if (ended.count() != 1) {
            std::cerr << "case 16: the save still waits for the closed folder (label \""
                      << session->writeLabel().toStdString() << "\")\n";
        }
        assert(ended.count() == 1);
        const QString error = ended.takeFirst().at(0).toMap().value("error").toString();
        assert(error.contains(QStringLiteral("closed")) && error.contains(QStringLiteral("nothing was changed")));
        assert(stand.events.count("replace") == 0);
        stand.release();
        cache.waitUntilPrefetchIdle();
        session->discard();
        emit media.stickReturned(QStringLiteral("lib-229"), QStringLiteral("hardware"), stickQ);
        registry.acknowledgeStickReturned();
        std::cout << "case 16 (a closed folder library ends the save waiting for it) OK\n";
    }

    // The reads a page asked for (#271), switched on here as on Windows.
    using seabass::application::CancellationToken;
    using seabass::application::PrefetchRegistry;
    PrefetchRegistry::setReadsHoldUpWritesForTesting(true);
    const std::string engineCatalog271 = seabass::pathToUtf8(stick / "Engine Library");
    const auto fresh = [&](Reader reader) {
        cache.waitUntilPrefetchIdle();
        cache.invalidate("rekordbox", catalog);
        cache.invalidate("engine", engineCatalog271);
        stand.events.clear();
        stand.setNext(reader);
    };
    // A page's read on its own thread; "<name> read" or "<name> left".
    const auto openPage = [&](const std::string &name, const std::string &format, CancellationToken token) {
        return std::thread([&, name, format, token] {
            const seabass::application::ReadingFor page(token, name);
            try {
                cache.tracksFor(format, format == "engine" ? engineCatalog271 : catalog,
                                seabass::application::NullProgressReporter::instance(), token);
                stand.events.add(name + " read");
            } catch (const seabass::application::OperationCancelled &) {
                stand.events.add(name + " left");
            }
        });
    };

    // Case 18: a save stops a page's library read, and the read starts
    // again by itself after it.
    if (wanted("18")) {
        fresh(Reader::Stoppable);
        std::thread page = openPage("Sync", "rekordbox", CancellationToken());
        assert(stand.events.waitFor("open rekordbox"));
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        const QVariantMap summary = saveAndWait(session);
        assert(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1);
        assert(stand.events.waitFor("Sync read"));
        page.join();
        const int replace = stand.events.indexOf("replace");
        assert(replace > stand.events.indexOf("close rekordbox"));
        assert(stand.events.indexOf("open rekordbox", replace) > replace);
        std::cout << "case 18 (a save stops a page's library read, which starts again after it) OK\n";
    }

    // Case 19: the save reads the library itself, while a page that wants
    // the same one waits for the save.
    if (wanted("19")) {
        fresh(Reader::Quick);
        std::thread page;
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events, [&] {
            page = openPage("Sync", "rekordbox", CancellationToken());
            std::this_thread::sleep_for(300ms);
            stand.events.add("save reads");
            cache.tracksFor("rekordbox", catalog, seabass::application::NullProgressReporter::instance());
            stand.events.add("save has read");
        })));
        const QVariantMap summary = saveAndWait(session);
        assert(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1);
        assert(stand.events.waitFor("Sync read"));
        page.join();
        assert(stand.events.indexOf("open rekordbox") > stand.events.indexOf("save reads") && "the page did not read");
        std::cout << "case 19 (a save that reads the library a waiting page wants does not hang) OK\n";
    }

    // Case 20: a read that cannot stop is waited for by name. Pages opened
    // meanwhile wait for the save; one is left again.
    if (wanted("20")) {
        fresh(Reader::Stubborn);
        std::thread health = openPage("Library Health", "rekordbox", CancellationToken());
        assert(stand.events.waitFor("open rekordbox"));
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(waitForLabel(session, QStringLiteral("Waiting for Library Health to finish reading")));
        CancellationToken left;
        std::thread stays = openPage("Sync", "engine", CancellationToken());
        std::thread leaves = openPage("Statistics", "engine", left);
        std::this_thread::sleep_for(300ms);
        left.cancel();
        assert(stand.events.waitFor("Statistics left"));
        leaves.join();
        assert(stand.events.count("open engine") == 0 && stand.events.count("replace") == 0);
        stand.release();
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1 && finished.takeFirst().at(0).toMap().value("written").toInt() == 1);
        assert(stand.events.waitFor("Sync read") && stand.events.waitFor("Library Health read"));
        stays.join();
        health.join();
        assert(stand.events.indexOf("open engine") > stand.events.indexOf("replace"));
        std::cout << "case 20 (a page opened while a save waits reads after it) OK\n";
    }

    // Case 21: Cancel while the save waits for a page's read.
    if (wanted("21")) {
        fresh(Reader::Stubborn);
        std::thread health = openPage("Library Health", "rekordbox", CancellationToken());
        assert(stand.events.waitFor("open rekordbox"));
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(waitForLabel(session, QStringLiteral("Library Health")));
        session->cancelWrite();
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1 && finished.takeFirst().at(0).toMap().value("cancelled").toBool());
        assert(stand.events.count("replace") == 0 && session->pendingCount() == 1);
        stand.release();
        health.join();
        assert(stand.events.count("Library Health read") == 1 && "the read starts again after a cancelled save too");
        session->discard();
        std::cout << "case 21 (Cancel ends the wait for a page's read) OK\n";
    }

    // Case 22: the stick of a save that waits for a page's read is pulled
    // and plugged back. The read, no longer known to the save, opens its
    // next file while the save wants the same tracks: neither may wait for
    // the other.
    if (wanted("22")) {
        fresh(Reader::Stubborn);
        stand.readsOn = [&] {
            stand.events.add("page reads on");
            // What stickReadHold() does before a read opens a database.
            const auto hold =
                PrefetchRegistry::instance().beginRead(catalog, CancellationToken(), CancellationToken(), true);
        };
        std::thread page = openPage("Sync", "rekordbox", CancellationToken());
        assert(stand.events.waitFor("open rekordbox"));
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events, [&] {
            stand.release();
            assert(stand.events.waitFor("page reads on"));
            std::this_thread::sleep_for(300ms);
            cache.tracksFor("rekordbox", catalog, seabass::application::NullProgressReporter::instance());
        })));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(waitForLabel(session, QStringLiteral("Waiting for Sync")));
        pull();
        assert(waitForLabel(session, Removed));
        plugBack(QStringLiteral("hardware"));
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        assert(finished.count() == 1 && "the save and the page's read wait for each other");
        assert(finished.takeFirst().at(0).toMap().value("written").toInt() == 1);
        assert(stand.events.waitFor("Sync read"));
        page.join();
        stand.readsOn = nullptr;
        registry.acknowledgeStickReturned();
        std::cout << "case 22 (a read that lost its ticket to a pull and a save do not wait for each other) OK\n";
    }
    LibraryCatalogCache::setInstanceForTesting(nullptr);

    // Case 23: Cancel during the undo copy, with Engine's import record
    // behind export.pdb. Nothing is written, so nothing needs an undo, and
    // the undo copy is gone again.
    if (wanted("23")) {
        namespace engine = seabass::infrastructure::engine;
        const std::string library = seabass::pathToUtf8(stick / "Engine Library");
        const fs::path db = stick / "Engine Library" / "Database2" / "m.db";
        const auto bytes = [&db] {
            std::ifstream in(db, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const auto records = [&] {
            return seabass::infrastructure::backup::FilesystemBackupStore(
                       seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick)))
                .list()
                .size();
        };
        const auto state = engine::readRekordboxImportState(library, catalog);
        std::string error;
        assert(state.librarySequence > 0
               && engine::markRekordboxLibraryImported(library, state.librarySequence - 1, &error));
        const std::string before = bytes();
        const size_t recordsBefore = records();
        const bool undoBefore = session->canUndo();
        session->discard();
        assert(session->stage(std::make_unique<CancelledChange>(stand.events, std::function<void()>(),
                                                                QStringLiteral("test:cancelled"),
                                                                std::vector<std::string>{seabass::pathToUtf8(db)})));
        const QVariantMap summary = saveAndWait(session);
        assert(summary.value("cancelled").toBool() && summary.value("written").toInt() == 0);
        const bool untouched = bytes() == before;
        const size_t recordsAfter = records();
        std::cerr << "  m.db " << (untouched ? "untouched" : "WRITTEN") << ", backup records " << recordsBefore
                  << " before, " << recordsAfter << " after\n";
        assert(untouched && "a save cancelled before its first change writes nothing");
        assert(recordsAfter == recordsBefore && "and leaves no backup record");
        assert(session->canUndo() == undoBefore && session->pendingCount() == 1);
        session->discard();
        std::cout << "case 23 (a save cancelled during the undo copy leaves the stick as it was) OK\n";
    }

    registry.closeSession(QStringLiteral("lib-229"));

    // Case 17 (review 7): a session opened on catalog paths that end in a
    // separator: the save stops the prefetch on the stick's other catalog
    // too, as the stick is the root, not ".../PIONEER".
    if (wanted("17")) {
        const std::string engineCatalog = seabass::pathToUtf8(stick / "Engine Library");
        LibraryEditSession *slashed = registry.openSession(
            QStringLiteral("lib-229-slash"), QStringLiteral("E"), seabass::gui::pathToQString(pioneer) + QLatin1Char('/'),
            seabass::gui::pathToQString(stick / "Engine Library") + QLatin1Char('/'));
        assert(slashed != nullptr);
        cache.waitUntilPrefetchIdle();
        cache.invalidate("engine", engineCatalog);
        stand.events.clear();
        stand.sawCancel = false;
        stand.setNext(Reader::Stoppable);
        cache.prefetch("engine", engineCatalog);
        assert(stand.events.waitFor("open engine"));
        assert(slashed->stage(std::make_unique<ReplaceChange>(stand.events)));
        QSignalSpy finished(slashed, &LibraryEditSession::saveFinished);
        slashed->save();
        if (finished.count() == 0) {
            finished.wait(seabass::tests::HangLimitMs);
        }
        const int close = stand.events.indexOf("close engine");
        const int replace = stand.events.indexOf("replace");
        if (!(close >= 0 && replace > close)) {
            std::cerr << "case 17: the save replaced while the Engine prefetch had the files open:\n";
            stand.events.print();
        }
        assert(close >= 0 && replace > close);
        registry.closeSession(QStringLiteral("lib-229-slash"));
        std::cout << "case 17 (catalog paths with a trailing separator: the stick is the root) OK\n";
    }

    registry.setMediaController(nullptr);
    EditSessionRegistry::setStickIdentityProbeForTesting({});
    std::cout << "prefetch_yield_test OK\n";
    return 0;
}
