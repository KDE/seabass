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

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "engine_change_fixture.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/running_reads.hpp"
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

    registry->setMediaController(nullptr);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    std::cout << (failures == 0 ? "stick_changed_test: all passed\n"
                                : "stick_changed_test: " + std::to_string(failures) + " wrong\n");
    return failures == 0 ? 0 : 1;
}
