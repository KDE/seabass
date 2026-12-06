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
// Run with the fixture folder; a case number after it runs that case
// alone.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "gui/edit/carry_on_check.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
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
    bool waitFor(const std::string &event, int times = 1, std::chrono::milliseconds limit = 20s)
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
    ReplaceChange(Events &events, std::function<void()> before = {}) : m_events(events), m_before(std::move(before))
    {
    }
    QString id() const override { return QStringLiteral("test:replace"); }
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
};

bool waitForLabel(LibraryEditSession *session, const QString &part, int ms = 20000)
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

QVariantMap saveAndWait(LibraryEditSession *session, int ms = 60000)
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
            finished.wait(60000);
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
            finished.wait(10000);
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
    const QString stickQ = seabass::gui::pathToQString(stick);
    const auto pull = [&] {
        seabass::gui::StickEvents::instance().announceStickGone(stickQ);
        emit media.stickRemoved(QStringLiteral("lib-229"), QStringLiteral("E"));
    };
    const auto plugBack = [&](const QString &strength) {
        seabass::gui::StickEvents::instance().announceStickBack(stickQ, strength);
        emit media.stickReturned(QStringLiteral("lib-229"), strength, stickQ);
    };
    const QString Removed = QStringLiteral("USB Stick E was removed. Nothing was changed.");
    // A save of one change, waiting on a stuck prefetch, its stick pulled.
    const auto pulledWhileWaiting = [&](QSignalSpy &finished) {
        freshPrefetch(Reader::Stubborn);
        assert(session->stage(std::make_unique<ReplaceChange>(stand.events)));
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
            finished.wait(60000);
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
            finished.wait(10000);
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
            finished.wait(60000);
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
            finished.wait(10000);
        }
        assert(finished.count() == 1);
        assert(stand.events.count("replace") == 0);
        assert(session->pendingCount() == 0 && "discarded once the save stopped");
        stand.release();
        plugBack(QStringLiteral("hardware"));
        std::cout << "case 8 (Discard Changes while the save waits for its stick: nothing written, changes gone) OK\n";
    }

    // Case 9: a read the user asked for is not a prefetch: the save does
    // not stop it.
    if (wanted("9")) {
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

    registry.closeSession(QStringLiteral("lib-229"));
    registry.setMediaController(nullptr);
    std::cout << "prefetch_yield_test OK\n";
    return 0;
}
