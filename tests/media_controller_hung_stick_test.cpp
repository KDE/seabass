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

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSettings>
#include <QTimer>

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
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

    // ---- 3. the catalog stamps' check with a stat that hangs ---------------
    seabass::infrastructure::media::setStandInSticksForTesting([&]() { return std::vector<DetectedStick>{aStick(mount)}; });
    controller.detect();
    assert(listed() == 1);
    held = true;
    MediaController::setCatalogStampForTesting([&]() { holdWhileHeld(); });
    QElapsedTimer asking;
    asking.start();
    controller.checkCatalogStampsForTesting();
    if (asking.elapsed() > 500) {
        std::cerr << "the check of the catalogs' stamps held the calling (GUI) thread for " << asking.elapsed() << " ms\n";
    }
    assert(asking.elapsed() <= 500 && "the check does not wait for the stat on the GUI thread");
    const int stampTicks = ticksIn(400);
    if (stampTicks < 15) {
        std::cerr << "the window's timer went off " << stampTicks << " times in 400 ms while a catalog was being stat'ed\n";
    }
    assert(stampTicks >= 15 && "the event loop keeps running while a catalog's stat does not answer");
    held = false;
    ticksIn(100);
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

    std::cout << "media_controller_hung_stick_test: all passed\n";
    return 0;
}
