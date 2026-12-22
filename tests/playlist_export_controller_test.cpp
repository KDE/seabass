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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/playlist_export_controller.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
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
        const auto markGone = [&] { return waitUntil([&] { return !marked(); }, 30000); };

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
    std::cout << "playlist_export_controller_test: all cases passed\n";
    return 0;
}
