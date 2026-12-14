// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// PlaylistExportController (#347) with the real edit session: an answer
// given while the export is still being prepared supersedes the run in
// hand. Two copies of the fixture stick, each with the same playlist of
// one track; the export is prepared, and before its answer can come the
// playlist that exists on B is answered with a new name. The overview is
// published once, from the second run: B's playlist under the new name.
// The first run's answer (the playlist as it is, nothing chosen) is never
// served. Both calls are made on this thread before the event loop runs,
// so the first run's answer cannot come in between. Then an edit of B is
// staged while a run is in hand: that run, landing, stages nothing.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/playlist_export_controller.hpp"
#include "gui/stick_catalogs.hpp"
#include "engine_change_fixture.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        std::exit(1);
    }
}

// The file of a track both rekordbox libraries of the stick list, in no
// playlist of either.
std::string freeTrack(const testing::EngineChangeStick &stick)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
    StickCatalogRead read = readAllStickCatalogTracks(pathToUtf8(stick.pioneer), application::CancellationToken::none());
    require(read.failed.empty() && read.catalogs.rekordbox && read.catalogs.oneLibrary, "the stick's libraries read");
    std::map<std::string, std::string> fileOf;
    std::set<std::string> inOneLibrary;
    std::set<std::string> held;
    for (const auto &track : *read.catalogs.rekordbox) {
        const std::string k = application::normalizedPathKey(track.filePath);
        if (!track.filePath.empty()) {
            fileOf.emplace(k, track.filePath);
        }
        if (!track.playlists.empty()) {
            held.insert(k);
        }
    }
    for (const auto &track : *read.catalogs.oneLibrary) {
        const std::string k = application::normalizedPathKey(track.filePath);
        inOneLibrary.insert(k);
        if (!track.playlists.empty()) {
            held.insert(k);
        }
    }
    for (const auto &[k, file] : fileOf) {
        if (inOneLibrary.count(k) && !held.count(k)) {
            return file;
        }
    }
    require(false, "the fixture has a track in both rekordbox libraries and in no playlist");
    return {};
}

// The playlist on a stick, holding the file at `place`.
void makePlaylist(const testing::EngineChangeStick &stick, const std::string &name, const std::string &place)
{
    const QStringList rekordboxOnes{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
    const QStringList all{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    std::vector<std::shared_ptr<PendingChange>> changes{
        std::make_shared<CreatePlaylistChange>(stick.pioneerPath(), stick.enginePath(), name, all, 2),
        std::make_shared<AddToPlaylistChange>(stick.pioneerPath(), stick.enginePath(), name,
                                              pathToUtf8(stick.root / pathFromUtf8(place)), QString(), rekordboxOnes)};
    const auto made = testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
    require(made.error.isEmpty() && made.skippedIds.isEmpty(), "the stick gets the playlist " + name);
}

bool waitUntil(const std::function<bool()> &done, int milliseconds = 120000)
{
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > milliseconds) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: playlist_export_controller_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "playlist_export_controller_home");
    testing::sandboxSettings(testing::scratchRoot() / "playlist_export_controller_config");
    QCoreApplication app(argc, argv);
    const testing::EngineChangeStick a = testing::makeEngineChangeStick(fixture, "playlist_export_controller_a");
    const testing::EngineChangeStick b = testing::makeEngineChangeStick(fixture, "playlist_export_controller_b");

    const std::string file = freeTrack(a);
    const std::string prefix = pathToGenericUtf8(a.root) + "/";
    const std::string generic = pathToGenericUtf8(pathFromUtf8(file));
    require(generic.rfind(prefix, 0) == 0, "a file of the stick is under its root");
    const std::string place = generic.substr(prefix.size());
    const std::string playlist = "Superseded Check";
    makePlaylist(a, playlist, place);
    makePlaylist(b, playlist, place);

    // B keeps its rekordbox libraries only. The fixture's Engine library
    // lists its files at other places, so with it no track of A's would be
    // in every library of B, and no run would stage anything.
    fs::remove_all(b.engine);
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));

    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(b.pioneerPath()));
    require(session != nullptr, "B has an edit session");

    PlaylistExportController controller;
    int readyOverviews = 0;
    QObject::connect(&controller, &PlaylistExportController::overviewChanged, &controller, [&] {
        if (controller.overview().value(QStringLiteral("ready")).toBool()) {
            ++readyOverviews;
        }
    });

    // 1. Prepared, then answered before the first run's answer is in.
    require(controller.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(),
                               QString::fromStdString(playlist)),
            "the export is prepared: " + controller.errorMessage().toStdString());
    require(controller.busy(), "the export is being prepared");
    require(controller.setExistingPlaylist(QStringLiteral("rename"), QStringLiteral("Superseded Check Again")),
            "the answer starts a run of its own: " + controller.errorMessage().toStdString());
    require(waitUntil([&] { return !controller.busy(); }), "the export is prepared in time");
    // Anything late from the first run would come after busy fell: let it.
    QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
    require(controller.errorMessage().isEmpty(), "no error: " + controller.errorMessage().toStdString());

    const QVariantMap overview = controller.overview();
    require(readyOverviews == 1, "one overview, the first run's answer swallowed: " + std::to_string(readyOverviews));
    require(overview.value(QStringLiteral("ready")).toBool() && overview.value(QStringLiteral("playlistExists")).toBool(),
            "the overview says B has the playlist");
    require(overview.value(QStringLiteral("targetPlaylist")).toString() == QStringLiteral("Superseded Check Again"),
            "the overview is the second run's: B's playlist under the new name, not "
                + overview.value(QStringLiteral("targetPlaylist")).toString().toStdString());
    std::cout << "case 1 (an answer while preparing: only the second run's overview) OK\n";

    // 2. The same answer again, once the first is in: a run of its own
    //    and an overview of its own, as before.
    require(controller.setExistingPlaylist(QStringLiteral("rename"), QStringLiteral("Superseded Check Third")),
            "a second answer starts a run");
    require(waitUntil([&] { return !controller.busy(); }), "the export is prepared again in time");
    QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
    require(readyOverviews == 2, "a run after the first is in: its overview, one more");
    require(controller.overview().value(QStringLiteral("targetPlaylist")).toString() == QStringLiteral("Superseded Check Third"),
            "the overview names the newest name");
    require(controller.overview().value(QStringLiteral("staged")).toBool() && session->pendingCount() > 0,
            "an answered run stages the export: "
                + QString::fromUtf8(QJsonDocument::fromVariant(controller.overview()).toJson(QJsonDocument::Compact)).toStdString());
    std::cout << "case 2 (an answer once the first run is in: an overview of its own) OK\n";

    controller.dropStaged();
    require(session->pendingCount() == 0, "nothing of the export is left in B's session");

    // 3. An edit of B staged while a run is in hand: the answer's own run
    //    is refused, and the run in hand, landing later, stages nothing, so
    //    the export is never saved together with the other edit.
    require(controller.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(),
                               QString::fromStdString(playlist)),
            "the export is prepared again: " + controller.errorMessage().toStdString());
    require(controller.setExistingPlaylist(QStringLiteral("rename"), QStringLiteral("Superseded Check Fourth")),
            "the answer starts a run that will stage");
    require(controller.busy(), "the export is being prepared");
    const QStringList all{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    auto unrelated = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), "Unrelated Check", all, 2);
    const QString unrelatedId = unrelated->id();
    require(session->stageAll(std::vector<std::shared_ptr<PendingChange>>{unrelated}), "an unrelated edit of B is staged");
    require(session->pendingCount() == 1, "B's session holds the unrelated edit");
    require(!controller.setExistingPlaylist(QStringLiteral("rename"), QStringLiteral("Superseded Check Fifth")),
            "the answer's run is refused while B has another edit waiting");
    require(waitUntil([&] { return !controller.busy(); }), "the run in hand lands in time");
    QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
    require(session->pendingCount() == 1, "the run in hand staged nothing: " + std::to_string(session->pendingCount()));
    require(!controller.overview().value(QStringLiteral("staged")).toBool(), "the overview says nothing is staged");
    require(!controller.errorMessage().isEmpty(), "the page is told why");
    session->unstageAll(QStringList{unrelatedId});
    require(session->pendingCount() == 0, "the unrelated edit is taken back");
    std::cout << "case 3 (an edit staged while a run is in hand: the run stages nothing) OK\n";

    std::cout << "playlist_export_controller_test: all cases passed\n";
    return 0;
}
