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
#include <QThread>
#include <QStringList>
#include <QVariantMap>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/playlist_export_controller.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "analysis_place_fixture.hpp"
#include "engine_change_fixture.hpp"
#include "hang_limit.hpp"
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
// playlist of either, with analysis files that name it.
std::string freeTrack(const testing::EngineChangeStick &stick, const std::string &except = {})
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
    StickCatalogRead read = readAllStickCatalogTracks(pathToUtf8(stick.pioneer), application::CancellationToken::none());
    require(read.failed.empty() && read.catalogs.rekordbox && read.catalogs.oneLibrary, "the stick's libraries read");
    std::map<std::string, std::string> fileOf;
    std::set<std::string> inOneLibrary;
    std::set<std::string> held;
    for (const auto &track : *read.catalogs.rekordbox) {
        const std::string k = application::normalizedPathKey(track.filePath);
        const std::string root = pathToGenericUtf8(stick.root);
        const std::string generic = pathToGenericUtf8(pathFromUtf8(track.filePath));
        if (!track.filePath.empty() && generic.rfind(root + "/", 0) == 0
            && testing::analysisFilesName(stick.root, track.analysisFile, generic.substr(root.size()))) {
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
        if (inOneLibrary.count(k) && !held.count(k) && k != application::normalizedPathKey(except)) {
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

bool waitUntil(const std::function<bool()> &done, int milliseconds = seabass::tests::HangLimitMs)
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

// A change of stick A that writes nothing, for a save of A to be asked.
class NothingChange : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:a-nothing"); }
    QString description() const override { return QStringLiteral("nothing"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }
};

// A change whose save is held in its apply() until heldGo.
std::atomic<bool> heldGo{false};
class HeldChange : public NothingChange
{
public:
    ChangeOutcome apply(SaveContext &) override
    {
        seabass::tests::holdUntil("the save beside the export", [] { return heldGo.load(); });
        return ChangeOutcome::success();
    }
};

std::atomic<bool> prepareEntered{false};
std::atomic<bool> prepareGo{false};
std::atomic<bool> prepareThrows{false};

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
    // A stick with room for a backup, whatever this computer's disk has.
    LibraryEditSession::setStickSpaceMeasureForTesting([](const fs::path &) {
        infrastructure::backup::StickSpace space;
        space.capacityBytes = std::uint64_t{32} << 30;
        space.freeBytes = std::uint64_t{30} << 30;
        space.worstCaseBackupBytes = std::uint64_t{64} << 20;
        return space;
    });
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

    // The export's batch staged, under `name`, and what B's session holds
    // then.
    const auto stageUnder = [&](const QString &name) {
        require(controller.setExistingPlaylist(QStringLiteral("rename"), name),
                "the answer starts a run: " + controller.errorMessage().toStdString());
        require(waitUntil([&] { return !controller.busy(); }), "the run lands in time");
        QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
        require(controller.overview().value(QStringLiteral("staged")).toBool() && session->pendingCount() > 1,
                "the export is staged, more than one change");
        require(waitUntil([&] { return session->stickSpaceMeasured(); }), "B's free space is measured");
        std::vector<std::shared_ptr<PendingChange>> held = session->pendingChanges();
        return held;
    };

    // 4. The export staged, then an unrelated edit of B: an answer's run
    //    is refused, and the export's batch is taken out of the session
    //    too, so a Save elsewhere does not write it with the other edit.
    {
        stageUnder(QStringLiteral("Superseded Check Sixth"));
        auto other = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), "Unrelated Check", all, 2);
        require(session->stageAll(std::vector<std::shared_ptr<PendingChange>>{other}), "an unrelated edit of B is staged");
        require(!controller.setExistingPlaylist(QStringLiteral("rename"), QStringLiteral("Superseded Check Seventh")),
                "the answer's run is refused while B has another edit waiting");
        require(!controller.errorMessage().isEmpty(), "the page is told why");
        require(session->pendingCount() == 1 && session->pendingChanges().front() == other,
                "only the unrelated edit is left in B's session: " + std::to_string(session->pendingCount()));
        require(!controller.overview().value(QStringLiteral("staged")).toBool(), "the overview says nothing is staged");
        session->unstageAll(QStringList{other->id()});
        require(session->pendingCount() == 0, "the unrelated edit is taken back");
    }
    std::cout << "case 4 (the export staged, then another edit: refused, and the export unstaged) OK\n";

    // 5. The export staged, then a change of the same id put in place of
    //    one of its own by another page: that change is not the export's,
    //    so the answer's run is refused, and only the export's own changes
    //    are taken out, the other page's staying.
    {
        const std::string eighth = "Superseded Check Eighth";
        const auto held = stageUnder(QString::fromStdString(eighth));
        auto twin = std::make_shared<CreatePlaylistChange>(b.pioneerPath(), b.enginePath(), eighth,
                                                           QStringList{QStringLiteral("rekordbox")}, 1);
        twin->stageForImport();
        require(std::any_of(held.begin(), held.end(), [&](const auto &change) { return change->id() == twin->id(); }),
                "the export staged a change of the twin's id");
        require(session->stageAll(std::vector<std::shared_ptr<PendingChange>>{twin}), "the twin is staged over it");
        require(session->pendingCount() == static_cast<int>(held.size()), "the twin took the place of the export's");
        require(!controller.setExistingPlaylist(QStringLiteral("rename"), QStringLiteral("Superseded Check Ninth")),
                "the answer's run is refused: the twin is not the export's");
        require(session->pendingCount() == 1 && session->pendingChanges().front() == twin,
                "the export's own changes are taken out, the twin stays: " + std::to_string(session->pendingCount()));
        session->unstageAll(QStringList{twin->id()});
        require(session->pendingCount() == 0, "the twin is taken back");
    }
    std::cout << "case 5 (a change of the same id put over the export's: not taken for the export's) OK\n";

    // 6. The staged export, saved as the page's button saves it. Beside
    //    another program on the stick nothing is written and all of it
    //    still waits; the save after that gives B the playlist.
    {
        controller.dropStaged();
        const std::string tenth = "Superseded Check Tenth";
        stageUnder(QString::fromStdString(tenth));
        const int waiting = controller.stagedCount();
        // Another program holds the stick's lock: the save ends with
        // nothing written, and the export waits for Save.
        {
            const fs::path backups = pathFromUtf8(session->stickBackupDir());
            fs::create_directories(backups);
            const infrastructure::backup::StickWriteLock held(backups / infrastructure::backup::WriteLockName);
            session->save();
            require(waitUntil([&] { return !session->writing(); }), "the refused save ends in time");
            require(session->lastSummary().value(QStringLiteral("written")).toInt() == 0
                        && !session->lastSummary().value(QStringLiteral("error")).toString().isEmpty(),
                    "nothing is written beside another program, and the summary says so");
        }
        require(controller.stagedCount() == waiting && session->pendingCount() == waiting,
                "the whole export still waits");

        QVariantMap summary;
        int exported = 0;
        QObject::connect(session, &LibraryEditSession::saveFinished, &controller,
                         [&](const QVariantMap &finished) { summary = finished; });
        QObject::connect(&controller, &PlaylistExportController::exported, &controller,
                         [&](bool whole) { exported += whole ? 1 : 100; });
        session->save();
        require(session->writing() && !session->writingPassively(), "the save runs, with the progress dialog every save has");
        require(waitUntil([&] { return !session->writing(); }), "the save ends in time");
        require(summary.value(QStringLiteral("error")).toString().isEmpty()
                    && summary.value(QStringLiteral("written")).toInt() > 0,
                "the save lands: " + summary.value(QStringLiteral("error")).toString().toStdString());
        require(exported == 1 && controller.stagedCount() == 0, "the export is said to be saved, all of it");
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
        const StickCatalogRead read =
            readAllStickCatalogTracks(pathToUtf8(b.pioneer), application::CancellationToken::none());
        require(read.catalogs.rekordbox.has_value(), "B reads after the save");
        require(std::any_of(read.catalogs.rekordbox->begin(), read.catalogs.rekordbox->end(), [&](const auto &track) {
                    return std::any_of(track.playlists.begin(), track.playlists.end(),
                                       [&](const auto &held) { return held.name == tenth; });
                }), "B has the new playlist with its track");
    }
    std::cout << "case 6 (a staged export is saved, or waits whole) OK\n";

    // 7. The stick the export is for is pulled with a question open, and
    //    another one is mounted in its place: no answer, no run in hand and
    //    no save goes to that one, though its own session would take them.
    //    Told apart by filesystem id, and by serial where both have the
    //    same label and size and no filesystem id.
    {
        MediaController media;
        const auto mount = [&](const std::string &uuid, const std::string &serial) {
            application::DetectedStick stick;
            stick.devicePath = "/dev/seabass-test-none";
            stick.mountPoint = pathToUtf8(b.root);
            stick.label = "USB";
            stick.mounted = true;
            stick.rekordboxPath = pathToUtf8(b.pioneer);
            stick.identity.label = "USB";
            stick.identity.capacityBytes = 1000;
            stick.identity.filesystemUuid = uuid;
            stick.identity.hardwareSerial = serial;
            media.sticksModel()->setSticks({});  // the one before is pulled
            media.sticksModel()->setSticks({stick});
        };
        registry->setMediaController(&media);
        const auto pendingAt = [&] {
            LibraryEditSession *there = registry->sessionFor(registry->libraryIdForPath(b.pioneerPath()));
            return there->pendingCount() + (there->writing() ? 1000 : 0);
        };
        const auto landed = [&] {
            require(waitUntil([&] { return !controller.busy(); }), "the run lands in time");
            QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
        };
        const auto onB = [&] {
            std::ifstream pdb(b.pioneer / "rekordbox" / "export.pdb", std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(pdb), {});
        };
        int round = 0;
        for (const bool byUuid : {true, false}) {
            const auto right = [&] { mount(byUuid ? "STICK-X" : "", "SERIAL-X"); };
            const auto wrong = [&] { mount(byUuid ? "STICK-Y" : "", "SERIAL-Y"); };
            const QString name = QStringLiteral("Swapped Check %1").arg(++round);
            right();
            const QString picked = registry->libraryIdForPath(b.pioneerPath());
            const auto prepare = [&] {
                return controller.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(),
                                          QString::fromStdString(playlist), picked);
            };
            require(prepare(), "the export is prepared: " + controller.errorMessage().toStdString());
            landed();
            require(controller.overview().value(QStringLiteral("openQuestions")).toInt() > 0, "a question is open");

            wrong();
            require(!controller.setExistingPlaylist(QStringLiteral("rename"), name),
                    "the answer is refused (" + std::to_string(round) + "): the stick there is "
                        + registry->strongStickIdentityAt(pathToQString(b.root)).toStdString());
            require(!controller.errorMessage().isEmpty(), "the page is told why");
            landed();
            require(pendingAt() == 0, "nothing for the other stick");

            right();
            require(controller.setExistingPlaylist(QStringLiteral("rename"), name), "the right stick back: answered");
            wrong();
            landed();
            require(!controller.errorMessage().isEmpty() && controller.stagedCount() == 0 && pendingAt() == 0,
                    "a run that lands after the swap stages nothing");

            right();
            require(controller.setExistingPlaylist(QStringLiteral("rename"), name), "answered again");
            landed();
            require(controller.stagedCount() > 0, "staged for the right stick");
            const int waiting = controller.stagedCount();
            LibraryEditSession *ours = registry->sessionFor(picked);
            require(ours->pendingCount() == waiting, "in the right stick's session");
            const auto before = onB();
            wrong();
            ours->save();
            require(waitUntil([&] { return !ours->writing(); }), "the save ends in time");
            require(!ours->lastSummary().value(QStringLiteral("error")).toString().isEmpty()
                        && ours->lastSummary().value(QStringLiteral("written")).toInt() == 0,
                    "a save with the other stick there is refused, and says so");
            require(onB() == before && controller.stagedCount() == waiting, "nothing of it is written, and it still waits");
            right();
            controller.dropStaged();
            require(pendingAt() == 0, "nothing is left staged");

            if (byUuid) {
                wrong();
                require(!prepare() && !controller.busy(), "picked in the menu, then swapped: not even read");
                right();
            }
        }
        controller.dropStaged();
        registry->setMediaController(nullptr);
    }
    std::cout << "case 7 (another stick in the place of the one picked: nothing goes to it) OK\n";

    // 8. What is saved is what the answers now given come to: an answer
    //    taken back leaves nothing staged, and another name's batch takes
    //    the place of the one before it.
    {
        LibraryEditSession *there = registry->sessionFor(registry->libraryIdForPath(b.pioneerPath()));
        PlaylistExportController c;
        const auto landed = [&] {
            require(waitUntil([&] { return !c.busy(); }), "the run lands in time");
            QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
        };
        const QString rename = QStringLiteral("rename");
        const auto stageOld = [&] {
            require(c.setExistingPlaylist(rename, QStringLiteral("Old Answer")),
                    "answered: " + c.errorMessage().toStdString());
            landed();
            require(c.stagedCount() > 0, "staged");
        };
        require(c.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(), QString::fromStdString(playlist)),
                "prepared: " + c.errorMessage().toStdString());
        landed();

        stageOld();
        require(c.setExistingPlaylist(QStringLiteral("ask")), "the answer is taken back");
        landed();
        require(c.stagedCount() == 0 && there->pendingCount() == 0, "nothing is left of it");

        stageOld();
        require(c.setExistingPlaylist(rename, QStringLiteral("New Answer")), "another answer");
        landed();
        require(c.stagedCount() > 0 && there->pendingCount() == c.stagedCount(), "the new batch alone is staged");
        there->save();
        require(waitUntil([&] { return !there->writing(); }), "the save ends in time");
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
        const StickCatalogRead read =
            readAllStickCatalogTracks(pathToUtf8(b.pioneer), application::CancellationToken::none());
        require(read.catalogs.rekordbox.has_value(), "B reads");
        const auto onB = [&](const std::string &name) {
            return std::any_of(read.catalogs.rekordbox->begin(), read.catalogs.rekordbox->end(), [&](const auto &track) {
                return std::any_of(track.playlists.begin(), track.playlists.end(),
                                   [&](const auto &held) { return held.name == name; });
            });
        };
        require(onB("New Answer") && !onB("Old Answer"), "B has the new answer's playlist alone");
    }
    std::cout << "case 8 (what is saved is what the answers now given come to) OK\n";

    // 8b. A save of the other stick runs: the refusal names the stick and
    //     what runs, a save in the background by what it does (#418).
    for (const bool background : {false, true}) {
        LibraryEditSession *there = registry->sessionFor(registry->libraryIdForPath(b.pioneerPath()));
        heldGo = false;
        require(there->stage(std::make_unique<HeldChange>()), "a change of B");
        if (background) {
            there->setBackgroundTag(QStringLiteral("sync"));
            there->saveInBackground();
        } else {
            there->save();
        }
        require(there->writing(), "B's save runs");
        PlaylistExportController c;
        require(!c.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(), QString::fromStdString(playlist)),
                "no export to B while it is written");
        const QString expected =
            background ? QStringLiteral("Seabass is syncing cue points on %1 right now. Export to it when that is done, or "
                                        "press Cancel on the bar at the bottom of the window.")
                       : QStringLiteral("Seabass is saving changes to %1 right now. Export to it when the save is done.");
        require(c.errorMessage() == expected.arg(there->stickName()), "says so: " + c.errorMessage().toStdString());
        heldGo = true;
        require(waitUntil([&] { return !there->writing(); }), "the save ends in time");
        require(there->pendingCount() == 0, "and saved its change");
    }
    std::cout << "case 8b (the other stick is being written: named, with what runs) OK\n";

    // 9. While an export from A is prepared, a save of A is refused
    //    (#371, S2): the staged rows would mix A before and after it. The
    //    mark goes when the run ends well, fails or is cancelled, and when
    //    the page goes, but not while the run's worker still reads A.
    {
        LibraryEditSession *onA = registry->openSession(registry->libraryIdForPath(a.pioneerPath()), QStringLiteral("STICKA"),
                                                         a.pioneerPath(), a.enginePath());
        require(onA != nullptr, "A has an edit session");
        const QString rootA = QString::fromStdString(pathToUtf8(a.root));
        PlaylistExportController::setPrepareGateForTesting([] {
            prepareEntered = true;
            while (!prepareGo) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (prepareThrows) {
                throw std::runtime_error("the test preparation fails");
            }
        });
        const auto held = [&](PlaylistExportController &c) {
            prepareEntered = false;
            prepareGo = false;
            require(c.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(), QString::fromStdString(playlist)),
                    "prepared: " + c.errorMessage().toStdString());
            require(waitUntil([] { return prepareEntered.load(); }), "the run reads A");
        };
        const auto marked = [&] { return !registry->libraryReadRefusal(rootA).isEmpty(); };
        const auto markGone = [&] { return waitUntil([&] { return !marked(); }); };

        // Ends well.
        {
            PlaylistExportController c;
            held(c);
            QVariantMap refused;
            const auto connection = QObject::connect(onA, &LibraryEditSession::saveFinished,
                                                     [&](const QVariantMap &summary) { refused = summary; });
            require(onA->stage(std::make_unique<NothingChange>()), "a change of A");
            onA->save();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
            QObject::disconnect(connection);
            const QString error = refused.value(QStringLiteral("error")).toString();
            require(error.startsWith(QStringLiteral("Not saved: Seabass is reading ")) && error.contains(QStringLiteral(
                        "to prepare an export of its tracks to ")) && error.contains(QStringLiteral("Export Playlist first.")),
                    "A's save is refused while the export reads it: " + error.toStdString());
            require(!onA->writing() && onA->pendingCount() == 1, "nothing of A written, its change stays staged");
            prepareGo = true;
            require(waitUntil([&] { return !c.busy(); }), "the run lands");
            require(markGone(), "the run over, A may be saved");
            onA->save();
            require(waitUntil([&] { return !onA->writing(); }) && onA->pendingCount() == 0, "and is saved");
            c.dropStaged();
        }
        // Fails.
        {
            PlaylistExportController c;
            prepareThrows = true;
            held(c);
            require(marked(), "marked while it reads");
            prepareGo = true;
            require(waitUntil([&] { return !c.busy(); }), "the failing run ends");
            require(markGone(), "failed, the mark goes");
            prepareThrows = false;
        }
        // Cancelled: the mark stays until the worker lets go of A.
        {
            PlaylistExportController c;
            held(c);
            c.cancel();
            QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
            require(marked(), "cancelled, the worker still reads: marked");
            prepareGo = true;
            require(markGone(), "the worker done, the mark goes");
        }
        // The page goes while its run reads A.
        {
            auto *c = new PlaylistExportController;
            held(*c);
            delete c;
            QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
            require(marked(), "the page gone, its worker still reads: marked");
            prepareGo = true;
            require(markGone(), "the worker done, the mark goes");
        }
        PlaylistExportController::setPrepareGateForTesting({});
    }
    std::cout << "case 9 (a save of A waits for an export reading A) OK\n";

    // 10. Save All with an edit of A and an export of A's track to B both
    //     staged, the edit after the export: B gets the track as A has it
    //     once A is saved, not the fields read before with the rest read
    //     after (#371).
    {
        const auto rowOn = [](const testing::EngineChangeStick &stick, const std::string &of) -> std::optional<domain::Track> {
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
            const StickCatalogRead read =
                readAllStickCatalogTracks(pathToUtf8(stick.pioneer), application::CancellationToken::none());
            require(read.catalogs.rekordbox.has_value(), "the stick reads");
            for (const auto &track : *read.catalogs.rekordbox) {
                if (application::samePath(track.filePath, of)) {
                    return track;
                }
            }
            return std::nullopt;
        };
        const QStringList rekordboxOnes{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")};
        const auto loseOnB = [&](const std::string &of) {
            const std::optional<domain::Track> there = rowOn(b, of);
            require(there.has_value(), "B has the track so far");
            std::vector<std::shared_ptr<PendingChange>> changes;
            for (const auto &held : there->playlists) {
                changes.push_back(std::make_shared<DeletePlaylistChange>(b.pioneerPath(), QString(), held.name, rekordboxOnes));
            }
            DeleteTracksChange::Entry entry{there->filePath, there->title, there->artist, {}};
            for (const char *format : {"rekordbox", "onelibrary"}) {
                domain::Track row;
                row.format = format;
                row.filePath = there->filePath;
                entry.rows.push_back(row);
                entry.standIns.push_back(format);
            }
            changes.push_back(std::make_shared<DeleteTracksChange>(b.pioneerPath(), QString(),
                                                                   std::vector<DeleteTracksChange::Entry>{entry}));
            const auto removed = testing::saveChanges(changes, b.pioneerPath(), QString());
            require(removed.error.isEmpty() && !rowOn(b, of), "B loses the track: " + removed.error.toStdString());
            fs::remove(pathFromUtf8(of));
        };
        const std::string onB = pathToUtf8(b.root / pathFromUtf8(place));
        loseOnB(onB);
        const std::string otherFile = freeTrack(a, file);
        const std::string otherPlace = pathToGenericUtf8(pathFromUtf8(otherFile)).substr(prefix.size());
        testing::zeroPadAnalysisPaths(a.pioneer, {place, otherPlace});
        fs::create_directories(pathFromUtf8(file).parent_path());
        fs::copy_file(fixture.parent_path() / "beat-click" / "beats-D-lame-44100.mp3", pathFromUtf8(file),
                      fs::copy_options::overwrite_existing);
        LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));

        PlaylistExportController c;
        const auto landed = [&] {
            require(waitUntil([&] { return !c.busy(); }), "the run lands");
            QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
        };
        require(c.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(), QString::fromStdString(playlist)),
                "the export is prepared: " + c.errorMessage().toStdString());
        landed();
        require(c.setExistingPlaylist(QStringLiteral("rename"), QStringLiteral("Saved Together")), "under a new name");
        landed();
        if (!c.overview().value(QStringLiteral("staged")).toBool()) {
            c.setUnsureChoice(QString::fromStdString(file), QStringLiteral("copy"));
            landed();
        }
        require(c.overview().value(QStringLiteral("staged")).toBool() && c.overview().value(QStringLiteral("toCopy")).toInt() == 1,
                "the track is staged to be copied: "
                    + QString::fromUtf8(QJsonDocument::fromVariant(c.overview()).toJson(QJsonDocument::Compact)).toStdString());
        LibraryEditSession *onA = registry->sessionFor(registry->libraryIdForPath(a.pioneerPath()));
        LibraryEditSession *ofB = registry->sessionFor(registry->libraryIdForPath(b.pioneerPath()));
        require(onA->stage(std::make_unique<TrackFieldEditChange>(
                    a.pioneerPath(), a.enginePath(), file, "T",
                    TrackFieldValue{TrackField::Comment, std::nullopt, "edited beside"},
                    findTrackRows(a.pioneerPath(), a.enginePath(), file))),
                "an edit of the track on A is staged after it");
        QStringList errors;
        const auto connection = QObject::connect(registry, &EditSessionRegistry::saveFinished,
                                                 [&](const QString &, const QVariantMap &summary) {
                                                     errors << summary.value(QStringLiteral("error")).toString();
                                                 });
        registry->saveAll();
        require(waitUntil([&] { return errors.size() == 2 && !onA->writing() && !ofB->writing(); }), "both saves end");
        QObject::disconnect(connection);
        require(errors.join(QString()).isEmpty() && onA->pendingCount() == 0 && ofB->pendingCount() == 0,
                "both land: " + errors.join(QStringLiteral(" | ")).toStdString());
        const auto copied = rowOn(b, onB);
        require(copied && copied->comment == "edited beside",
                "B's track has the comment A was saved with, not \"" + (copied ? copied->comment : std::string("no row")) + "\"");

        // 11. Two tracks staged, then another stick where A was: refused
        //     before anything is written, and the export waits. A pulled and
        //     back is A. Then one of the two is gone from A: left out, and
        //     the save's summary counts it as one track and names it.
        fs::create_directories(pathFromUtf8(otherFile).parent_path());
        fs::copy_file(pathFromUtf8(file), pathFromUtf8(otherFile), fs::copy_options::overwrite_existing);
        {
            std::string tag = "TAGthe other one";
            tag.resize(128, '\0');
            std::ofstream(pathFromUtf8(otherFile), std::ios::binary | std::ios::app) << tag;
        }
        loseOnB(onB);
        const std::string otherOnB = pathToUtf8(b.root / pathFromUtf8(otherPlace));
        loseOnB(otherOnB);
        const auto grown = testing::saveChanges(
            {std::make_shared<AddToPlaylistChange>(a.pioneerPath(), a.enginePath(), playlist, otherFile, QString(),
                                                   rekordboxOnes)},
            a.pioneerPath(), a.enginePath());
        require(grown.error.isEmpty() && grown.skippedIds.isEmpty(), "A's playlist holds two tracks");
        // As a session does once a save has finished.
        infrastructure::backup::clearSaveInProgress(infrastructure::backup::backupDirForStickRoot(pathToUtf8(a.root)));

        QString atA = QStringLiteral("STICK-A");
        // As the session asks: with forward slashes, on Windows too.
        const QString rootA = pathToQString(a.root);
        EditSessionRegistry::setStickIdentityProbeForTesting([&](const QString &root) {
            return EditSessionRegistry::ProbedIdentity{root == rootA ? atA : QStringLiteral("STICK-B"), true};
        });
        PlaylistExportController two;
        const auto twoLanded = [&] {
            require(waitUntil([&] { return !two.busy(); }), "the run lands");
            QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
        };
        require(two.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(), QString::fromStdString(playlist)),
                "the export is prepared: " + two.errorMessage().toStdString());
        twoLanded();
        if (!two.overview().value(QStringLiteral("staged")).toBool()) {
            two.setUnsureChoice(QString::fromStdString(file), QStringLiteral("copy"));
            twoLanded();
            two.setUnsureChoice(QString::fromStdString(otherFile), QStringLiteral("copy"));
            twoLanded();
        }
        require(two.overview().value(QStringLiteral("staged")).toBool() && two.overview().value(QStringLiteral("toCopy")).toInt() == 2,
                "both tracks are staged to be copied: "
                    + QString::fromUtf8(QJsonDocument::fromVariant(two.overview()).toJson(QJsonDocument::Compact)).toStdString());
        const auto pdbOfB = [&] {
            std::ifstream pdb(b.pioneer / "rekordbox" / "export.pdb", std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(pdb), {});
        };
        const std::string before = pdbOfB();
        const int waiting = ofB->pendingCount();
        atA = QStringLiteral("STICK-C");
        ofB->save();
        require(waitUntil([&] { return !ofB->writing(); }), "the save ends");
        const QString swapped = ofB->lastSummary().value(QStringLiteral("error")).toString();
        require(swapped.startsWith(QStringLiteral("The stick these tracks are copied from could not be read (another stick is in its place)")),
                "another stick where A was: refused, saying so: \"" + swapped.toStdString() + "\"");
        require(pdbOfB() == before && ofB->pendingCount() == waiting && waiting > 0, "nothing on B, the export still staged");

        atA = QStringLiteral("STICK-A");
        const fs::path hidden = pathFromUtf8(otherFile).parent_path() / "away";
        fs::rename(pathFromUtf8(otherFile), hidden);
        ofB->save();
        require(waitUntil([&] { return !ofB->writing(); }), "the save ends");
        fs::rename(hidden, pathFromUtf8(otherFile));
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        const QVariantMap summary = ofB->lastSummary();
        const std::string said =
            QString::fromUtf8(QJsonDocument::fromVariant(summary).toJson(QJsonDocument::Compact)).toStdString();
        const auto number = [&](const char *key) { return summary.value(QLatin1String(key)).toInt(); };
        require(summary.value(QStringLiteral("error")).toString().isEmpty() && rowOn(b, onB) && !rowOn(b, otherOnB),
                "A back in its place: the track it still has is copied: " + said);
        require(number("written") == 1 && number("total") == 2 && number("skipped") == 1 && number("leftAlone") == 1
                    && number("leftAloneNoted") == 1 && summary.value(QStringLiteral("unit")).toString() == QStringLiteral("tracks")
                    && summary.value(QStringLiteral("verb")).toString() == QStringLiteral("imported"),
                "the result line counts tracks, one of two left out: " + said);
        const QString notes = summary.value(QStringLiteral("notes")).toString();
        require(notes.contains(QStringLiteral(" was not exported: its file is no longer on the stick it comes from."))
                    && !notes.contains(QLatin1Char('\n')),
                "the note names the track and why: " + notes.toStdString());
        // As the bar at the bottom says a save in the background.
        QVariantMap onTheBar = summary;
        onTheBar[QStringLiteral("backgroundTag")] = QStringLiteral("sync");
        const QString bar = EditSessionRegistry::backgroundSaveResult(onTheBar, QStringLiteral("USB Stick B"), false, false, false)
                                .value(QStringLiteral("text")).toString();
        require(bar == QStringLiteral("1 of 2 tracks imported on USB Stick B. 1 was skipped. Show details says why."),
                "and on the bar: " + bar.toStdString());

        // 12. The stick asked for again on the save's own thread, and one
        //     that was known for certain and is not now refused: nothing on
        //     B, the export staged. A stick never known goes on (#114).
        const auto stagedAgain = [&](PlaylistExportController &c) {
            loseOnB(onB);
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(b.root));
            const auto ends = [&] {
                require(waitUntil([&] { return !c.busy(); }), "the run lands");
                QCoreApplication::processEvents(QEventLoop::AllEvents, 200);
            };
            require(c.prepare(a.pioneerPath(), a.enginePath(), b.pioneerPath(), QString(), QString::fromStdString(playlist)),
                    "the export is prepared: " + c.errorMessage().toStdString());
            ends();
            if (!c.overview().value(QStringLiteral("staged")).toBool()) {
                c.setUnsureChoice(QString::fromStdString(file), QStringLiteral("copy"));
                ends();
                c.setUnsureChoice(QString::fromStdString(otherFile), QStringLiteral("copy"));
                ends();
            }
            require(c.overview().value(QStringLiteral("staged")).toBool()
                        && c.overview().value(QStringLiteral("toCopy")).toInt() == 2,
                    "both tracks are staged again");
        };
        // What the stick list says of A: before the save has begun, and to
        // its n-th question while it writes.
        QString atStart = QStringLiteral("STICK-A");
        std::vector<QString> whileWriting;
        std::size_t asked = 0;
        bool onlyHere = true;
        EditSessionRegistry::setStickIdentityProbeForTesting([&](const QString &root) {
            onlyHere = onlyHere && QThread::currentThread() == QCoreApplication::instance()->thread();
            if (root != rootA) {
                return EditSessionRegistry::ProbedIdentity{QStringLiteral("STICK-B"), true};
            }
            QString id = atStart;
            if (ofB->writing() && !whileWriting.empty()) {
                id = whileWriting[std::min(asked++, whileWriting.size() - 1)];
            }
            return EditSessionRegistry::ProbedIdentity{id.isEmpty() ? QStringLiteral("a guess") : id, !id.isEmpty()};
        });
        const auto saved = [&] {
            asked = 0;
            ofB->save();
            require(waitUntil([&] { return !ofB->writing(); }), "the save ends");
            return ofB->lastSummary().value(QStringLiteral("error")).toString();
        };
        PlaylistExportController three;
        stagedAgain(three);
        const std::string wasB = pdbOfB();
        const int stillWaiting = ofB->pendingCount();
        const auto refusedWith = [&](const QString &said, const QString &words, const std::string &when) {
            require(said.contains(words), when + ": refused, saying so: \"" + said.toStdString() + "\"");
            require(pdbOfB() == wasB && !fs::exists(pathFromUtf8(onB)) && ofB->pendingCount() == stillWaiting,
                    when + ": nothing on B, the export still staged");
        };
        const QString another = QStringLiteral("another stick is in its place");
        const QString cannotTell = QStringLiteral("Seabass can no longer tell whether the stick these tracks are copied from "
                                                  "is the one the export was prepared from");
        atStart.clear();
        refusedWith(saved(), cannotTell, "12a, not known for certain at Save");
        atStart = QStringLiteral("STICK-A");
        whileWriting = {QStringLiteral("STICK-C")};
        refusedWith(saved(), another, "12b, another stick once the save runs");
        whileWriting = {QString()};
        refusedWith(saved(), cannotTell, "12c, not known for certain once the save runs");
        // The first track written, then a second read, of another stick.
        const auto otherRow = rowOn(a, otherFile);
        require(otherRow && !otherRow->analysisFile.empty(), "A's second track has an analysis file");
        fs::path more = a.root / pathFromUtf8(otherRow->analysisFile).relative_path();
        const fs::path ext = more.replace_extension(".EXT");
        more.replace_extension(".2EX");
        const fs::path moreAway = more.parent_path() / "away";
        const bool had = fs::exists(more);
        if (had) {
            fs::rename(more, moreAway);
        } else {
            fs::copy_file(ext, more);
        }
        whileWriting = {QStringLiteral("STICK-A"), QStringLiteral("STICK-C")};
        refusedWith(saved(), another, "12d, another stick before the second read halfway");
        fs::remove(more);
        if (had) {
            fs::rename(moreAway, more);
        }
        require(onlyHere, "the stick list is asked on its own thread");
        whileWriting = {QStringLiteral("STICK-A")};
        // A save to A that an earlier run of Seabass did not finish: only
        // its note on the stick tells.
        const std::string backupsOfA = infrastructure::backup::backupDirForStickRoot(pathToUtf8(a.root));
        const infrastructure::backup::FilesystemBackupStore recordsOfA(backupsOfA);
        std::string record;
        for (const auto &entry : fs::directory_iterator(pathFromUtf8(backupsOfA))) {
            const std::string id = pathToUtf8(entry.path().filename());
            record = recordsOfA.isRestorable(id) ? id : record;
        }
        require(!record.empty() && infrastructure::backup::noteSaveInProgress(backupsOfA, {record}), "A has the note");
        require(!onA->interruptedSave(), "no session knows of it");
        refusedWith(saved(),
                    QStringLiteral("The last save to the stick these tracks are copied from did not finish, so its library "
                                   "may be half written. Nothing was written and the export stays staged: open that stick, "
                                   "press Undo Last Save there, then press Save again."),
                    "12f, a save to A never finished");
#ifndef _WIN32
        // The note cannot be read: a link that leads to itself where A's
        // backups are, so that looking for the note is an error.
        const fs::path backupsAway = a.root / "backups away";
        fs::rename(pathFromUtf8(backupsOfA), backupsAway);
        fs::create_symlink(pathFromUtf8(backupsOfA).filename(), pathFromUtf8(backupsOfA));
        refusedWith(saved(),
                    QStringLiteral("Seabass could not read whether the last save to the stick these tracks are copied from "
                                   "finished. Nothing was written and the export stays staged: try again, and if it stays "
                                   "like this, check that stick."),
                    "12g, the note cannot be read");
        fs::remove(pathFromUtf8(backupsOfA));
        fs::rename(backupsAway, pathFromUtf8(backupsOfA));
#endif
        // Something else in the note's place is a damaged note.
        const fs::path noteOfA = infrastructure::backup::interruptedSaveNote(backupsOfA);
        fs::remove(noteOfA);
        fs::create_directory(noteOfA);
        const auto damaged = infrastructure::backup::readInterruptedSaveNote(backupsOfA);
        require(damaged.unreadable && !damaged.readFailed, "a folder there is damage, not a failed read");
        fs::remove(noteOfA);
        // Its record gone, no session offers Undo Last Save: not refused.
        require(infrastructure::backup::noteSaveInProgress(backupsOfA, {"gone"}), "the note names a record that is gone");
        require(saved().isEmpty() && rowOn(b, onB) && rowOn(b, otherOnB), "12: the same stick, it saves");
        infrastructure::backup::clearSaveInProgress(backupsOfA);
        loseOnB(otherOnB);
        whileWriting.clear();
        atStart.clear();
        PlaylistExportController unknown;
        stagedAgain(unknown);
        require(saved().isEmpty() && rowOn(b, onB), "12e: a stick never known for certain goes on");
        EditSessionRegistry::setStickIdentityProbeForTesting({});

        // 13. (#528) Cancelled when the playlist an import makes is all
        //     that had its turn: it waits with its track, nothing is kept
        //     of that save, and the save before it can still be undone.
        LibraryEditSession *onB2 = registry->sessionFor(registry->libraryIdForPath(b.pioneerPath()));
        require(onB2 != nullptr && onB2->pendingCount() == 0, "13: B has nothing staged");
        const auto savedB = [&](const std::function<void()> &start) {
            QVariantMap summary;
            bool ended = false;
            const auto connection = QObject::connect(onB2, &LibraryEditSession::saveFinished, [&](const QVariantMap &s) {
                summary = s;
                ended = true;
            });
            start();
            require(waitUntil([&] { return ended && !onB2->writing(); }), "13: the save ends");
            QObject::disconnect(connection);
            require(summary.value(QStringLiteral("error")).toString().isEmpty(),
                    "13: no error: " + summary.value(QStringLiteral("error")).toString().toStdString());
        };
        const auto has = [&](const char *name) { return !playlistWhereabouts(b.pioneerPath(), QString(), name).having.isEmpty(); };
        const std::string backupsOfB = infrastructure::backup::backupDirForStickRoot(pathToUtf8(b.root));
        const auto recordsOnB = [&] {
            std::set<std::string> names;
            for (const auto &entry : fs::directory_iterator(pathFromUtf8(backupsOfB))) {
                names.insert(pathToUtf8(entry.path().filename()));
            }
            return names;
        };
        require(onB2->stage(std::make_unique<CreatePlaylistChange>(b.pioneerPath(), QString(), "Made Before", rekordboxOnes)),
                "13: a playlist by hand");
        savedB([&] { onB2->save(); });
        require(has("Made Before") && onB2->canUndo(), "13: saved, and can be undone");
        auto create = std::make_unique<CreatePlaylistChange>(b.pioneerPath(), QString(), "Never Reached", rekordboxOnes);
        create->stageForImport();
        const QString createId = create->id();
        auto add = std::make_unique<AddToPlaylistChange>(b.pioneerPath(), QString(), "Never Reached", onB, QString(), rekordboxOnes);
        add->stageForImport();
        require(onB2->stage(std::move(create)) && onB2->stage(std::move(add)), "13: a playlist with a track");
        const auto recordsBefore = recordsOnB();
        bool pressed = false;
        setChangeAppliedHookForTesting([&](const QString &id, SaveContext &ctx) {
            if (id == createId) {
                application::CancellationToken press = ctx.cancel();
                press.cancel();
                pressed = true;
            }
        });
        savedB([&] { onB2->save(); });
        setChangeAppliedHookForTesting({});
        require(pressed && onB2->pendingCount() == 2 && !has("Never Reached"), "13: both still wait, nothing made");
        require(recordsOnB() == recordsBefore, "13: no backup of it is left");
        require(infrastructure::backup::interruptedSaveRecords(backupsOfB).empty() && !onB2->interruptedSave(),
                "13: and no note of a save in progress");
        require(onB2->canUndo(), "13: the save before it is still offered for undo");
        onB2->discard();
        savedB([&] { onB2->undoLastSave(); });
        require(!has("Made Before"), "13: and that undo is of that save");
    }
    std::cout << "case 13 (a cancel at an import's playlist keeps nothing, and the undo before it) OK\n";
    std::cout << "case 10 (Save All with an edit of A and an export from it: one moment of A) OK\n";
    std::cout << "case 11 (another stick where A was: refused; a track left out: counted and named) OK\n";
    std::cout << "case 12 (the stick asked for again while the save runs) OK\n";
    std::cout << "playlist_export_controller_test: all cases passed\n";
    return 0;
}
