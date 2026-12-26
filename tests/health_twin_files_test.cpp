// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health, "Tracks not in any playlist", on a stick with two files
// whose names differ only in how an accent is stored (#473): each is a track
// of its own, and deleting one leaves the other's rows. Where the stick
// cannot tell which of the two a library means, neither is deleted. From the
// scan to Save, with the page's own controller.
//
// And "Playlists" on the same stick (#475): following a library never adds or
// takes out the other of two such files.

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

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>

using namespace seabass;
using testing::requireTwin;

namespace
{

int failed = 0;

const std::string ThereThird = "Contents/Twins/THERE\xC3\xA9.mp3";  // never listed

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        ++failed;
    }
}

// Playlists for "Playlists", each in the libraries it names; OneLibrary has
// none of them, so every one is a finding whatever the paths are taken for.
void plantPlaylists(const testing::EngineChangeStick &stick)
{
    // rekordbox has the composed one in the playlist, Engine the other.
    const auto follow = testing::makeTwinFiles(stick.root, "follow");
    testing::plantRekordboxRow(stick, follow->composed, "Follow composed", "Twin Follow");
    testing::plantEngineRowFor(stick, follow->composed, "Follow composed");
    testing::plantEngineRowFor(stick, follow->decomposed, "Follow decomposed", "Twin Follow");
    // Both have "anchor" in it, and Engine a file rekordbox does not list.
    const auto anchor = testing::makeTwinFiles(stick.root, "anchor");
    const auto kept = testing::makeTwinFiles(stick.root, "kept");
    testing::plantRekordboxRow(stick, anchor->composed, "Anchor composed", "Twin Out");
    testing::plantEngineRowFor(stick, anchor->composed, "Anchor composed", "Twin Out");
    testing::plantRekordboxRow(stick, kept->composed, "Kept composed");
    testing::plantEngineRowFor(stick, kept->decomposed, "Kept decomposed", "Twin Out");
    // Engine's third spelling could be either file.
    const auto doubt = testing::makeTwinFiles(stick.root, "doubt");
    testing::plantRekordboxRow(stick, doubt->composed, "Doubt composed", "Twin Unsure");
    testing::plantEngineRowFor(stick, doubt->decomposed, "Doubt decomposed");
    testing::plantEngineRowFor(stick, "Contents/Twins/DOUBT\xC3\xA9.mp3", "Doubt third");
    // The same, and the third opens too, as exFAT does it: none is missing.
    const auto there = testing::makeTwinFiles(stick.root, "there");
    testing::plantRekordboxRow(stick, there->composed, "There composed", "Twin There");
    testing::plantEngineRowFor(stick, there->decomposed, "There decomposed");
    testing::plantEngineRowFor(stick, ThereThird, "There third");
    if (const auto third = stick.root / pathFromUtf8(ThereThird); !std::filesystem::exists(third)) {
        std::ofstream(third, std::ios::binary) << "the composed one";
    }
    // One file, spelled in two ways.
    const std::string single = "Contents/Twins/single\xC3\xA9.mp3";
    std::ofstream(stick.root / pathFromUtf8(single), std::ios::binary) << "the only one";
    testing::plantRekordboxRow(stick, single, "Single", "Twin Single");
    testing::plantEngineRowFor(stick, "Contents/Twins/singlee\xCC\x81.mp3", "Single");
}

// The finding for the playlist `name`, and what following rekordbox does.
std::pair<QVariantMap, QVariantMap> followingRekordbox(const gui::LibraryConsistencyController &health, const QString &name)
{
    for (const QVariant &item : health.playlistDifferences()) {
        const QVariantMap difference = item.toMap();
        if (difference["name"].toString() != name) {
            continue;
        }
        for (const QVariant &reference : difference["references"].toList()) {
            if (reference.toMap()["format"].toString() == QStringLiteral("rekordbox")) {
                return {difference, reference.toMap()};
            }
        }
    }
    requireTwin(false, name.toStdString() + " is a finding, and rekordbox can be followed");
    return {};
}

void checkPlaylists(const gui::LibraryConsistencyController &health, bool folds)
{
    {
        const auto [difference, follow] = followingRekordbox(health, QStringLiteral("Twin Follow"));
        check(follow["adds"].toInt() == 1, "the file rekordbox has in the playlist goes into Engine's, not "
                                               + std::to_string(follow["adds"].toInt()));
        check(follow["removes"].toInt() == 0 && follow["swaps"].toInt() == 0, "and the other one stays there");
    }
    {
        const auto [difference, follow] = followingRekordbox(health, QStringLiteral("Twin Out"));
        check(follow["removes"].toInt() == 0, "a file rekordbox does not list is not taken out of Engine's playlist");
        check(follow["adds"].toInt() == 0, "and nothing goes in");
    }
    {
        const auto [difference, follow] = followingRekordbox(health, QStringLiteral("Twin Unsure"));
        check(follow["adds"].toInt() == 0 && follow["creates"].toStringList().isEmpty(),
              "nothing is made of a file that cannot be told from another");
        check(difference["unsureTracks"].toInt() == 1, "and the finding says there is one");
        check(difference["twoFiles"].toInt() == (folds ? 1 : 0), "beside a missing file it is not two that are there");
    }
    {
        const auto [difference, follow] = followingRekordbox(health, QStringLiteral("Twin There"));
        check(follow["adds"].toInt() == 0 && follow["creates"].toStringList().isEmpty(), "nor with every file there");
        check(difference["unsureTracks"].toInt() == 1 && difference["twoFiles"].toInt() == 1,
              "and the finding says that none is missing");
    }
    {
        const auto [difference, follow] = followingRekordbox(health, QStringLiteral("Twin Single"));
        check(follow["creates"].toStringList().size() == 1 && follow["adds"].toInt() == 1,
              "one file spelled in two ways is one track");
        check(difference["unsureTracks"].toInt() == 0, "and nothing is unsure about it");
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
    // one of the two in no library. And two with a third spelling that opens
    // as one of them, as exFAT does it: a file the folder does not list.
    const auto both = testing::makeTwinFiles(stick.root, "both");
    if (!both) {
        return EXIT_SUCCESS;
    }
    const auto one = testing::makeTwinFiles(stick.root, "one");
    const auto unsure = testing::makeTwinFiles(stick.root, "unsure");
    const auto unlisted = testing::makeTwinFiles(stick.root, "unlisted");
    const auto pair = testing::makeTwinFiles(stick.root, "pair");
    const std::string pairThird = "Contents/Twins/PAIR\xC3\xA9.mp3";
    const std::filesystem::path pairThirdFile = stick.root / pathFromUtf8(pairThird);
    const bool pairThirdMade = !std::filesystem::exists(pairThirdFile);
    if (pairThirdMade) {
        std::ofstream(pairThirdFile, std::ios::binary) << "the composed one";
    }
    infrastructure::paths::setFolderListingRuleForTesting([&](const std::filesystem::path &, std::set<std::string> &names) {
        names.erase(pathToUtf8(pairThirdFile.filename()));
        names.erase(ThereThird.substr(ThereThird.rfind('/') + 1));  // path-ok: a file's name
    });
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
    testing::plantRekordboxRow(stick, pair->composed, "Pair composed");
    testing::plantOneLibraryRow(stick, pairThird, "Pair third");

    // On a disk folding case the third spellings open, and no file is missing.
    const bool folds = std::filesystem::exists(stick.root / pathFromUtf8("Contents/Twins/UNSURE\xC3\xA9.mp3"));
    const QString twoFiles = QStringLiteral("stays: two files on the stick have almost the same name");
    const QString missingFile = QStringLiteral("is not deleted: the stick may have more than one file of this name");
    plantPlaylists(stick);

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
    checkPlaylists(health, folds);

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
    check(health.statusMessage().contains(folds ? twoFiles : missingFile),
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
            check(folds || !health.errorMessage().contains(QStringLiteral("Rename or remove")),
                  std::string(title) + ": a missing file is not two that are there: " + health.errorMessage().toStdString());
        }
        // Two files that are there, and nothing missing for Library Health
        // to settle: the way out is to give one another name.
        const QString pairFile = listed["Pair composed"].first;
        health.deleteTracksInNoPlaylist({pairFile});
        check(health.noPlaylistStagedCount() == 0, "it is not staged");
        QString said = health.errorMessage();
        check(said.contains(QStringLiteral("\"Pair composed\" ") + twoFiles)
                  && said.contains(QStringLiteral("\n1. Rename or remove one of them %1.\n2. Check the stick again")
                                    .arg(QLatin1String(infrastructure::paths::RenameTwinWhere))),
              "and the page says the way out: " + said.toStdString());
        if (!folds) {
            health.deleteTracksInNoPlaylist({listed["Unsure composed"].first, pairFile});
            said = health.errorMessage();
            check(said.contains(QStringLiteral("\"Unsure composed\" ") + missingFile)
                      && said.contains(QStringLiteral("\"Pair composed\" ") + twoFiles),
                  "each beside the other says its own: " + said.toStdString());
        }
        // Followed: the track can be deleted. The file left could be its own,
        // stored another way (#501), so its entry is named as that and not
        // as missing one. Engine has an entry of its own for the file left
        // of "follow", so the other one there is missing its file.
        std::filesystem::rename(stick.root / pathFromUtf8(pair->composed), stick.root / "Contents" / "Twins" / "renamed.mp3");
        if (pairThirdMade) {
            std::filesystem::remove(pairThirdFile);
        }
        std::filesystem::rename(stick.root / pathFromUtf8("Contents/Twins/follow\xC3\xA9.mp3"),
                                stick.root / "Contents" / "Twins" / "renamed too.mp3");
        health.scan(stick.pioneerPath(), stick.enginePath(), {});
        requireTwin(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the third scan ends");
        QCoreApplication::processEvents();
        const auto &issues = health.issuesModel()->issues();
        const auto missing = [&issues](const std::string &format, const std::string &title) {
            return std::any_of(issues.begin(), issues.end(), [&](const auto &issue) {
                return std::any_of(issue.brokenGroup.begin(), issue.brokenGroup.end(), [&](const domain::Track &row) {
                    return row.title == title && row.format == format;
                });
            });
        };
        check(!missing("rekordbox", "Pair composed") && health.otherAccentForm().contains(pairFile),
              "with one renamed, its entry is named as stored another way");
        check(missing("engine", "Follow composed"), "an entry is missing its file where the other one has an entry too");
        health.deleteTracksInNoPlaylist({pairFile});
        check(health.noPlaylistStagedCount() == 1, "and it is no longer in doubt: " + health.errorMessage().toStdString());
        health.unstageTracksInNoPlaylist();
    }

    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
