// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #413 on real databases: a save of cues onto OneLibrary, a rekordbox
// analysis file and Engine, all libraries read again as the pages do, then
// Undo Last Save. Nobody else wrote, so no question may come, and every
// table is as it was. Then the same with one row changed by "a player" in
// between, which has to be asked about.
//
// argv[1]: tests/fixtures/anonymized_library, of which a copy is used.

#include <QCoreApplication>
#include <QSignalSpy>

#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <system_error>

#include "engine_change_fixture.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "rekordbox_baseline_fixture.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using gui::EditSessionRegistry;
using gui::LibraryCatalogCache;
using gui::LibraryEditSession;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

constexpr const char *InformationButCounter =
    "SELECT id, uuid, schemaVersionMajor, schemaVersionMinor, schemaVersionPatch, currentPlayedIndiciator FROM Information;";

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "WRONG ") << what << "\n";
    failures += ok ? 0 : 1;
}

QString errorOf(LibraryEditSession *session, const std::function<void()> &start)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    start();
    if (finished.isEmpty() && !finished.wait(600000)) {
        return QStringLiteral("it did not end");
    }
    return finished.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString();
}

// The analysis files of one track, all of them.
std::string analysisOf(const testing::EngineChangeStick &stick, const domain::Track &track)
{
    const fs::path file = stick.root / pathFromUtf8(track.analysisFile).relative_path();
    std::map<std::string, std::string> files;
    for (const auto &entry : fs::directory_iterator(file.parent_path())) {
        files[pathToUtf8(entry.path())] = testing::fileBytes(entry.path());
    }
    std::string all;
    for (const auto &[name, bytes] : files) {
        all += name + bytes;
    }
    return all;
}

void readAgain(const testing::EngineChangeStick &stick)
{
    auto &cache = LibraryCatalogCache::instance();
    cache.invalidateEveryCatalogOn(testing::stickRootOf(stick));
    const auto full = LibraryCatalogCache::Detail::Full;
    check(!cache.tracksFor("rekordbox", pathToUtf8(stick.pioneer), full).empty(), "rekordbox is read again");
    check(!cache.tracksFor("onelibrary", pathToUtf8(stick.pioneer), full).empty(), "OneLibrary is read again");
    check(!cache.tracksFor("engine", stick.engineUtf8(), full).empty(), "Engine is read again");
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: undo_real_databases_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path scratch = testing::scratchRoot() / "undo_real_databases_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    for (const bool player : {false, true}) {
        std::cout << (player ? "a player wrote to Engine in between\n" : "nobody else wrote\n");
        const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), player ? "undo_real_player" : "undo_real");
        const fs::path one = stick.pioneer / "rekordbox" / "exportLibrary.db";
        const std::string oneBefore = testing::fileBytes(one);
        const auto target = testing::rekordboxTracks(stick, 1).at(0);
        const std::string analysis = analysisOf(stick, target);
        const auto engineBefore = testing::dumpDatabase(stick.db);
        const auto informationBefore = testing::sqlRows(stick.db, InformationButCounter);

        auto *registry = EditSessionRegistry::instance();
        LibraryEditSession *session = registry->openSession(player ? QStringLiteral("real-player") : QStringLiteral("real"),
                                                            QStringLiteral("REAL"), stick.pioneerPath(), stick.enginePath());
        readAgain(stick);  // as the page does: without it nothing is saved (#627)
        check(session->stage(testing::syncOntoRekordbox(
                  stick, target, {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1234.0, "", ""}}))
                  && session->stage(testing::syncOntoEngine(stick)),
              "two changes staged");
        const QString error = errorOf(session, [&] { session->save(); });
        check(error.isEmpty() && session->canUndo(), "saved " + error.toStdString());
        check(analysisOf(stick, target) != analysis, "precondition: the analysis file changed");
        check(testing::dumpDatabase(stick.db) != engineBefore, "precondition: Engine changed");
        check(testing::fileBytes(one) != oneBefore, "precondition: OneLibrary changed");
        readAgain(stick);
        if (player) {
            check(testing::sqlExec(stick.db, "UPDATE Track SET rating = 60 WHERE id = 6;"), "the player's row");
            // A minute later: within two seconds, as FAT keeps times, a
            // write of the same size is not told from the save's own.
            fs::last_write_time(pathFromUtf8(stick.db), fs::last_write_time(pathFromUtf8(stick.db)) + std::chrono::minutes(1));
        }

        QSignalSpy asked(session, &LibraryEditSession::undoNeedsAnswer);
        if (player) {
            session->undoLastSave();
            check(asked.size() == 1 && asked.first().at(0).toStringList() == QStringList{QStringLiteral("the Engine DJ library")},
                  "it asks, and names Engine alone");
        } else {
            const QString undone = errorOf(session, [&] {
                session->undoLastSave();
                if (!asked.isEmpty()) {
                    std::cout << "asked about: "
                              << asked.first().at(0).toStringList().join(QStringLiteral(", ")).toStdString() << "\n";
                    session->undoLastSave(true);
                }
            });
            check(asked.isEmpty(), "no question");
            check(undone.isEmpty(), "undone " + undone.toStdString());
            check(analysisOf(stick, target) == analysis, "the analysis file is back");
            // But for the import counter in Information: an undo is a save
            // too, and every save leaves it level with export.pdb.
            const auto left = testing::differences(engineBefore, testing::dumpDatabase(stick.db));
            const bool back = left.empty() || (left.size() == 1 && left[0].table == "Information");
            check(back, "Engine is back, every table");
            if (!back) {
                testing::printDifferences(left);
            }
            check(testing::sqlRows(stick.db, InformationButCounter) == informationBefore, "and Information but its counter");
            check(testing::fileBytes(one) == oneBefore, "OneLibrary is back, every byte");
        }
        registry->closeSession(session->libraryId());
        // Seabass's log may still be written there: what stays goes with
        // the scratch folder.
        std::error_code ec;
        fs::remove_all(stick.root, ec);
    }
    std::error_code ec;
    fs::remove_all(scratch, ec);
    std::cout << (failures == 0 ? "undo_real_databases_test: all passed\n"
                                : "undo_real_databases_test: " + std::to_string(failures) + " wrong\n");
    return failures == 0 ? 0 : 1;
}
