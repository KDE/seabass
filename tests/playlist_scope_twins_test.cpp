// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Kid in the folder Odd and a top-level "Odd/Kid" have one path (#324).
// Duplicates, Sync, the stray cues page and Beat Grids & Waveforms list the
// two apart and take the one that is picked. Limited to the path alone (one
// remembered from another page) they would work on the tracks of both: they
// say which two there are instead, and list nothing.

#include "engine_change_fixture.hpp"
#include "gui/beat_grids_controller.hpp"
#include "gui/cleanup_controller.hpp"
#include "gui/library_consistency_controller.hpp"
#include "gui/playlist_scope.hpp"
#include "gui/sync_controller.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"

#include <QGuiApplication>
#include <QTest>

#include <djinterop/djinterop.hpp>

#include <cstdlib>
#include <iostream>

using namespace seabass;
using namespace seabass::gui;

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

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

// Asked, then waited for. Queued endings land before busy is looked at
// again.
template <typename Controller>
void settle(Controller &controller, const std::string &what)
{
    require(QTest::qWaitFor([&] { return !controller.busy(); }, seabass::tests::HangLimitMs), what + ": the scan ends");
    QCoreApplication::processEvents();
}

QString inFolder(const QString &path)
{
    return path + QStringLiteral(" (Kid in %1)").arg(path.section(QLatin1Char('/'), 0, 0));
}

QString atTop(const QString &path)
{
    return path + QStringLiteral(" (top level)");
}

template <typename Controller>
void refused(Controller &controller, const QString &playlist, const std::string &what)
{
    const QString folder = playlist.section(QLatin1Char('/'), 0, 0);
    const QString says = controller.errorMessage();
    check(says.contains(QStringLiteral("\"Kid\" in the folder \"%1\"").arg(folder))
              && says.contains(QStringLiteral("\"%1\" at the top level").arg(playlist))
              && says.contains(QStringLiteral("rename one in rekordbox or Engine")),
          what + ": says which two, not: " + says.toStdString());
    check(controller.playlistNames().contains(inFolder(playlist)) && controller.playlistNames().contains(atTop(playlist))
              && !controller.playlistNames().contains(playlist)
              && controller.playlistNames().contains(QStringLiteral("Only")),
          what + ": the picker lists both, and the others");
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const auto stick = testing::makeEngineChangeStick(pathFromUtf8(argv[1]), "playlist_scope_twins");

    std::vector<std::uint32_t> rows;
    for (const domain::Track &track :
         infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
        if (!track.filePath.empty() && rows.size() < 3) {
            rows.push_back(static_cast<std::uint32_t>(std::stoul(track.sourceId)));
        }
    }
    const auto theirs = infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()).readAll();
    require(rows.size() == 3 && !theirs.empty(), "the fixture has tracks");
    {
        infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"));
        // Both in rekordbox.
        const auto odd = pdb.createPlaylist(0, "Odd", true);
        pdb.appendPlaylistEntries(pdb.createPlaylist(odd, "Kid", false), {rows[0]});
        pdb.appendPlaylistEntries(pdb.createPlaylist(0, "Odd/Kid", false, std::nullopt, /*titleMayHoldSlash=*/true), {rows[1]});
        // One in each library.
        const auto farFolder = pdb.createPlaylist(0, "Far", true);
        pdb.appendPlaylistEntries(pdb.createPlaylist(farFolder, "Kid", false), {rows[0]});
        pdb.appendPlaylistEntries(pdb.createPlaylist(0, "Only", false), {rows[2]});
        require(pdb.commit(), "rekordbox's playlists are written");
        auto db = djinterop::engine::load_database(stick.engineUtf8());
        auto twin = db.create_root_playlist("Far/Kid");
        twin.add_track_back(*db.track_by_id(std::stoll(theirs.front().sourceId)));
    }
    const QString pioneer = stick.pioneerPath();
    const QString engine = stick.enginePath();
    const QString inOne = QStringLiteral("Odd/Kid");
    const QString across = QStringLiteral("Far/Kid");
    const QString only = QStringLiteral("Only");

    {
        CleanupController cleanup;
        const auto scan = [&](const QString &playlist) {
            cleanup.scan(QStringLiteral("rekordbox"), pioneer, playlist);
            settle(cleanup, "duplicates");
        };
        scan({});
        check(cleanup.errorMessage().isEmpty(), "duplicates: the whole library is read");
        scan(inOne);
        refused(cleanup, inOne, "duplicates");
        check(cleanup.playlistRefused(), "duplicates: the page is told to stay on it");
        check(cleanup.plansModel()->rowCount() == 0, "duplicates: nothing is listed");
        for (const QString &one : {inFolder(inOne), atTop(inOne)}) {
            scan(one);
            check(cleanup.errorMessage().isEmpty(), "duplicates: one of the two is looked through");
        }
        scan(only);
        check(cleanup.errorMessage().isEmpty(), "duplicates: one playlist is looked through");
    }
    {
        SyncController sync;
        const auto analyze = [&](const QString &playlist) {
            sync.analyze(pioneer, engine, playlist);
            settle(sync, "sync");
        };
        for (const QString &playlist : {inOne, across}) {
            analyze(playlist);
            refused(sync, playlist, "sync");
            check(sync.playlistRefused(), "sync: the page is told to stay on it");
            check(sync.planCount() == 0 && sync.rekordboxTrackCount() == 0 && sync.engineTrackCount() == 0,
                  "sync: nothing is compared");
        }
        for (const QString &one : {inFolder(inOne), atTop(inOne), inFolder(across)}) {
            analyze(one);
            check(sync.errorMessage().isEmpty() && sync.rekordboxTrackCount() == 1,
                  "sync: only the track of " + one.toStdString());
        }
        analyze(atTop(across));
        check(sync.errorMessage().isEmpty() && sync.rekordboxTrackCount() == 0 && sync.engineTrackCount() == 1,
              "sync: only Engine's track of its own");
        analyze(only);
        check(sync.errorMessage().isEmpty() && sync.rekordboxTrackCount() == 1, "sync: one playlist is compared");
    }
    {
        LibraryConsistencyController health;
        health.setScanDepth(LibraryConsistencyController::CuesOnly);
        const auto scan = [&](const QString &playlist) {
            health.scan(pioneer, engine, playlist);
            settle(health, "stray cues");
        };
        scan({});
        check(health.errorMessage().isEmpty(), "stray cues: the whole library is read");
        for (const QString &playlist : {inOne, across}) {
            scan(playlist);
            refused(health, playlist, "stray cues");
            check(health.playlistRefused(), "stray cues: the page is told nothing was checked");
            check(health.junkCuesModel()->rowCount() == 0, "stray cues: nothing is listed");
        }
        for (const QString &one : {inFolder(inOne), atTop(inOne), inFolder(across), atTop(across)}) {
            scan(one);
            check(health.errorMessage().isEmpty(), "stray cues: one of the two is looked through");
        }
        scan(only);
        check(health.errorMessage().isEmpty(), "stray cues: one playlist is looked through");
    }
    {
        // More than two of one path: the count, and each of them.
        domain::TrackScope scope = domain::TrackScope::playlist("A/B/C");
        std::vector<domain::Track> tracks(3);
        tracks[0].playlists = {{"A/B/C", 0, 0, {"A", "B", "C"}}};
        tracks[1].playlists = {{"A/B/C", 0, 0, {"A/B", "C"}}};
        tracks[2].playlists = {{"A/B/C", 0, 0, {"A/B/C"}}};
        scope.see(tracks);
        const QString says = ambiguousPlaylistText(QStringLiteral("A/B/C"), scope);
        check(says.startsWith(QStringLiteral("3 playlists on this stick")) && says.contains(QStringLiteral("\"A/B/C\" at the top level"))
                  && says.contains(QStringLiteral("rename all but one")),
              "three that read the same: " + says.toStdString());
    }
    {
        BeatGridsController grids;
        grids.load(pioneer, engine);
        require(QTest::qWaitFor([&] { return !grids.loading(); }, seabass::tests::HangLimitMs), "beat grids: the library is read");
        QCoreApplication::processEvents();
        const QStringList names = grids.playlistNames();
        check(names.contains(inFolder(inOne)) && names.contains(atTop(inOne)) && !names.contains(inOne),
              "beat grids: lists both");
        for (const QString &one : {inFolder(inOne), atTop(inOne)}) {
            check(grids.playlistTrackCounts().value(one).toInt() == 1, "beat grids: each has its own track");
        }
    }
    if (failed == 0) {
        std::cout << "a page takes the one picked of two playlists that read the same, or refuses (#324) OK\n";
    }
    return failed == 0 ? 0 : 1;
}
