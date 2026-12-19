// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #285: a stick that does not answer must not stop the window.
//
// The refresh after a plug-in or a pull asks the drives (the locator's walk, the probes of each root), and
// every few seconds the catalogs of the listed sticks are stat'ed for a change from outside. Both ran on
// the GUI thread, so a drive that held the call up held the window up with it: on Windows 12 to 15 s with
// no CPU use. A stick that hangs is made here by a stand-in that blocks until the test lets go. While it
// is blocked, the GUI thread's own timer must go on ticking, and when it lets go, the answer arrives.
//
// - case 1: the refresh a plug-in starts (detectInBackground()): the event loop keeps running, the sticks
//   are not listed until the drives answer, then they are.
// - case 2: a second plug-in while the first is out is answered by one run after it, not lost.
// - case 3: the catalog stamps' check (checkCatalogStamps()) on a listed stick whose stat hangs.
// - case 4: a locator that throws on the worker: the list stays, nothing terminates.
// - case 5: an older background answer does not land over a newer detectNow().
// - case 6: after a mount task ends the drives are asked off the GUI thread.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSettings>
#include <QTimer>

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include "gui/media_controller.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::gui::MediaController;
using seabass::application::DetectedStick;

namespace
{
std::atomic<bool> held{false};
std::atomic<int> asked{0};

// Holds the caller while `held` is set, and at most three seconds: a window that is held up by it (the bug)
// then fails the check below instead of never ending.
void holdWhileHeld()
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (held.load() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

DetectedStick aStick(const std::string &mount)
{
    DetectedStick stick;
    stick.devicePath = "/dev/hung1";
    stick.mountPoint = mount;
    stick.label = "HUNG";
    stick.mounted = true;
    return stick;
}

// Runs the event loop for `ms`, and says how many times a 10 ms timer of the GUI thread went off.
int ticksIn(int ms)
{
    int ticks = 0;
    QTimer timer;
    timer.setInterval(10);
    QObject::connect(&timer, &QTimer::timeout, [&] { ++ticks; });
    timer.start();
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return ticks;
}

bool waitUntil(const std::function<bool()> &done, int ms)
{
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    return done();
}
}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const fs::path scratch = seabass::testing::scratchRoot() / "media-controller-hung-stick-test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, seabass::gui::pathToQString(scratch / "config"));

    const std::string mount = seabass::pathToUtf8(scratch / "STICK");
    fs::create_directories(scratch / "STICK");
    MediaController controller;
    const auto listed = [&] { return controller.sticksModel()->sticks().size(); };
    assert(listed() == 0);

    // ---- 1. a plug-in's refresh with a drive that does not answer ----------
    held = true;
    asked = 0;
    seabass::infrastructure::media::setStandInSticksForTesting([&]() {
        ++asked;
        holdWhileHeld();
        return std::vector<DetectedStick>{aStick(mount)};
    });
    controller.detectInBackground();
    const int ticks = ticksIn(400);
    if (ticks < 15) {
        std::cerr << "the window's own timer went off " << ticks << " times in 400 ms while the drives were being asked: "
                  << "the GUI thread was held up by the stick\n";
    }
    assert(ticks >= 15 && "the event loop keeps running while a drive does not answer");
    assert(listed() == 0 && "nothing is listed before the drives answer");
    held = false;
    assert(waitUntil([&] { return listed() == 1; }, 5000) && "the answer arrives once the drive lets go");
    std::cout << "case 1 (a drive that does not answer does not stop the window; the answer is applied when it comes) OK\n";

    // ---- 2. a second plug-in while the first is out -----------------------
    held = true;
    asked = 0;
    seabass::infrastructure::media::setStandInSticksForTesting([&]() {
        ++asked;
        holdWhileHeld();
        return std::vector<DetectedStick>{};  // the stick is gone again by the second ask
    });
    controller.detectInBackground();
    ticksIn(100);
    controller.detectInBackground();
    controller.detectInBackground();
    held = false;
    assert(waitUntil([&] { return listed() == 0 && asked.load() >= 2; }, 5000) && "the request made while one was out is answered");
    ticksIn(200);
    assert(asked.load() == 2 && "two requests while one was out are answered by one more run, not two");
    std::cout << "case 2 (requests while one is out are answered by one more run) OK\n";

    // ---- 3. a plug-in of a stick with both catalogs whose stat hangs --------
    // The first read of the stick's sync badge stamps its catalogs; that stat runs on the read's own thread,
    // not on the GUI thread that applies the answer, and not in the check every five seconds either.
    fs::create_directories(scratch / "CAT" / "PIONEER" / "rekordbox");
    fs::create_directories(scratch / "CAT" / "Engine Library" / "Database2");
    DetectedStick withCatalogs = aStick(seabass::pathToUtf8(scratch / "CAT"));
    withCatalogs.devicePath = "/dev/hung2";
    withCatalogs.label = "CAT";
    withCatalogs.rekordboxPath = seabass::pathToUtf8(scratch / "CAT");
    withCatalogs.enginePath = seabass::pathToUtf8(scratch / "CAT" / "Engine Library");
    seabass::infrastructure::media::setStandInSticksForTesting(
        [withCatalogs]() { return std::vector<DetectedStick>{withCatalogs}; });
    held = true;
    MediaController::setCatalogStampForTesting([&]() { holdWhileHeld(); });
    QElapsedTimer asking;
    asking.start();
    controller.detectInBackground();
    const qint64 askedFor = asking.elapsed();
    const int stampTicks = ticksIn(800);
    if (askedFor > 200 || stampTicks < 30) {
        std::cerr << "a plug-in of a stick whose catalogs do not answer: the call took " << askedFor << " ms, the window's timer went off "
                  << stampTicks << " times in 800 ms\n";
    }
    assert(askedFor <= 200 && stampTicks >= 30 && "the GUI thread does not stat the new stick's catalogs");
    asking.restart();
    controller.checkCatalogStampsForTesting();
    assert(asking.elapsed() <= 200 && "the check of the stamps does not wait for the stat on the GUI thread");
    held = false;
    assert(waitUntil([&] { return listed() == 1; }, 5000));
    ticksIn(200);
    MediaController::setCatalogStampForTesting({});
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::cout << "case 3 (a catalog stat that hangs does not stop the window) OK\n";

    // ---- 4. a locator that throws leaves the list as it was ----------------
    seabass::infrastructure::media::setStandInSticksForTesting([]() -> std::vector<DetectedStick> { throw std::runtime_error("the drive is gone"); });
    controller.detectInBackground();
    ticksIn(300);
    assert(listed() == 1 && "a refresh that could not ask the drives leaves the list as it was, and the program running");
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::cout << "case 4 (a locator that throws leaves the list as it was) OK\n";

    // ---- 5. an older answer does not land over a newer detectNow() ----------
    // E.g. after an eject: the stick is gone in the list made in place, and an ask that began while it was
    // still there must not bring it back (a save waiting for it would be told it returned).
    seabass::infrastructure::media::setStandInSticksForTesting([&]() { return std::vector<DetectedStick>{}; });
    controller.detectNow();
    assert(listed() == 0);
    held = true;
    seabass::infrastructure::media::setStandInSticksForTesting([&]() {
        holdWhileHeld();
        return std::vector<DetectedStick>{aStick(mount)};
    });
    controller.detectInBackground();
    ticksIn(100);  // the worker is inside the walk now, with the stick still there
    seabass::infrastructure::media::setStandInSticksForTesting([&]() { return std::vector<DetectedStick>{}; });
    controller.detectNow();
    assert(listed() == 0);
    held = false;
    ticksIn(500);
    if (listed() != 0) {
        std::cerr << "rows after the stale answer landed: " << listed() << "\n";
    }
    assert(listed() == 0 && "a background answer older than the last detectNow() is not applied");
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::cout << "case 5 (an older answer does not land over a newer one) OK\n";

    // ---- 6. after a mount or an eject the drives are asked off the GUI thread -
    // onTaskFinished() used to walk and scan in place; now it asks like a plug-in does.
    MediaController::setMediaTaskForTesting([](bool, const QString &) {
        seabass::gui::MediaTaskResult done;
        done.success = true;
        done.mountedHere = true;
        return done;
    });
    held = true;
    seabass::infrastructure::media::setStandInSticksForTesting([&]() {
        holdWhileHeld();
        return std::vector<DetectedStick>{aStick(mount)};
    });
    DetectedStick unmounted = aStick(std::string());
    unmounted.mounted = false;
    controller.mountStick(QString::fromStdString(unmounted.devicePath));
    QElapsedTimer afterMount;
    afterMount.start();
    const int mountTicks = ticksIn(600);
    if (mountTicks < 25) {
        std::cerr << "after a mount task the window's timer went off " << mountTicks << " times in 600 ms (" << afterMount.elapsed()
                  << " ms)\n";
    }
    assert(mountTicks >= 25 && "a finished mount does not walk the drives on the GUI thread");
    held = false;
    ticksIn(300);
    MediaController::setMediaTaskForTesting({});
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::cout << "case 6 (a finished mount asks the drives off the GUI thread) OK\n";

    // ---- 7. an ask kept from before openFolder() does not repeat itself -----
    {
        const fs::path both = scratch / "FOLDER";
        fs::create_directories(both / "PIONEER" / "rekordbox");
        {
            std::ofstream out(both / "PIONEER" / "rekordbox" / "export.pdb");
            out << "x";
        }
        held = true;
        seabass::infrastructure::media::setStandInSticksForTesting([&]() {
            holdWhileHeld();
            return std::vector<DetectedStick>{};
        });
        controller.detectInBackground();  // A: out, held
        ticksIn(50);
        controller.detectInBackground();  // B: kept for later, made with no folder open
        asked = 0;
        seabass::infrastructure::media::setStandInSticksForTesting([&]() {
            ++asked;
            return std::vector<DetectedStick>{};
        });
        assert(controller.openFolder(seabass::gui::pathToQString(both)).isEmpty());  // detectNow() drops what was asked
        const int afterOpen = asked.load();
        held = false;
        ticksIn(1000);
        const int walks = asked.load() - afterOpen;
        if (walks > 3) {
            std::cerr << "walks in the second after the held ask landed: " << walks << "\n";
        }
        assert(walks <= 3 && "an ask made before the folder was opened does not repeat itself without end");
        controller.closeFolder(seabass::gui::pathToQString(both));
        ticksIn(200);
        seabass::infrastructure::media::setStandInSticksForTesting({});
        std::cout << "case 7 (an ask kept from before openFolder() does not repeat itself) OK\n";
    }

    std::cout << "media_controller_hung_stick_test: all passed\n";
    return 0;
}
