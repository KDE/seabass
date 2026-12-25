// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health, "Tracks not in any playlist", on a stick with two files
// whose names differ only in how an accent is stored (#473): each is a track
// of its own, and deleting one leaves the other's rows. Where the stick
// cannot tell which of the two a library means, neither is deleted. From the
// scan to Save, with the page's own controller.

#include "nothing_else_running.hpp"
#include "twin_files_fixture.hpp"

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_consistency_controller.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

#include <QGuiApplication>
#include <QSignalSpy>
#include <QTest>
#include <QVariantMap>

#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <utility>

using namespace seabass;
using testing::requireTwin;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        ++failed;
    }
}

}  // namespace

int main(int argc, char **argv)
{
    tests::assumeNothingElseRunning();
    QGuiApplication app(argc, argv);
    requireTwin(argc == 2, "the fixture library is named");
    testing::sandboxSeabassHome(testing::scratchRoot() / "health_twin_files_home");
    const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "health_twin_files");

    // Two in no playlist, in every library. Two of which Engine has one in a
    // playlist. Two with a third spelling that names neither. The same with
    // one of the two in no library.
    const auto both = testing::makeTwinFiles(stick.root, "both");
    if (!both) {
        return EXIT_SUCCESS;
    }
    const auto one = testing::makeTwinFiles(stick.root, "one");
    const auto unsure = testing::makeTwinFiles(stick.root, "unsure");
    const auto unlisted = testing::makeTwinFiles(stick.root, "unlisted");
    for (const auto &[relative, title] : {std::pair{both->composed, "Both composed"}, {both->decomposed, "Both decomposed"}}) {
        testing::plantRekordboxRow(stick, relative, title);
        testing::plantOneLibraryRow(stick, relative, title);
        testing::plantEngineRowFor(stick, relative, title);
    }
    testing::plantRekordboxRow(stick, one->composed, "One composed");
    testing::plantEngineRowFor(stick, one->decomposed, "One decomposed", "Twin Kept");
    testing::plantRekordboxRow(stick, unsure->composed, "Unsure composed");
    testing::plantEngineRowFor(stick, unsure->decomposed, "Unsure decomposed");
    testing::plantOneLibraryRow(stick, "Contents/Twins/UNSURE\xC3\xA9.mp3", "Unsure third");
    testing::plantRekordboxRow(stick, unlisted->composed, "Unlisted composed");
    testing::plantOneLibraryRow(stick, "Contents/Twins/UNLISTED\xC3\xA9.mp3", "Unlisted third");

    auto *registry = gui::EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(stick.pioneerPath()), QStringLiteral("STICK"),
                                          stick.pioneerPath(), stick.enginePath());
    requireTwin(session != nullptr, "the stick's edit session");
    gui::LibraryConsistencyController health;
    health.scan(stick.pioneerPath(), stick.enginePath(), {});
    requireTwin(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the scan ends");
    QCoreApplication::processEvents();
    requireTwin(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());
    requireTwin(health.stickHasPlaylists(), "the stick has playlists");

    // Each planted file's line: its path, and the libraries listing it.
    std::map<std::string, std::pair<QString, QString>> listed;
    for (const QVariant &line : health.noPlaylistTracks()) {
        const QVariantMap track = line.toMap();
        listed[track["title"].toString().toStdString()] = {track["filePath"].toString(), track["libraries"].toString()};
    }
    requireTwin(listed.count("Both composed") == 1, "the first of the two is listed");
    check(listed.count("Both decomposed") == 1, "and the other has a line of its own");
    for (const char *title : {"Both composed", "Both decomposed"}) {
        check(listed[title].second.count(QLatin1Char(',')) == 2,
              std::string(title) + " is in three libraries: " + listed[title].second.toStdString());
    }
    check(listed.count("One composed") == 1 && listed.count("One decomposed") == 0,
          "one in a playlist takes only itself off the list");

    // Act: one of the two, and all of the three that cannot be told apart.
    const auto before = testing::rowsOnStick(stick);
    QStringList chosen{listed["Both composed"].first};
    for (const char *title : {"Unsure composed", "Unsure decomposed", "Unsure third"}) {
        if (listed.count(title) == 1) {
            chosen << listed[title].first;
        }
    }
    check(chosen.size() == 2, "the three that cannot be told apart are one line");
    health.deleteTracksInNoPlaylist(chosen);
    check(health.noPlaylistStagedCount() == 1, "only the first is staged");
    check(health.statusMessage().contains(QStringLiteral("is not deleted: the stick may have more than one file of this name")),
          "and the page says why the other is not: " + health.statusMessage().toStdString());
    QSignalSpy saved(session, &gui::LibraryEditSession::saveFinished);
    session->save();
    requireTwin(QTest::qWaitFor([&] { return saved.count() > 0; }, 120000), "the save ends");
    const QString error = saved.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString();
    requireTwin(error.isEmpty(), "the save goes through: " + error.toStdString());

    // Assert
    const auto after = testing::rowsOnStick(stick);
    check(after == testing::withoutTitle(before, "Both composed"), "only the chosen file's rows are gone");
    check(before.size() == after.size() + 3, "one in each library, not " + std::to_string(before.size() - after.size()));
    const infrastructure::cleanup::PendingDeletionManifest manifest(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stick.root)));
    const auto pending = manifest.list();
    check(pending.size() == 1 && pending.front().filePath == listed["Both composed"].first.toStdString(),
          "and only its file waits to be deleted");

    // Nothing but what cannot be told apart: an error, nothing staged.
    if (listed.count("Unsure composed") == 1) {
        requireTwin(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the page is done with the save");
        health.scan(stick.pioneerPath(), stick.enginePath(), {});
        requireTwin(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the second scan ends");
        QCoreApplication::processEvents();
        for (const char *title : {"Unsure composed", "Unlisted composed"}) {
            health.deleteTracksInNoPlaylist({listed[title].first});
            check(health.noPlaylistStagedCount() == 0 && !session->dirty(), std::string(title) + ": nothing is staged for it alone");
            check(health.errorMessage().contains(QStringLiteral("Library Health")), std::string(title) + ": and the page says what to do");
        }
    }

    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
