// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #627: a stick that was in a player with its page open and changes staged.
// What the player wrote is newer than what the page showed, so the save
// writes nothing and the registry says what changed. A stick that was only
// pulled, and one Seabass itself saved to, raise no question.
//
// Real catalogs through the real cache; the stick is an opened folder and
// its pull and return are the MediaController's signals.
//
// argv[1]: tests/fixtures/anonymized_library, of which a copy is used.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "engine_change_fixture.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/running_reads.hpp"
#include "gui/stick_events.hpp"
#include "gui/stick_read_marks.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using gui::EditSessionRegistry;
using gui::LibraryCatalogCache;
using gui::LibraryEditSession;
using gui::StickReadMarks;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "WRONG ") << what << "\n";
    failures += ok ? 0 : 1;
}

QVariantMap summaryOf(LibraryEditSession *session, const std::function<void()> &start)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    start();
    if (finished.isEmpty() && !finished.wait(600000)) {
        return {{QStringLiteral("error"), QStringLiteral("it did not end")}};
    }
    return finished.takeFirst().at(0).toMap();
}

QString errorOf(LibraryEditSession *session, const std::function<void()> &start)
{
    return summaryOf(session, start).value(QStringLiteral("error")).toString();
}

void readAll(const testing::EngineChangeStick &stick)
{
    auto &cache = LibraryCatalogCache::instance();
    const auto full = LibraryCatalogCache::Detail::Full;
    check(!cache.tracksFor("rekordbox", pathToUtf8(stick.pioneer), full).empty(), "rekordbox is read");
    check(!cache.tracksFor("onelibrary", pathToUtf8(stick.pioneer), full).empty(), "OneLibrary is read");
    check(!cache.tracksFor("engine", stick.engineUtf8(), full).empty(), "Engine is read");
    // The stick list's own look at a new row opens m.db too.
    check(gui::RunningReads::instance().waitForAll(std::chrono::minutes(5)), "nothing reads the stick");
}

std::map<std::string, std::string> everyFile(const testing::EngineChangeStick &stick)
{
    std::map<std::string, std::string> files;
    for (const fs::path &library : {stick.pioneer, stick.root / "Engine Library"}) {
        for (const auto &entry : fs::recursive_directory_iterator(library)) {
            if (entry.is_regular_file()) {
                files[pathToUtf8(entry.path())] = testing::fileBytes(entry.path());
            }
        }
    }
    return files;
}

void moveTime(const fs::path &file, std::chrono::seconds by)
{
    fs::last_write_time(file, fs::last_write_time(file) + by);
}

// As a player stores a pad: in place, same size, another time.
void rewriteInPlace(const fs::path &file)
{
    // The sticks here may share the fixture's analysis files (hard links,
    // fixture_copy.hpp). A case that comes within two seconds of the one
    // before would find the time that one gave the file, and no change.
    fs::path own = file;
    own += ".own";
    fs::copy_file(file, own);
    fs::rename(own, file);
    std::fstream io(file, std::ios::binary | std::ios::in | std::ios::out);
    io.seekg(-1, std::ios::end);
    const char last = static_cast<char>(io.get());
    io.seekp(-1, std::ios::end);
    io.put(static_cast<char>(last ^ 1));
    io.close();
    // Back in time: the XDJ-RX2 has no clock, so newer is no question.
    moveTime(file, -std::chrono::hours(24 * 365));
}

// The stick is out, `meanwhile` happens to it, and it is back.
void trip(gui::MediaController &media, EditSessionRegistry *registry, const testing::EngineChangeStick &stick,
          const std::function<void()> &meanwhile)
{
    const QString root = gui::pathToQString(stick.root);
    const QString id = media.libraryIdForMountPoint(root);
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
    emit media.stickGone(root);
    emit media.stickRemoved(id, QStringLiteral("GIG"));
    meanwhile();
    emit media.stickReturned(id, QStringLiteral("filesystem"));
    registry->acknowledgeStickReturned();
}

// The stick goes while this change is written, with others still to come:
// every library file is somewhere else from then on.
class PulledWhileWriting : public gui::PendingChange
{
public:
    PulledWhileWriting(testing::EngineChangeStick stick, QString owner) : m_stick(std::move(stick)), m_owner(std::move(owner)) {}
    QString id() const override { return QStringLiteral("test:pulled"); }
    QString owner() const override { return m_owner; }
    QString description() const override { return QStringLiteral("a change the stick goes under"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    std::vector<gui::BackupTarget> filesToBackup(gui::SaveContext &) const override
    {
        gui::BackupTarget target;
        target.file = m_stick.db;
        target.label = "test";
        return {target};
    }
    gui::ChangeOutcome apply(gui::SaveContext &ctx) override
    {
        move(m_stick, false);
        application::CancellationToken stop = ctx.cancel();
        stop.cancel();
        return gui::ChangeOutcome::success();
    }
    static void move(const testing::EngineChangeStick &stick, bool back)
    {
        for (const fs::path &file : {pathFromUtf8(stick.db), stick.pioneer / "rekordbox" / "export.pdb",
                                     stick.pioneer / "rekordbox" / "exportLibrary.db"}) {
            fs::path away = file;
            away += ".away";
            fs::rename(back ? away : file, back ? file : away);
        }
    }

private:
    testing::EngineChangeStick m_stick;
    QString m_owner;
};

// The log a player leaves beside m.db, with a write in it that m.db does
// not have: made on a copy, whose own log is taken. `more`: the player goes
// on writing to the log it left before.
void leaveLog(const testing::EngineChangeStick &stick, const fs::path &scratch, bool more = false)
{
    const fs::path side = scratch / "side.db";
    const fs::path sideLog = pathFromUtf8(pathToUtf8(side) + "-wal");
    std::error_code ec;
    const auto had = more ? fs::file_size(sideLog, ec) : 0;
    if (!more) {
        for (const char *suffix : {"", "-wal", "-shm"}) {
            fs::remove(pathFromUtf8(pathToUtf8(side) + suffix));
        }
        fs::copy_file(pathFromUtf8(stick.db), side);
    }
    sqlite3 *handle = nullptr;
    check(sqlite3_open(pathToUtf8(side).c_str(), &handle) == SQLITE_OK
              && sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK
              && sqlite3_exec(handle,
                              more ? "PRAGMA wal_autocheckpoint=0; UPDATE Track SET rating = 60 WHERE id = 6;"
                                   : "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; "
                                     "UPDATE Track SET timeLastPlayed = coalesce(timeLastPlayed, 0) + 1 WHERE id = 1;",
                              nullptr, nullptr, nullptr)
                  == SQLITE_OK,
          "a player writes");
    sqlite3_close(handle);  // and leaves its log
    check(!ec && fs::file_size(sideLog, ec) > had && !ec, "precondition: there is more in the log");
    fs::copy_file(sideLog, pathFromUtf8(stick.db + "-wal"), fs::copy_options::overwrite_existing);
}

// Another connection to m.db, open for as long as this is there: whoever
// closes the database meanwhile is not the last, and leaves the log.
class OpenElsewhere
{
public:
    explicit OpenElsewhere(const testing::EngineChangeStick &stick)
    {
        check(sqlite3_open(stick.db.c_str(), &m_handle) == SQLITE_OK
                  && sqlite3_db_config(m_handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK
                  && sqlite3_exec(m_handle, "SELECT count(*) FROM Track;", nullptr, nullptr, nullptr) == SQLITE_OK,
              "another connection is open");
    }
    ~OpenElsewhere() { sqlite3_close(m_handle); }
    OpenElsewhere(const OpenElsewhere &) = delete;
    OpenElsewhere &operator=(const OpenElsewhere &) = delete;

private:
    sqlite3 *m_handle = nullptr;
};

// A read of m.db that stays open, at a moment the test picks: until it is
// stopped, or, one that does not listen, until the test lets it go.
class HeldRead
{
public:
    void arm(const std::string &db, bool listens)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_db = db;
        m_listens = listens;
        m_armed = true;
        m_released = m_stopped = false;
    }
    void read(const application::CancellationToken &cancel)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_times;
            if (!m_armed) {
                return;
            }
            m_armed = false;
        }
        sqlite3 *handle = nullptr;
        const bool open = sqlite3_open_v2(m_db.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
            && sqlite3_exec(handle, "BEGIN; SELECT count(*) FROM Track;", nullptr, nullptr, nullptr) == SQLITE_OK;
        m_on = open;
        // Without the wait in the save nobody stops it: the save ends
        // first, with its error, and the test lets it go.
        while (open && !m_released && !(m_listens && cancel.cancelled())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        m_stopped = cancel.cancelled();
        if (m_stopped) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));  // it ends when it can
        }
        sqlite3_close(handle);
        m_on = false;
        cancel.throwIfCancelled();
    }
    bool waitUntilOn() { return QTest::qWaitFor([this] { return m_on.load(); }, 60000); }
    void release() { m_released = true; }
    bool on() const { return m_on; }
    bool wasStopped() const { return m_stopped; }
    int times() const { return m_times; }

private:
    std::mutex m_mutex;
    std::string m_db;
    bool m_armed = false;
    std::atomic<bool> m_listens{true};
    std::atomic<bool> m_released{false};
    std::atomic<bool> m_stopped{false};
    std::atomic<bool> m_on{false};
    std::atomic<int> m_times{0};
};

// Its write ends in an exception.
class ThrowsWhileWriting : public gui::PendingChange
{
public:
    explicit ThrowsWhileWriting(testing::EngineChangeStick stick) : m_stick(std::move(stick)) {}
    QString id() const override { return QStringLiteral("test:throws"); }
    QString description() const override { return QStringLiteral("a change that breaks off"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    std::vector<gui::BackupTarget> filesToBackup(gui::SaveContext &) const override
    {
        gui::BackupTarget target;
        target.file = m_stick.db;
        target.label = "test";
        return {target};
    }
    gui::ChangeOutcome apply(gui::SaveContext &) override { throw std::runtime_error("the write broke off"); }

private:
    testing::EngineChangeStick m_stick;
};

struct Case
{
    std::string name;
    std::function<void(const testing::EngineChangeStick &, const fs::path &analysis)> meanwhile;
    QString what;  // empty: nothing to report
};

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: stick_changed_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path scratch = testing::scratchRoot() / "stick_changed_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    auto *registry = EditSessionRegistry::instance();
    gui::MediaController media;
    registry->setMediaController(&media);

    const QString since = QStringLiteral(" changed on the stick since Seabass read it");
    const std::vector<Case> cases{
        {"a cue set on a player, in the analysis file alone",
         [](const auto &, const fs::path &analysis) { rewriteInPlace(analysis); },
         QStringLiteral("the cue points or beat grid of 1 track have") + since},
        {"Engine's log alone",
         [](const auto &stick, const fs::path &) {
             std::ofstream(pathFromUtf8(stick.db + "-wal"), std::ios::binary) << "what the player wrote last";
         },
         QStringLiteral("the Engine DJ library has") + since},
        {"only what was played",
         [](const auto &stick, const fs::path &) {
             check(testing::sqlExec(stick.db, "UPDATE Track SET timeLastPlayed = 1 WHERE id = 1;"), "played");
             moveTime(pathFromUtf8(stick.db), std::chrono::minutes(1));
         },
         QStringLiteral("the Engine DJ library has") + since},
        {"only out and in again, times read back rounded, an empty log left",
         [](const auto &stick, const fs::path &analysis) {
             moveTime(analysis, -std::chrono::seconds(1));
             moveTime(pathFromUtf8(stick.db), -std::chrono::seconds(1));
             std::ofstream(pathFromUtf8(stick.db + "-wal"), std::ios::binary).close();
         },
         QString()},
    };
    int number = 0;
    for (const Case &one : cases) {
        for (const bool seen : {true, false}) {
            std::cout << "== " << one.name << (seen ? "" : ", and nobody saw it go") << "\n";
            const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]),
                                                              "stick_changed_" + std::to_string(++number));
            const QString root = gui::pathToQString(stick.root);
            check(media.openFolder(root).isEmpty(), "the folder is listed");
            const QString id = media.libraryIdForMountPoint(root);
            const domain::Track target = testing::rekordboxTracks(stick, 1).at(0);
            const fs::path analysis = stick.root / pathFromUtf8(target.analysisFile).relative_path();
            LibraryEditSession *session =
                registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
            readAll(stick);
            check(session->stage(testing::syncOntoEngine(stick)), "a change is staged");

            QSignalSpy told(registry, &EditSessionRegistry::changedStickChanged);
            if (seen) {
                trip(media, registry, stick, [&] { one.meanwhile(stick, analysis); });
                if (!one.what.isEmpty()) {
                    check(!told.isEmpty() || told.wait(60000), "told when it is back");
                    const QVariantMap changed = registry->changedStick();
                    check(changed.value(QStringLiteral("what")).toString() == one.what,
                          "what: " + changed.value(QStringLiteral("what")).toString().toStdString());
                    check(changed.value(QStringLiteral("pending")).toInt() == 1, "one change is not saved");
                    check(session->dirty(), "and it is not dropped by itself");
                    // "Not Now": the save asks again.
                    registry->keepChangedStick();
                    check(registry->changedStick().isEmpty() && session->dirty(), "set aside, still staged");
                } else {
                    check(!told.wait(3000) && registry->changedStick().isEmpty(), "nothing to say");
                }
            } else {
                one.meanwhile(stick, analysis);
            }

            const auto before = everyFile(stick);
            const QVariantMap saved = summaryOf(session, [&] { session->save(); });
            const QString error = saved.value(QStringLiteral("error")).toString();
            if (one.what.isEmpty()) {
                check(error.isEmpty(), "saved " + error.toStdString());
                check(everyFile(stick) != before, "and it wrote");
            } else {
                check(error.contains(one.what) && error.contains(QStringLiteral("Nothing was written")),
                      "not saved: " + error.toStdString());
                check(saved.value(QStringLiteral("stickChanged")).toBool(), "the summary leaves it to the window");
                // Nor does a read that the refusal set off: one of m.db
                // folds in the log beside it.
                check(gui::RunningReads::instance().waitForAll(std::chrono::minutes(5)), "nothing reads the stick");
                check(everyFile(stick) == before, "nothing was written");
                check(session->dirty() && !session->writing(), "still staged");
                check(registry->changedStick().value(QStringLiteral("libraryId")).toString() == id, "told again");
                registry->dropChangedStick();
                check(!session->dirty() && registry->changedStick().isEmpty(), "dropped when asked to");
                check(StickReadMarks::instance().of(testing::stickRootOf(stick))->empty(), "and what was read is forgotten");
                std::error_code ec;
                fs::remove(pathFromUtf8(stick.db + "-wal"), ec);  // no log SQLite could read
                readAll(stick);
                check(session->stage(testing::syncOntoEngine(stick)), "staged from what is there now");
                const QString again = errorOf(session, [&] { session->save(); });
                check(again.isEmpty(), "saved " + again.toStdString());
            }
            registry->closeSession(id);
            media.closeFolder(root);
        }
    }

    // Every save that landed has the badge read the stick again, and the
    // next save meets that read (#639).
    {
        std::cout << "== ten saves, each right after the last\n";
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_ten");
        const QString root = gui::pathToQString(stick.root);
        check(media.openFolder(root).isEmpty(), "the folder is listed");
        const QString id = media.libraryIdForMountPoint(root);
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        readAll(stick);
        for (int save = 1; save <= 10; ++save) {
            check(session->stage(testing::syncOntoEngine(stick)), "staged");
            const QString error = errorOf(session, [&] { session->save(); });
            check(error.isEmpty(), "save " + std::to_string(save) + " " + error.toStdString());
            session->discard();
        }
        registry->closeSession(id);
        media.closeFolder(root);
    }

    // A player's log beside m.db, and a look of Seabass's own folds it in. A
    // page that read with the log there has read all that is in m.db now. One
    // that read before it, or before the player wrote more into it, has not,
    // and the save says so, also when m.db's time gives nothing away.
    const auto listed = [&](const std::string &name) {
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), name);
        const QString root = gui::pathToQString(stick.root);
        check(media.openFolder(root).isEmpty(), "the folder is listed");
        check(gui::RunningReads::instance().waitForAll(std::chrono::minutes(5)), "nothing reads the stick");
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
        return stick;
    };
    // As the stick list and the backup advice read: no page's read.
    const auto look = [&](const testing::EngineChangeStick &stick) {
        auto &cache = LibraryCatalogCache::instance();
        cache.invalidateEveryCatalogOn(testing::stickRootOf(stick));
        cache.prefetch("engine", stick.engineUtf8());
        cache.waitUntilPrefetchIdle();
        check(gui::RunningReads::instance().waitForAll(std::chrono::minutes(5)), "nothing reads the stick");
    };
    for (const std::string page : {"read", "unread", "half_read", "read_again", "second_log"}) {
        std::cout << "== a player's log folded in, " << page << "\n";
        const auto stick = listed("stick_changed_log_" + page);
        const fs::path db = pathFromUtf8(stick.db);
        const fs::path log = pathFromUtf8(stick.db + "-wal");
        const QString root = gui::pathToQString(stick.root);
        const QString id = media.libraryIdForMountPoint(root);
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        const bool logFirst = page != "unread" && page != "read_again";
        if (logFirst) {
            leaveLog(stick, scratch);
            const OpenElsewhere other(stick);  // so the page's read is not the one that folds it in
            readAll(stick);
        } else {
            readAll(stick);
        }
        check(session->stage(testing::syncOntoEngine(stick)), "a change is staged");
        if (page == "second_log") {
            look(stick);
            check(!fs::exists(log), "precondition: the first log is folded in");
        }
        if (page != "read") {
            leaveLog(stick, scratch, page == "half_read");
        }
        std::error_code sizeEc;
        check(fs::file_size(log, sizeEc) > 0 && !sizeEc, "precondition: the log is there");
        const std::string was = testing::fileBytes(db);
        const auto written = fs::last_write_time(db);
        if (page == "read_again") {
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(testing::stickRootOf(stick));
            readAll(stick);  // and what is staged is still from before
        } else {
            look(stick);
        }
        check(!fs::exists(log) && testing::fileBytes(db) != was, "precondition: it is folded in");
        if (page != "read") {
            fs::last_write_time(db, written);
        }
        const QString error = errorOf(session, [&] { session->save(); });
        if (page == "read") {
            check(error.isEmpty() && !session->dirty(), "saved " + error.toStdString());
        } else {
            check(error.contains(QStringLiteral("the Engine DJ library has") + since), "not saved: " + error.toStdString());
            registry->dropChangedStick();
            readAll(stick);
            check(session->stage(testing::syncOntoEngine(stick)), "staged from what is there now");
            const QString again = errorOf(session, [&] { session->save(); });
            check(again.isEmpty(), "saved " + again.toStdString());
        }
        registry->closeSession(id);
        media.closeFolder(root);
    }

    // Whoever read after the log was folded in has read all of it: the same
    // page again, a page opened later, and one whose stick was out since.
    for (const std::string who : {"same_page", "new_page", "out_and_back"}) {
        std::cout << "== read after a player's log was folded in, " << who << "\n";
        const auto stick = listed("stick_changed_log_after_" + who);
        const fs::path log = pathFromUtf8(stick.db + "-wal");
        const QString root = gui::pathToQString(stick.root);
        const QString id = media.libraryIdForMountPoint(root);
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        readAll(stick);
        leaveLog(stick, scratch);
        look(stick);
        check(!fs::exists(log), "precondition: it is folded in");
        if (who == "new_page") {
            registry->closeSession(id);
            session = registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        }
        readAll(stick);
        check(session->stage(testing::syncOntoEngine(stick)), "a change is staged");
        if (who == "out_and_back") {
            QSignalSpy told(registry, &EditSessionRegistry::changedStickChanged);
            trip(media, registry, stick, [] {});
            check(!told.wait(3000) && registry->changedStick().isEmpty(), "nothing to say when it is back");
        }
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.isEmpty() && !session->dirty(), "saved " + error.toStdString());
        registry->closeSession(id);
        media.closeFolder(root);
    }

    // The log a save of Seabass's own leaves, as another connection was
    // open, and then a look folds in: the next save goes through.
    {
        std::cout << "== the log of Seabass's own save folded in\n";
        const auto stick = listed("stick_changed_log_own");
        const fs::path log = pathFromUtf8(stick.db + "-wal");
        const QString root = gui::pathToQString(stick.root);
        const QString id = media.libraryIdForMountPoint(root);
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        leaveLog(stick, scratch);
        {
            const OpenElsewhere other(stick);
            readAll(stick);
            check(session->stage(testing::syncOntoEngine(stick)), "a change is staged");
            const QString error = errorOf(session, [&] { session->save(); });
            check(error.isEmpty(), "saved " + error.toStdString());
            check(gui::RunningReads::instance().waitForAll(std::chrono::minutes(5)), "nothing reads the stick");
        }
        std::error_code sizeEc;
        check(fs::file_size(log, sizeEc) > 0 && !sizeEc, "precondition: the save left a log");
        look(stick);
        check(!fs::exists(log), "precondition: it is folded in");
        check(session->stage(testing::syncOntoEngine(stick)), "another change is staged");
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.isEmpty(), "saved again " + error.toStdString());
        registry->closeSession(id);
        media.closeFolder(root);
    }

    // What Seabass wrote itself is nobody else's: a second save without
    // reading again, an undo, and a save after it.
    {
        std::cout << "== Seabass's own saves\n";
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_own");
        const QString root = gui::pathToQString(stick.root);
        check(media.openFolder(root).isEmpty(), "the folder is listed");
        const QString id = media.libraryIdForMountPoint(root);
        const domain::Track target = testing::rekordboxTracks(stick, 1).at(0);
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        readAll(stick);
        const auto onto = [&](double at) {
            return testing::syncOntoRekordbox(stick, target, {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, at, "", ""}});
        };
        for (const double at : {1234.0, 5678.0}) {
            check(session->stage(onto(at)) && session->stage(testing::syncOntoEngine(stick)), "staged");
            const QString error = errorOf(session, [&] { session->save(); });
            check(error.isEmpty(), "saved " + error.toStdString());
        }
        const QString undone = errorOf(session, [&] { session->undoLastSave(); });
        check(undone.isEmpty(), "undone " + undone.toStdString());
        check(session->stage(onto(9012.0)), "staged");
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.isEmpty(), "saved " + error.toStdString());

        // And pulled and back after it.
        QSignalSpy told(registry, &EditSessionRegistry::changedStickChanged);
        trip(media, registry, stick, [] {});
        check(!told.wait(3000), "nothing to say when it is back");

        // A page without changes is told of all the same.
        trip(media, registry, stick, [&] { moveTime(stick.pioneer / "rekordbox" / "export.pdb", std::chrono::hours(1)); });
        check(!told.isEmpty() || told.wait(60000), "a clean page is told");
        check(registry->changedStick().value(QStringLiteral("pending")).toInt() == 0, "with nothing to drop");
        registry->dropChangedStick();

        // The last page closed: nothing is compared with any more.
        readAll(stick);
        check(!StickReadMarks::instance().of(testing::stickRootOf(stick))->empty(), "read again");
        registry->closeSession(id);
        check(StickReadMarks::instance().of(testing::stickRootOf(stick))->empty(), "forgotten with the last page");
        media.closeFolder(root);
    }

    // The stick stays in, and a program on this computer writes to it while
    // the page is open. The stick list reads the libraries again by itself;
    // what is staged afterwards still comes from the page's old rows. And a
    // write FAT dates the same: the database counts it in its first bytes.
    // With a page on top that read the new library, the one underneath
    // still shows the old.
    for (const std::string how : {"read again by the stick list", "within the same two seconds", "read by a page on top"}) {
        std::cout << "== the stick stays in, " << how << "\n";
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_in_" + std::to_string(++number));
        const QString root = gui::pathToQString(stick.root);
        check(media.openFolder(root).isEmpty(), "the folder is listed");
        const QString id = media.libraryIdForMountPoint(root);
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        readAll(stick);
        const fs::path db = pathFromUtf8(stick.db);
        const auto written = fs::last_write_time(db);
        const auto size = fs::file_size(db);
        check(testing::sqlExec(stick.db, "UPDATE Track SET rating = 60 WHERE id = 6;"), "another program writes");
        const bool onTop = how == "read by a page on top";
        if (how == "within the same two seconds") {
            fs::last_write_time(db, written);
            check(fs::file_size(db) == size, "precondition: the same size and time");
        } else {
            fs::last_write_time(db, written + std::chrono::minutes(1));
            if (onTop) {
                registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
                readAll(stick);
                registry->closeSession(id);
            } else {
                // What the stick list and the advisor do, and what they
                // read is a new library: the cache holds it afterwards.
                media.refreshSyncNeeded();
                LibraryCatalogCache::instance().prefetch("engine", stick.engineUtf8());
                LibraryCatalogCache::instance().waitUntilPrefetchIdle();
                check(gui::RunningReads::instance().waitForAll(std::chrono::minutes(5)), "nothing reads the stick");
            }
        }
        check(session->stage(testing::syncOntoEngine(stick)), "staged from what the page shows");
        const auto before = everyFile(stick);
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.contains(QStringLiteral("the Engine DJ library has")), "not saved: " + error.toStdString());
        check(everyFile(stick) == before, "nothing was written");
        registry->dropChangedStick();
        registry->closeSession(id);
        media.closeFolder(root);
    }

    // Library Health's list reads the stick and has no session; its checks
    // show what it read. One is opened and closed, the stick goes to a
    // player, and the next one saves. The same after Check and Repair.
    for (const bool repaired : {false, true}) {
        std::cout << "== a second check of Library Health" << (repaired ? ", after a repair" : "") << "\n";
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_hub_" + std::to_string(++number));
        const QString root = gui::pathToQString(stick.root);
        check(media.openFolder(root).isEmpty(), "the folder is listed");
        const QString id = media.libraryIdForMountPoint(root);
        QObject hub;
        registry->setOpenPages({QVariantMap{{QStringLiteral("page"), QVariant::fromValue(&hub)},
                                            {QStringLiteral("path"), stick.pioneerPath()},
                                            {QStringLiteral("label"), QStringLiteral("GIG")}}});
        readAll(stick);
        registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        registry->closeSession(id);
        check(!registry->hasSession(id), "precondition: the first check's session is gone");
        check(!StickReadMarks::instance().of(testing::stickRootOf(stick))->empty(), "what the list read is still known");
        if (repaired) {
            QSignalSpy told(registry, &EditSessionRegistry::changedStickChanged);
            registry->setStickAwayExpected(true);
            trip(media, registry, stick, [&] { moveTime(stick.pioneer / "rekordbox" / "export.pdb", std::chrono::hours(1)); });
            registry->setStickAwayExpected(false);
            check(!told.isEmpty() || told.wait(60000), "what the repair changed is noticed");
            check(registry->changedStick().value(QStringLiteral("repaired")).toBool(), "as the repair's");
            registry->keepChangedStick();
            readAll(stick);  // the list, by itself
            LibraryEditSession *next =
                registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
            check(next->stage(testing::syncOntoEngine(stick)), "staged after the repair");
            const QString error = errorOf(next, [&] { next->save(); });
            check(error.isEmpty(), "saved, no question about the repair " + error.toStdString());
            registry->closeSession(id);
        }
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        QSignalSpy told(registry, &EditSessionRegistry::changedStickChanged);
        trip(media, registry, stick, [&] {
            check(testing::sqlExec(stick.db, "UPDATE Track SET rating = 60 WHERE id = 6;"), "a player writes");
            moveTime(pathFromUtf8(stick.db), std::chrono::minutes(1));
        });
        check(!told.isEmpty() || told.wait(60000), "told when it is back");
        const QVariantMap changed = registry->changedStick();
        check(changed.value(QStringLiteral("what")).toString() == QStringLiteral("the Engine DJ library has") + since
                  && !changed.value(QStringLiteral("repaired")).toBool(),
              "a player's change: " + changed.value(QStringLiteral("what")).toString().toStdString());
        registry->keepChangedStick();
        check(session->stage(testing::syncOntoEngine(stick)), "staged from what the list read");
        const auto before = everyFile(stick);
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.contains(QStringLiteral("the Engine DJ library has")), "not saved: " + error.toStdString());
        check(everyFile(stick) == before, "nothing was written");
        registry->dropChangedStick();
        registry->closeSession(id);
        readAll(stick);
        check(!StickReadMarks::instance().of(testing::stickRootOf(stick))->empty(), "the list is still open");
        registry->setOpenPages({});
        check(StickReadMarks::instance().of(testing::stickRootOf(stick))->empty(), "forgotten with the list");
        media.closeFolder(root);
    }

    // Nothing known of a library a change writes: not saved, and a read
    // after the change was staged does not vouch for it.
    for (const bool engine : {true, false}) {
        std::cout << "== nobody read " << (engine ? "Engine" : "rekordbox") << "\n";
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_unread_" + std::to_string(++number));
        const domain::Track target = testing::rekordboxTracks(stick, 1).at(0);
        const auto change = [&]() -> std::unique_ptr<gui::PendingChange> {
            if (engine) {
                return testing::syncOntoEngine(stick);
            }
            return testing::syncOntoRekordbox(stick, target, {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1234.0, "", ""}});
        };
        const QString id = QStringLiteral("unread-%1").arg(number);
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        LibraryCatalogCache::instance().tracksFor(engine ? "rekordbox" : "engine",
                                                  engine ? pathToUtf8(stick.pioneer) : stick.engineUtf8(),
                                                  LibraryCatalogCache::Detail::Full);
        check(session->stage(change()), "a change is staged");
        for (const bool readSince : {false, true}) {
            if (readSince) {
                readAll(stick);
            }
            const auto before = everyFile(stick);
            const QVariantMap saved = summaryOf(session, [&] { session->save(); });
            const QString error = saved.value(QStringLiteral("error")).toString();
            check(error.contains(QStringLiteral("can't tell whether ")
                                 + (engine ? QStringLiteral("the Engine DJ library") : QStringLiteral("the rekordbox library"))
                                 + QStringLiteral(" changed"))
                      && error.contains(QStringLiteral("Nothing was written")),
                  "not saved: " + error.toStdString());
            check(!saved.value(QStringLiteral("stickChanged")).toBool(), "and the page says so");
            check(everyFile(stick) == before && session->dirty(), "nothing was written, still staged");
        }
        session->discard();
        check(session->stage(change()), "staged again after the read");
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.isEmpty(), "saved " + error.toStdString());
        registry->closeSession(id);
    }

    // Browse shows one library, and a playlist edit goes to all three: the
    // look for the playlist is a read of the others.
    {
        std::cout << "== a playlist edit from a page that read rekordbox alone\n";
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_playlist");
        LibraryEditSession *session = registry->openSession(QStringLiteral("playlist"), QStringLiteral("GIG"),
                                                            stick.pioneerPath(), stick.enginePath());
        LibraryCatalogCache::instance().tracksFor("rekordbox", pathToUtf8(stick.pioneer), LibraryCatalogCache::Detail::Full);
        const auto create = [&](const std::string &name) {
            const auto where = gui::playlistWhereabouts(stick.pioneerPath(), stick.enginePath(), name);
            check(where.onStick.size() == 3 && where.having.isEmpty(), "three libraries, none has it");
            return std::make_unique<gui::CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), name, where.onStick);
        };
        check(session->stage(create("Made Here")), "staged");
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.isEmpty(), "saved " + error.toStdString());
        check(session->stage(create("Made Later")), "staged");
        check(testing::sqlExec(stick.db, "UPDATE Track SET rating = 60 WHERE id = 6;"), "a player writes");
        moveTime(pathFromUtf8(stick.db), std::chrono::minutes(1));
        const QString refused = errorOf(session, [&] { session->save(); });
        check(refused.contains(QStringLiteral("the Engine DJ library has")), "not saved: " + refused.toStdString());
        registry->dropChangedStick();
        registry->closeSession(QStringLiteral("playlist"));
    }

    // Browse is switched to another library with a playlist edit staged:
    // the look for the playlist had marked that library, and now the page
    // reads it and a cue is staged for its rows.
    const auto browse = [&](const std::string &first, const std::string &then, bool cueFirst, bool written) {
        std::cout << "== Browse on " << first << (cueFirst ? ", a cue and a playlist edit" : ", a playlist edit") << ", then a cue on "
                  << then << (written ? ", written to in between" : "") << "\n";
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_browse_" + std::to_string(++number));
        const domain::Track target = testing::rekordboxTracks(stick, 1).at(0);
        const QString id = QStringLiteral("browse-%1").arg(number);
        LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
        const auto show = [&](const std::string &library) {
            check(!LibraryCatalogCache::instance()
                       .tracksFor(library, library == "engine" ? stick.engineUtf8() : pathToUtf8(stick.pioneer),
                                  LibraryCatalogCache::Detail::Full)
                       .empty(),
                  library + " is shown");
        };
        const auto cueOn = [&](const std::string &library) {
            auto cue = library == "engine"
                ? testing::syncOntoEngine(stick)
                : testing::syncOntoRekordbox(stick, target, {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1234.0, "", ""}});
            return session->stage(std::make_unique<gui::OwnedChange>(QStringLiteral("addcue"), std::move(cue)));
        };
        show(first);
        check(!cueFirst || cueOn(first), "a cue is staged");
        const auto where = gui::playlistWhereabouts(stick.pioneerPath(), stick.enginePath(), "Made Here");
        check(session->stage(std::make_unique<gui::CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), "Made Here",
                                                                         where.onStick)),
              "a playlist edit is staged");
        if (written) {
            moveTime(then == "engine"       ? pathFromUtf8(stick.db)
                         : then == "rekordbox" ? stick.pioneer / "rekordbox" / "export.pdb"
                                               : stick.pioneer / "rekordbox" / "exportLibrary.db",
                     std::chrono::minutes(1));
        }
        show(then);
        check(cueOn(then), "a cue is staged on " + then);
        const auto before = everyFile(stick);
        const QString error = errorOf(session, [&] { session->save(); });
        if (written) {
            check(error.contains(since), "not saved: " + error.toStdString());
            check(everyFile(stick) == before, "nothing was written");
            registry->dropChangedStick();
        } else {
            check(error.isEmpty() && !session->dirty(), "saved " + error.toStdString());
        }
        registry->closeSession(id);
    };
    for (const auto &[first, then] : {std::pair("rekordbox", "engine"), std::pair("onelibrary", "engine"),
                                      std::pair("engine", "rekordbox"), std::pair("engine", "onelibrary")}) {
        browse(first, then, false, false);
        browse(first, then, false, true);
        browse(first, then, true, false);
    }

    // The stick goes during a save, to a player, and comes back.
    {
        std::cout << "== pulled during a save\n";
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_pulled");
        LibraryEditSession *session = registry->openSession(QStringLiteral("pulled"), QStringLiteral("GIG"),
                                                            stick.pioneerPath(), stick.enginePath());
        readAll(stick);
        auto rest = testing::syncOntoEngine(stick);
        check(session->stage(std::make_unique<PulledWhileWriting>(stick, rest->owner())) && session->stage(std::move(rest)),
              "two changes are staged");
        summaryOf(session, [&] { session->save(); });
        check(session->dirty() && !fs::exists(pathFromUtf8(stick.db)), "precondition: one is left, the stick is out");
        PulledWhileWriting::move(stick, true);
        check(testing::sqlExec(stick.db, "UPDATE Track SET rating = 60 WHERE id = 6;"), "a player writes");
        moveTime(pathFromUtf8(stick.db), std::chrono::minutes(1));
        for (const bool readSince : {false, true}) {
            if (readSince) {
                readAll(stick);
            }
            const auto before = everyFile(stick);
            const QString error = errorOf(session, [&] { session->save(); });
            check(error.contains(QStringLiteral("taken out during the last save"))
                      && error.contains(QStringLiteral("Undo Last Save")),
                  "the rest is not saved: " + error.toStdString());
            check(everyFile(stick) == before && session->dirty(), "nothing was written, still staged");
        }
        check(session->canUndo() && session->saveCutOff(), "Undo Last Save is there, and why");
        session->discard();
        // The page still shows its old rows: a look for a playlist does not
        // vouch for them.
        StickReadMarks::instance().forget(testing::stickRootOf(stick));
        gui::playlistWhereabouts(stick.pioneerPath(), stick.enginePath(), "Anything");
        check(session->stage(testing::syncOntoEngine(stick)), "staged from the old rows");
        const QString refused = errorOf(session, [&] { session->save(); });
        check(refused.contains(QStringLiteral("can't tell whether")), "not saved: " + refused.toStdString());
        session->discard();
        readAll(stick);
        check(session->stage(testing::syncOntoEngine(stick)), "staged from what is there now");
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.isEmpty(), "saved " + error.toStdString());
        registry->closeSession(QStringLiteral("pulled"));
    }

    // A read nobody asked for, the stick list's badge or the cache's reading
    // ahead, has m.db open when the write begins (#639): the write stops it
    // and waits for it, and it is asked for again afterwards. One that does
    // not listen is waited for until Cancel, until the stick is pulled, or
    // until Seabass quits. Last of all, as there is no way back from quitting.
    {
        HeldRead held;
        LibraryCatalogCache cache(
            [&held](LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
                    std::vector<domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                    application::ProgressReporter &progress, application::CancellationToken cancel) {
                if (format == "engine") {
                    held.read(cancel);
                }
                LibraryCatalogCache::realStageForTesting()(stage, format, path, tracks, notes, progress, cancel);
            },
            LibraryCatalogCache::realMtimeForTesting());
        LibraryCatalogCache::setInstanceForTesting(&cache);
        const auto quiet = [&cache] {
            cache.waitUntilPrefetchIdle();
            check(gui::RunningReads::instance().waitForAll(std::chrono::minutes(5)), "nothing reads the stick");
        };
        for (const std::string how : {"save", "undo", "throws", "cancel", "pull", "quit"}) {
            std::cout << "== a read is on, " << how << "\n";
            const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "stick_changed_held_" + how);
            const QString root = gui::pathToQString(stick.root);
            check(media.openFolder(root).isEmpty(), "the folder is listed");
            const QString id = media.libraryIdForMountPoint(root);
            LibraryEditSession *session =
                registry->openSession(id, QStringLiteral("GIG"), stick.pioneerPath(), stick.enginePath());
            readAll(stick);
            if (how == "throws") {
                check(session->stage(std::make_unique<ThrowsWhileWriting>(stick)), "a change is staged");
            } else {
                check(session->stage(testing::syncOntoEngine(stick)), "a change is staged");
            }
            const bool undo = how == "undo";
            if (undo) {
                const QString error = errorOf(session, [&] { session->save(); });
                check(error.isEmpty(), "saved " + error.toStdString());
                quiet();
            }
            const auto before = everyFile(stick);
            // Read anew: what the cache holds needs no file.
            cache.invalidateEveryCatalogOn(testing::stickRootOf(stick));
            const bool listens = how == "save" || how == "throws" || undo;
            held.arm(stick.db, listens);
            if (undo) {
                cache.prefetch("engine", stick.engineUtf8());
            } else {
                media.refreshSyncNeeded();
            }
            check(held.waitUntilOn(), "precondition: m.db is open for a read");
            const int asked = held.times();

            QVariantMap summary;
            if (listens) {
                summary = summaryOf(session, [&] { undo ? session->undoLastSave() : session->save(); });
                check(!held.on(), "the read was over by the end");
                check(held.wasStopped(), "stopped by the write");
            } else {
                summary = summaryOf(session, [&] {
                    session->save();
                    QTimer::singleShot(500, session, [session, how, root, &held] {
                        check(session->writing() && held.on(), "the save waits for the read");
                        if (how == "cancel") {
                            session->cancelWrite();
                        } else if (how == "quit") {
                            gui::AsyncWorkers::instance().beginShutdown();
                        } else {
                            gui::StickEvents::instance().announceStickGone(root);
                        }
                    });
                });
                check(held.on(), "precondition: the read is still on");
                check(everyFile(stick) == before, "nothing was written");
            }
            const QString error = summary.value(QStringLiteral("error")).toString();
            if (how == "save") {
                check(error.isEmpty() && !session->dirty(), "saved " + error.toStdString());
                check(everyFile(stick) != before, "and it wrote");
            } else if (undo) {
                check(error.isEmpty(), "undone " + error.toStdString());
                check(everyFile(stick) != before, "and it wrote");
            } else if (how == "cancel") {
                check(error.isEmpty() && summary.value(QStringLiteral("cancelled")).toBool(), "cancelled " + error.toStdString());
                check(session->dirty() && !session->writing(), "still staged");
            } else if (how == "throws") {
                check(error.contains(QStringLiteral("the write broke off")), "not saved: " + error.toStdString());
            } else if (how == "quit") {
                check(error.contains(QStringLiteral("Seabass is quitting")), "not saved: " + error.toStdString());
                check(session->dirty() && !session->writing(), "still staged");
            } else {
                check(error.contains(QStringLiteral("taken out before anything was written")), "not saved: " + error.toStdString());
                check(session->dirty() && !session->writing(), "still staged");
            }
            held.release();
            if (how == "cancel" || how == "throws") {
                check(QTest::qWaitFor([&] { return held.times() > asked; }, 60000), "the badge is asked for again");
            }
            quiet();
            registry->dropChangedStick();
            session->discard();
            registry->closeSession(id);
            media.closeFolder(root);
        }
        QCoreApplication::processEvents();
        quiet();
        LibraryCatalogCache::setInstanceForTesting(nullptr);
    }

    registry->setMediaController(nullptr);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    std::cout << (failures == 0 ? "stick_changed_test: all passed\n"
                                : "stick_changed_test: " + std::to_string(failures) + " wrong\n");
    return failures == 0 ? 0 : 1;
}
