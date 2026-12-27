// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Matching's listen pass (gui/mix_fit_controller.hpp) on scratch sticks,
// with grids and measures made up here, so no audio is decoded: it reads
// nothing before the panel asks, starts only when asked and once the
// cache is read, holds the stick like any stick operation (refused beside
// another, another refused beside it), counts what it did and what it
// could not, saves at most once an interval and at its end with the stick
// write lock for that write alone, stays busy until its workers have
// returned and writes nothing after, stops and says so when the stick
// goes (no save after) or will not be written, and a controller that goes
// does not wait for it.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/analysis_resources.hpp"
#include "gui/listen_passes.hpp"
#include "gui/mix_fit_controller.hpp"
#include "gui/mix_fit_listen.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/local/mix_cache.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::EditSessionRegistry;
using seabass::gui::MixFitController;
namespace fs = std::filesystem;
using Candidate = MixFitController::Candidate;
using Beats = std::vector<seabass::domain::Beat>;
using Token = seabass::application::CancellationToken;
using MaybeMeasures = std::optional<musicanalyze::experimental::MixMeasures>;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

bool waitFor(const std::function<bool()> &done, int ms = seabass::tests::HangLimitMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > ms) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    return true;
}

// A scratch stick removed once nothing holds it. A controller that goes
// away does not wait for the read it started (aControllerGoingAwayDoesNot-
// Wait), and Windows removes no file that read still has open: under load
// the uncaught "being used by another process" ended the whole test
// (mix_fit_controller_test in the Windows full runs). Asked again until
// the read is done, and a stick still held after that is a failure.
void removeStick(const fs::path &root)
{
    std::error_code ec;
    const bool removed = waitFor([&] {
        ec.clear();
        fs::remove_all(root, ec);
        return !ec;
    });
    check(removed, "the scratch stick is let go: " + ec.message());
}

std::string writeFile(const fs::path &p, const std::string &data)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << data;
    return seabass::pathToUtf8(p);
}

std::string readFile(const fs::path &p)
{
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

musicanalyze::experimental::MixMeasures measuresWithLag(double lag)
{
    musicanalyze::experimental::MixMeasures m;
    m.kickLagMs = lag;
    m.kickSpreadMs = 1.0;
    m.isKickSteady = true;
    m.groove.emplace();
    m.beatIntervalMs = 480.0;
    (*m.groove)[0][0] = 1.0f;
    return m;
}

struct Stick
{
    fs::path root;
    std::vector<Candidate> candidates;
    MixFitController::Library library;
    fs::path cacheFile() const { return root / "Seabass" / "caches" / "mix.jsonl"; }
    std::string lockPath() const
    {
        return seabass::infrastructure::backup::writeLockPathForBackupDir(
            seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(root)));
    }
};

// `count` tracks; the third has no grid.
Stick makeStick(const std::string &name, int count = 5)
{
    Stick stick;
    stick.root = seabass::testing::scratchRoot() / name;
    removeStick(stick.root);
    fs::create_directories(stick.root / "PIONEER");  // a stick: it holds a library (paths::isStickRoot)
    for (int i = 0; i < count; ++i) {
        const std::string file =
            writeFile(stick.root / "Contents" / ("track" + std::to_string(i) + ".mp3"), "audio " + std::to_string(i));
        stick.candidates.push_back({file, std::to_string(i + 1), i == 2 ? "" : "/PIONEER/USBANLZ/x/ANLZ0000.DAT", 300.0});
    }
    stick.library.format = "rekordbox";
    stick.library.libraryPath = seabass::pathToUtf8(stick.root);
    stick.library.stickRoot = seabass::pathToUtf8(stick.root);
    stick.library.libraryId = QString::fromStdString("lib-" + name);
    stick.library.stickIdentity = QString::fromStdString("id-" + name);
    return stick;
}

MixFitController::GridReader gridsUnlessNoFile()
{
    return [](const MixFitController::Library &, const std::vector<Candidate> &candidates, const Token &) {
        MixFitController::Grids grids;
        for (const Candidate &c : candidates) {
            if (!c.analysisFile.empty()) {
                grids[c.filePath] = Beats{{500.0, 1}};
            }
        }
        return grids;
    };
}

MixFitController::Listener always(double lag)
{
    return [lag](const Candidate &, const Beats &, const Token &) -> MaybeMeasures { return measuresWithLag(lag); };
}

// A listener that measures the first `quick` tracks at once and holds the
// rest until cancelled, then lingers as a meter's finish() would.
struct Holding
{
    std::atomic<int> started{0};
    std::atomic<bool> returned{false};
    int quick = 1;
    int lingerMs = 300;
    bool failAfterCancel = false;
    // Where false, the track in hand does not return after the cancel
    // until the test lets it go.
    std::atomic<bool> letGo{true};
    MixFitController::Listener listener()
    {
        return [this](const Candidate &, const Beats &, const Token &cancel) -> MaybeMeasures {
            if (started.fetch_add(1) < quick) {
                return measuresWithLag(30.0);
            }
            while (!cancel.cancelled()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(lingerMs));
            while (!letGo) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            returned = true;
            if (failAfterCancel) {
                return std::nullopt;
            }
            return measuresWithLag(31.0);
        };
    }
};

// The app's own registry, which every direct write goes through; its locks
// under this test's SEABASS_HOME (main sets one where none is).
struct Fixture
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    // A controller over this registry, its library set and shown.
    std::unique_ptr<MixFitController> controller(const Stick &stick, MixFitController::Listener listener, int jobs = 1)
    {
        auto made = std::make_unique<MixFitController>();
        made->setSourcesForTesting(gridsUnlessNoFile(), std::move(listener), jobs);
        made->setLibrary(stick.library, stick.candidates);
        made->activate();
        check(waitFor([&] { return made->ready(); }), "the cache is read");
        return made;
    }
};

void nothingIsReadBeforeThePanelAsks(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_lazy");
    {
        seabass::infrastructure::local::MixCache cache(seabass::pathToUtf8(stick.root));
        cache.store(stick.candidates[0].filePath, measuresWithLag(40.0));
        check(cache.save(), "a cache on the stick");
    }
    MixFitController controller;
    controller.setLibrary(stick.library, stick.candidates);
    QElapsedTimer quiet;
    quiet.start();
    waitFor([&] { return quiet.elapsed() > 300; }, 1000);
    check(!controller.ready() && controller.measuredCount() == 0, "nothing read before the panel is shown");
    controller.activate();
    check(waitFor([&] { return controller.ready(); }), "read once it is");
    check(controller.measuredCount() == 1, "and what it holds counted");
    removeStick(stick.root);
}

void thePassMeasuresAndKeeps(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_pass");
    std::atomic<int> listened{0};
    auto controller = f.controller(
        stick,
        [&listened](const Candidate &c, const Beats &, const Token &) -> MaybeMeasures {
            ++listened;
            if (c.filePath.find("track4") != std::string::npos) {
                return std::nullopt;
            }
            // One track's trouble is that track's: the pass goes on.
            if (c.filePath.find("track3") != std::string::npos) {
                throw std::runtime_error("a decoder that threw");
            }
            return measuresWithLag(40.0);
        },
        2);
    check(controller->measuredCount() == 0 && controller->unmeasuredCount() == 5, "nothing listened to yet");
    check(controller->minutesToListen() >= 1, "an estimate of the time");
    QCoreApplication::processEvents();
    check(listened == 0 && !controller->busy(), "no pass by itself");
    controller->listen();
    check(controller->busy(), "busy once asked");
    check(f.registry->anyWriting(), "holding the stick like any stick operation");
    check(waitFor([&] { return !controller->busy(); }), "the pass ends");
    check(!f.registry->anyWriting(), "and lets it go");
    check(listened == 4, "the track with no grid is not decoded");
    check(controller->measuredCount() == 2, "two measured: " + std::to_string(controller->measuredCount()));
    check(controller->noGridCount() == 1, "one without a grid, counted");
    check(controller->unreadableCount() == 2, "the one not decoded and the one that threw, counted");
    check(controller->problem().isEmpty(), "no problem: " + controller->problem().toStdString());
    check(seabass::infrastructure::local::MixCache(seabass::pathToUtf8(stick.root)).size() == 2, "two kept");
    // A Save right after: the stick write lock is free.
    try {
        seabass::infrastructure::backup::StickWriteLock lock(seabass::pathFromUtf8(stick.lockPath()));
    } catch (const std::exception &) {
        check(false, "the stick write lock is free when the pass has ended");
    }
    removeStick(stick.root);
}

void listeningWaitsForTheCacheAndTheStick(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_wait");
    MixFitController controller;
    controller.setSourcesForTesting(gridsUnlessNoFile(), always(40.0), 1);
    controller.setLibrary(stick.library, stick.candidates);
    controller.activate();
    if (!controller.ready()) {
        controller.listen();
        check(!controller.busy(), "no pass before the cache is read");
    }
    check(waitFor([&] { return controller.ready(); }), "the cache is read");

    // A restore (any direct write) holding a stick: the pass does not start
    // beside it, and writes nothing.
    seabass::gui::DirectWriteHold restore;
    check(!restore.acquire({QStringLiteral("lib-restoring")}, QStringLiteral("R")).has_value(), "a restore holds");
    controller.listen();
    check(!controller.busy() && !controller.problem().isEmpty(), "refused beside it, and said");
    check(!fs::exists(stick.cacheFile()), "nothing written");
    restore.release();

    // Another Seabass editing this stick: refused, and said.
    EditSessionRegistry other(std::make_unique<seabass::infrastructure::local::FileLibraryEditLockStore>(
        seabass::infrastructure::local::FileLibraryEditLockStore::defaultDirectory()));
    check(other.tryEnterDirectWrite(stick.library.libraryId, QStringLiteral("S")), "another instance holds the stick");
    controller.listen();
    check(!controller.busy() && controller.problem().contains(QStringLiteral("elsewhere")),
          "refused while edited elsewhere: " + controller.problem().toStdString());
    other.leaveDirectWrite(stick.library.libraryId);

    controller.listen();
    check(controller.busy(), "a pass once the stick is free");
    check(waitFor([&] { return !controller.busy(); }), "and it ends");

    // A browsed backup, and a library at the computer's root, are not
    // listened to, and say why.
    for (const bool browsed : {true, false}) {
        MixFitController::Library library = stick.library;
        library.browsedBackup = browsed;
        if (!browsed) {
            library.stickRoot = "/";
        }
        MixFitController unavailable;
        unavailable.setLibrary(library, stick.candidates);
        unavailable.activate();
        check(!unavailable.available() && !unavailable.unavailableReason().isEmpty(), "not available, and why");
        unavailable.listen();
        check(!unavailable.busy(), "and no pass");
    }
    removeStick(stick.root);
}

void aSecondPassIsRefused(Fixture &f)
{
    const Stick one = makeStick("seabass_mix_fit_controller_first_pass");
    const Stick two = makeStick("seabass_mix_fit_controller_second_pass");
    Holding holding;
    auto first = f.controller(one, holding.listener());
    auto second = f.controller(two, always(40.0));
    first->listen();
    check(waitFor([&] { return holding.started >= 2; }), "the first pass holds a track");
    second->listen();
    check(!second->busy() && !second->problem().isEmpty(), "a second pass is refused while the first runs");
    first->cancel();
    check(waitFor([&] { return !first->busy(); }), "the first ends");
    second->listen();
    check(second->busy(), "the second may run now");
    check(waitFor([&] { return !second->busy(); }), "and ends");
    removeStick(one.root);
    removeStick(two.root);
}

// A cancel leaves the pass busy, stopping, until its workers have
// returned and the cache is written; nothing is written after that.
void aCancelKeepsWhatWasDone(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_cancel");
    Holding holding;
    auto controller = f.controller(stick, holding.listener());
    controller->listen();
    check(waitFor([&] { return controller->progressDone() >= 1 && holding.started >= 2; }), "the first track lands");
    // Between saves the stick write lock is free: a pass holds it for its
    // own writes only.
    try {
        seabass::infrastructure::backup::StickWriteLock lock(seabass::pathFromUtf8(stick.lockPath()));
    } catch (const std::exception &) {
        check(false, "the stick write lock is free between the pass's saves");
    }
    controller->cancel();
    check(controller->busy() && controller->stopping(), "busy, stopping, while the track in hand finishes");
    check(waitFor([&] { return !controller->busy(); }), "the pass ends");
    check(holding.returned, "only after its worker returned");
    const std::string written = readFile(stick.cacheFile());
    const auto writtenAt = fs::last_write_time(stick.cacheFile());
    check(seabass::infrastructure::local::MixCache(seabass::pathToUtf8(stick.root)).size() == 2,
          "both measured are on the stick when busy goes false");
    QElapsedTimer quiet;
    quiet.start();
    waitFor([&] { return quiet.elapsed() > 500; }, 1000);
    check(readFile(stick.cacheFile()) == written && fs::last_write_time(stick.cacheFile()) == writtenAt,
          "nothing written after busy went false");
    removeStick(stick.root);
}

// Tracks fail to read first, then the stick is heard to go: none of them
// stays counted unreadable, and nothing is saved after.
void aPulledStickEndsThePass(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_pulled", 6);
    std::atomic<int> started{0};
    std::atomic<bool> pulled{false};
    auto controller = f.controller(
        stick,
        [&](const Candidate &, const Beats &, const Token &cancel) -> MaybeMeasures {
            const int n = started.fetch_add(1);
            if (n == 0) {
                return measuresWithLag(30.0);
            }
            if (n < 3) {
                return std::nullopt;  // reads failing as the stick goes
            }
            while (!cancel.cancelled()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return std::nullopt;
        },
        1);
    controller->listen();
    check(waitFor([&] { return controller->unreadableCount() >= 2; }), "two reads failed first");
    seabass::gui::StickEvents::instance().announceStickGone(QString::fromStdString(seabass::pathToUtf8(stick.root)));
    pulled = true;
    check(controller->stopping(), "the pass stops");
    check(waitFor([&] { return !controller->busy(); }), "and ends");
    check(controller->problem().contains(QStringLiteral("removed")), "and says why: " + controller->problem().toStdString());
    check(controller->unreadableCount() == 0, "what failed as the stick went is not counted unreadable");
    check(!fs::exists(stick.cacheFile()), "no save after the stick went");
    removeStick(stick.root);
}

void aFailedSaveEndsThePass(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_failed_save", 8);
    fs::create_directories(stick.cacheFile() / "in the way");
    std::atomic<int> listened{0};
    auto controller = f.controller(stick, [&](auto &&...) -> MaybeMeasures {
        ++listened;
        return measuresWithLag(40.0);
    });
    controller->setSaveIntervalForTesting(std::chrono::milliseconds(0));
    controller->listen();
    check(controller->busy(), "the pass starts: " + controller->problem().toStdString());
    check(waitFor([&] { return !controller->busy(); }), "the pass ends");
    check(controller->problem().contains(QStringLiteral("could not be written")),
          "and says the stick was not written: " + controller->problem().toStdString());
    check(listened == 1, "no track decoded after the first save failed: " + std::to_string(listened));
    removeStick(stick.root);
}

void savesAreSpaced(Fixture &f)
{
    for (const auto &[interval, expected] : {std::pair{std::chrono::milliseconds(0), 5},
                                             std::pair{std::chrono::milliseconds(3600000), 1}}) {
        const Stick stick = makeStick("seabass_mix_fit_controller_interval", 5);
        std::atomic<int> saves{0};
        auto controller = f.controller(stick, always(40.0));
        controller->setSaveIntervalForTesting(interval);
        controller->setSaverForTesting([&saves](seabass::infrastructure::local::MixCache &cache, const std::string &) {
            ++saves;
            return cache.save() ? MixFitController::SaveOutcome::Saved : MixFitController::SaveOutcome::Failed;
        });
        controller->listen();
        check(controller->busy(), "the pass starts: " + controller->problem().toStdString());
        check(waitFor([&] { return !controller->busy(); }), "the pass ends");
        // Four measured (one has no grid): with no interval a save after
        // each and one at the end; with an hour's, the end's alone.
        check(saves == expected, "saves: " + std::to_string(saves) + ", expected " + std::to_string(expected));
        removeStick(stick.root);
    }
}

void gridsThatCannotBeReadEndThePass(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_no_grids");
    auto controller = f.controller(stick, always(40.0));
    controller->setSourcesForTesting(
        [](auto &&...) -> MixFitController::Grids { throw std::runtime_error("it kept changing while it was copied"); },
        always(40.0), 1);
    controller->listen();
    check(controller->busy(), "the pass starts: " + controller->problem().toStdString());
    check(waitFor([&] { return !controller->busy(); }), "the pass ends");
    check(controller->problem().contains(QStringLiteral("beat grids could not be read")),
          "and says why: " + controller->problem().toStdString());
    check(controller->noGridCount() == 0, "no track is taken to have no grid");
    removeStick(stick.root);
}

// A controller going away does not wait for its pass: it ends on its own,
// with no final save, and lets the stick go when it has.
void aControllerGoingAwayDoesNotWait(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_gone");
    Holding holding;
    holding.quick = 0;
    holding.lingerMs = 0;
    holding.letGo = false;
    auto controller = f.controller(stick, holding.listener());
    controller->listen();
    check(waitFor([&] { return holding.started >= 1; }), "a track in hand");
    // The track in hand does not return until let go: a controller that
    // waited for its pass would never get past reset().
    controller.reset();
    check(!holding.returned.load(), "the controller went before its pass ended");
    check(seabass::gui::ListenPasses::instance()->running() && seabass::gui::ListenPasses::instance()->stopping(),
          "the window still knows a pass runs while its hold is held, stopping");
    // The window is told the pass ended only once its hold is given back:
    // told before, it would see the hold as another write still running,
    // and a close asked meanwhile would be lost.
    auto *passes = seabass::gui::ListenPasses::instance();
    int writesWhenEnded = -1;
    const auto told = QObject::connect(passes, &seabass::gui::ListenPasses::changed, [&] {
        if (!passes->running() && writesWhenEnded < 0) {
            writesWhenEnded = f.registry->writesRunning();
        }
    });
    holding.letGo = true;
    check(waitFor([&] { return holding.returned.load() && !f.registry->anyWriting() && !passes->running(); }),
          "the pass ended on its own and let the stick go");
    QObject::disconnect(told);
    check(!fs::exists(stick.cacheFile()), "with no final save");
    check(writesWhenEnded == 0,
          "the window told it ended after its hold was given back (writes then: " + std::to_string(writesWhenEnded) + ")");
    removeStick(stick.root);
}

// The track named is the one in hand, from the moment it is handed out:
// not empty through the first, not the one that finished last.
void theCurrentTrackIsTheOneInHand(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_current_track");
    Holding holding;
    holding.quick = 0;
    auto controller = f.controller(stick, holding.listener());
    controller->listen();
    check(waitFor([&] { return holding.started >= 1 && !controller->currentTrack().isEmpty(); }),
          "the first track is named while it is being listened to");
    check(controller->progressDone() == 0, "though none has finished");
    check(controller->currentTrack().startsWith(QStringLiteral("track")), "by its file name");
    controller->cancel();
    check(waitFor([&] { return !controller->busy(); }), "the pass ends");
    removeStick(stick.root);
}

// Another stick at the same mount: nothing of the first is kept, and its
// pass is heard no more.
void anotherStickAtTheSameMount(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_same_mount");
    Holding holding;
    auto controller = f.controller(stick, holding.listener());
    controller->listen();
    check(waitFor([&] { return controller->measuredCount() == 1 && holding.started >= 2; }), "one measured");
    MixFitController::Library other = stick.library;
    other.stickIdentity = QStringLiteral("another stick");
    controller->setLibrary(other, stick.candidates);
    check(controller->measuredCount() == 0, "another stick at the same place: nothing known of it");
    check(controller->progressDone() == 0 && controller->progressTotal() == 0, "and no progress of the old pass");
    check(waitFor([&] { return !controller->busy(); }), "the old pass ends");
    check(controller->problem().isEmpty(), "with nothing said of it here");
    removeStick(stick.root);
}

// A file changed while it was decoded is not stored as measured: what was
// measured belongs to the file as it was.
void aFileChangedDuringItsDecodeIsNotKept(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_changed", 2);
    auto controller = f.controller(stick, [](const Candidate &c, const Beats &, const Token &) -> MaybeMeasures {
        if (c.filePath.find("track0") != std::string::npos) {
            writeFile(seabass::pathFromUtf8(c.filePath), "audio 0, written again while it was decoded");
        }
        return measuresWithLag(40.0);
    });
    controller->listen();
    check(controller->busy(), "the pass starts: " + controller->problem().toStdString());
    check(waitFor([&] { return !controller->busy(); }), "the pass ends");
    const seabass::infrastructure::local::MixCache cache(seabass::pathToUtf8(stick.root));
    check(!cache.lookup(stick.candidates[0].filePath).has_value(), "the changed file is not kept");
    check(cache.lookup(stick.candidates[1].filePath).has_value(), "the other is");
    removeStick(stick.root);
}

// The pass books a track's memory, its peak included, before the decoder
// is even opened: the peak comes after the last piece is read, too late to
// be seen there.
void memoryIsBookedBeforeTheDecoderOpens()
{
    seabass::gui::AnalysisMemoryGate gate([] { return std::optional<std::uint64_t>(64ull * 1024 * 1024 * 1024); });
    std::uint64_t booked = 0;
    const Token cancel;
    const auto got = seabass::gui::listenForMix(
        Beats{{500.0, 0}},
        [&]() -> std::unique_ptr<seabass::domain::PcmSource> {
            booked = gate.stillToTake();
            return nullptr;
        },
        cancel, gate, 300.0);
    check(!got.has_value(), "no decoder: nothing measured");
    check(booked == seabass::gui::mixListenBytesFor(300.0),
          "five minutes' peak booked before the decoder opened: " + std::to_string(booked));
    check(gate.inHand() == 0, "and given back");
    // A track whose length the library does not say: the most a track
    // may take is booked.
    (void)seabass::gui::listenForMix(
        Beats{{500.0, 0}},
        [&]() -> std::unique_ptr<seabass::domain::PcmSource> {
            booked = gate.stillToTake();
            return nullptr;
        },
        cancel, gate, 0.0);
    check(booked == seabass::gui::mixListenBytesFor(musicanalyze::experimental::MixLongestSeconds),
          "the longest track's peak booked where the length is unknown: " + std::to_string(booked));
}

}  // namespace

// Without a library id nothing would be held: refused, and said. (One
// is found from the library's path where the scan gave none; a library
// without a path has none.)
void noLibraryIdIsRefused(Fixture &f)
{
    Stick stick = makeStick("seabass_mix_fit_controller_no_id");
    stick.library.libraryId.clear();
    stick.library.libraryPath.clear();
    auto controller = f.controller(stick, always(40.0));
    controller->listen();
    check(!controller->busy() && controller->problem().contains(QStringLiteral("cannot be held")),
          "refused without a library id: " + controller->problem().toStdString());
    check(!f.registry->anyWriting(), "nothing held");
    removeStick(stick.root);
}

// Another stick mounted where the scanned one was, before a rescan: the
// pass refuses to start, says why, and writes nothing.
void anotherStickThanTheScannedOneIsRefused(Fixture &f)
{
    Stick stick = makeStick("seabass_mix_fit_controller_not_the_stick");
    const QString root = QString::fromStdString(stick.library.stickRoot);
    // The stick there as the scan hands its tracks over: its id is taken.
    EditSessionRegistry::setStickIdentityProbeForTesting([root](const QString &at) {
        return EditSessionRegistry::ProbedIdentity{at == root ? QStringLiteral("uuid-scanned") : QString(), at == root};
    });
    auto controller = f.controller(stick, always(40.0));
    // Another one mounted there since.
    EditSessionRegistry::setStickIdentityProbeForTesting([root](const QString &at) {
        return EditSessionRegistry::ProbedIdentity{at == root ? QStringLiteral("uuid-another") : QString(), at == root};
    });
    controller->listen();
    check(!controller->busy() && controller->problem().contains(QStringLiteral("not the one that was read")),
          "refused on another stick: " + controller->problem().toStdString());
    check(!f.registry->anyWriting() && !fs::exists(stick.root / "Seabass"), "nothing held, nothing written");
    // The scanned stick back: it runs.
    EditSessionRegistry::setStickIdentityProbeForTesting([root](const QString &at) {
        return EditSessionRegistry::ProbedIdentity{at == root ? QStringLiteral("uuid-scanned") : QString(), at == root};
    });
    controller->listen();
    check(controller->busy(), "the scanned stick: listened to");
    check(waitFor([&] { return !controller->busy(); }), "and it ends");
    EditSessionRegistry::setStickIdentityProbeForTesting({});
    removeStick(stick.root);
}

// Another stick operation taking the library's hold after listen()'s
// anyWriting() check but before the acquire: a race the single-threaded
// test stages through the controller's testing hook. The refusal is
// HeldInProcess, the directWriteRefused dialog has already said it, and
// `problem` stays empty here rather than saying it twice.
void aHeldInProcessRefusalStaysSilentHere(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_held");
    auto controller = f.controller(stick, always(40.0));
    // The last start was refused with a word of its own.
    controller->setHoldAcquireForTesting([] {
        return std::optional<seabass::gui::DirectWriteHold::Refusal>(
            seabass::gui::DirectWriteHold::Refusal{
                seabass::gui::DirectWriteHold::Refusal::Kind::NotTheStick, {}, QString()});
    });
    controller->listen();
    check(!controller->problem().isEmpty(), "a refusal with its words");
    controller->setHoldAcquireForTesting([] {
        return std::optional<seabass::gui::DirectWriteHold::Refusal>(
            seabass::gui::DirectWriteHold::Refusal{
                seabass::gui::DirectWriteHold::Refusal::Kind::HeldInProcess,
                {},
                QStringLiteral("Another Seabass task is writing to T right now. Nothing was written.")});
    });
    controller->listen();
    check(!controller->busy(), "no pass");
    check(controller->problem().isEmpty(),
          "nothing said here, and the earlier problem is gone: " + controller->problem().toStdString());
    check(!f.registry->anyWriting(), "nothing held");
    removeStick(stick.root);
}

// A full stick backup holds a stick (#342): no write (anyWriting), but
// Matching does not listen beside it, and says what runs and what next.
void aBackupKeepsListeningOff(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_backup");
    auto controller = f.controller(stick, always(40.0));
    seabass::gui::DirectWriteHold backup;
    const auto refused = backup.acquire({QStringLiteral("mix-fit-backup-stick")}, QStringLiteral("BACKUPSTICK"), {}, {},
                                        {}, seabass::gui::DirectWriteHold::Kind::ExclusiveOfWrites, {},
                                        QStringLiteral("backup"), QStringLiteral("/nonexistent/BACKUPSTICK"));
    check(!refused.has_value(), "a backup holds another stick");
    check(!f.registry->anyWriting(), "which is no write");
    controller->listen();
    check(!controller->busy(), "no pass beside a backup");
    check(controller->problem() == QStringLiteral("Seabass is backing up BACKUPSTICK right now. Listen when it is done."),
          "says what runs and what next: " + controller->problem().toStdString());
    backup.release();
    controller->listen();
    check(controller->busy() || controller->problem().isEmpty(), "the backup done, it listens");
    check(waitFor([&] { return !controller->busy(); }), "and ends");
    removeStick(stick.root);
}

// A recording being kept from the stick (a shared hold, #231) does not
// keep the pass off it, as it did not before the keep held anything.
void listensWhileARecordingIsKept(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_kept");
    auto controller = f.controller(stick, always(40.0));
    seabass::gui::DirectWriteHold keep;
    check(!keep.acquire({stick.library.libraryId}, QString(), {}, {}, {}, seabass::gui::DirectWriteHold::Kind::Shared)
               .has_value(),
          "a recording is being kept");
    controller->listen();
    check(controller->busy() && controller->problem().isEmpty(),
          "the pass starts beside it: " + controller->problem().toStdString());
    check(waitFor([&] { return !controller->busy(); }), "and ends");
    keep.release();
    removeStick(stick.root);
}

// A pulled stick whose mount folder stays behind, empty, with no event
// said: no save, nothing pruned, no Seabass folder made in its place.
void aMountFolderLeftBehindIsNoStick(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_left_behind");
    Holding holding;
    holding.lingerMs = 50;
    auto controller = f.controller(stick, holding.listener());
    controller->listen();
    check(waitFor([&] { return controller->measuredCount() == 1 && holding.started >= 2; }), "one measured");
    // What a pulled stick leaves: its mount folder, empty.
    fs::remove_all(stick.root / "Contents");
    controller->cancel();
    check(waitFor([&] { return !controller->busy(); }), "the pass ends");
    check(!fs::exists(stick.root / "Seabass"), "nothing written where the stick was");
    check(controller->problem().contains(QStringLiteral("removed")), "said as a pulled stick: "
                                                                          + controller->problem().toStdString());
    removeStick(stick.root);
}

// A track whose grid the library has but could not give (its data
// damaged, a read that threw) is one that could not be read, not one
// without a grid.
void aGridThatCannotBeReadIsUnreadable(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_grid_unreadable");
    auto controller = f.controller(stick, always(40.0));
    controller->setSourcesForTesting(
        [](const MixFitController::Library &, const std::vector<Candidate> &candidates, const Token &) {
            MixFitController::Grids grids;
            for (const Candidate &c : candidates) {
                grids[c.filePath] = c.filePath.find("track0") != std::string::npos ? Beats{} : Beats{{500.0, 1}};
            }
            return grids;
        },
        always(40.0), 1);
    controller->listen();
    // Started, or "the pass ends" below holds at once and says nothing.
    check(controller->busy(), "the pass starts: " + controller->problem().toStdString());
    check(waitFor([&] { return !controller->busy(); }), "the pass ends");
    check(controller->unreadableCount() == 1 && controller->noGridCount() == 0,
          "one could not be read (" + std::to_string(controller->unreadableCount()) + "), none without a grid ("
              + std::to_string(controller->noGridCount()) + "), measured "
              + std::to_string(controller->measuredCount()) + ", problem: " + controller->problem().toStdString());
    removeStick(stick.root);
}

// An Engine library without its database is a library that cannot be
// read, not one whose every track has no grid.
void anEngineLibraryWithoutItsDatabaseIsUnreadable()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_mix_fit_controller_no_database";
    removeStick(root);
    fs::create_directories(root / "Engine Library" / "Database2");
    MixFitController::Library library;
    library.format = "engine";
    library.libraryPath = seabass::pathToUtf8(root / "Engine Library");
    library.stickRoot = seabass::pathToUtf8(root);
    bool threw = false;
    try {
        (void)MixFitController::libraryGrids(library, {{"x.mp3", "1", "", 300.0}}, Token());
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw, "no database: the library cannot be read");
    // The reader itself says so.
    std::string error;
    std::vector<std::string> unreadable;
    const auto read = seabass::infrastructure::engine::readBeatGrids(library.libraryPath, {"1"}, {}, &error, &unreadable);
    check(read.empty() && !error.empty() && unreadable.empty(), "the reader: no database is an error (" + error + ")");
    removeStick(root);
}

// The window learns a pass runs, to ask before it closes; and the time is
// told for the three jobs a pass runs at most, however many it is given.
void theWindowKnowsAPassRuns(Fixture &f)
{
    const Stick stick = makeStick("seabass_mix_fit_controller_window", 100);
    Holding holding;
    holding.lingerMs = 50;
    auto controller = f.controller(stick, holding.listener(), 8);
    // 100 tracks, 2.6 s each, twice as fast with three jobs: 130 s.
    check(controller->minutesToListen() == 3, "the time at three jobs: " + std::to_string(controller->minutesToListen()));
    // As built, not as a test sets it: three jobs at most, on a large
    // computer as on a small one (where the analysis's count, two at the
    // least, is taken as it is).
    using seabass::gui::CpuCores;
    check(MixFitController::listenJobsFor(CpuCores{16, 0}, 32) == MixFitController::ListenJobsAtMost,
          "sixteen cores: three jobs (" + std::to_string(MixFitController::listenJobsFor(CpuCores{16, 0}, 32)) + ")");
    check(MixFitController::listenJobsFor(CpuCores{2, 0}, 4) == 2, "two cores: two jobs");
    const MixFitController asBuilt;
    check(asBuilt.jobs() == MixFitController::listenJobsFor(seabass::gui::cpuCores(), QThread::idealThreadCount()),
          "the controller as built takes that count: " + std::to_string(asBuilt.jobs()));
    auto *passes = seabass::gui::ListenPasses::instance();
    check(!passes->running(), "no pass yet");
    controller->listen();
    check(passes->running(), "a pass runs");
    passes->cancelAll();
    check(controller->stopping(), "cancelled from the window");
    check(waitFor([&] { return !controller->busy(); }), "and it ends");
    check(!passes->running(), "none runs after");
    removeStick(stick.root);
}

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    // Never the user's own lock directory, run outside ctest as well.
    if (qEnvironmentVariableIsEmpty("SEABASS_HOME")) {
        qputenv("SEABASS_HOME", seabass::pathToUtf8(seabass::testing::scratchRoot() / "seabass_mix_fit_home").c_str());
    }
    QCoreApplication app(argc, argv);
    Fixture f;
    nothingIsReadBeforeThePanelAsks(f);
    thePassMeasuresAndKeeps(f);
    listeningWaitsForTheCacheAndTheStick(f);
    aSecondPassIsRefused(f);
    aCancelKeepsWhatWasDone(f);
    aPulledStickEndsThePass(f);
    aFailedSaveEndsThePass(f);
    savesAreSpaced(f);
    gridsThatCannotBeReadEndThePass(f);
    aControllerGoingAwayDoesNotWait(f);
    anotherStickAtTheSameMount(f);
    theCurrentTrackIsTheOneInHand(f);
    memoryIsBookedBeforeTheDecoderOpens();
    aFileChangedDuringItsDecodeIsNotKept(f);
    noLibraryIdIsRefused(f);
    anotherStickThanTheScannedOneIsRefused(f);
    aHeldInProcessRefusalStaysSilentHere(f);
    aBackupKeepsListeningOff(f);
    listensWhileARecordingIsKept(f);
    aMountFolderLeftBehindIsNoStick(f);
    aGridThatCannotBeReadIsUnreadable(f);
    theWindowKnowsAPassRuns(f);
    anEngineLibraryWithoutItsDatabaseIsUnreadable();
    if (failures != 0) {
        std::cerr << failures << " failed\n";
        return 1;
    }
    std::cout << "mix fit controller: all passed\n";
    return 0;
}
