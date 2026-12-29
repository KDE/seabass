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
// - case 8: opening and closing a folder do not walk the drives on the GUI thread (#285).
// - case 9: the constructor waits a moment for the first walk and no longer; the list says it is being looked for.
// - case 12: quitting unmounts what Seabass mounted, asks no other drive, and does not wait for ever (#637).
// - case 11: a drive that does not answer is not taken for one that was pulled (#637).
// - case 13: one that is pulled while it does not answer is gone, and another at its place is another.
// - case 14: a late answer from before a write is not taken for what is on the stick now.
// - case 15: opening a folder waits for no drive for long, and does not ask a silent one.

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
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include "gui/media_controller.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/media/drive_looks.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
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

bool waitUntil(const std::function<bool()> &done, int ms = seabass::tests::HangLimitMs)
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
    auto firstWindow = std::make_unique<MediaController>();
    MediaController &controller = *firstWindow;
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
    assert(waitUntil([&] { return listed() == 1; }) && "the answer arrives once the drive lets go");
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
    assert(waitUntil([&] { return listed() == 0 && asked.load() >= 2; }) && "the request made while one was out is answered");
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
    assert(waitUntil([&] { return listed() == 1; }));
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

    // ---- 8. a folder opened and closed while a drive does not answer --------
    {
        const fs::path folder = scratch / "FOLDER8";
        fs::create_directories(folder / "PIONEER" / "rekordbox");
        {
            std::ofstream out(folder / "PIONEER" / "rekordbox" / "export.pdb");
            out << "x";
        }
        held = true;
        seabass::infrastructure::media::setStandInSticksForTesting([&]() {
            holdWhileHeld();
            return std::vector<DetectedStick>{};
        });
        QElapsedTimer clock;
        clock.start();
        const QString problem = controller.openFolder(seabass::gui::pathToQString(folder));
        const qint64 openTook = clock.elapsed();
        if (openTook > 2500) {
            std::cerr << "openFolder() took " << openTook << " ms while the drives were being asked: the GUI thread walked them\n";
        }
        assert(problem.isEmpty() && openTook < 2500 && "opening a folder does not wait for a drive that does not answer");
        bool folderListed = false;
        for (const DetectedStick &stick : controller.sticksModel()->sticks()) {
            folderListed = folderListed || stick.isFolder;
        }
        assert(folderListed && "the folder is listed at once, before the drives answer");
        clock.restart();
        controller.closeFolder(seabass::gui::pathToQString(folder));
        const qint64 closeTook = clock.elapsed();
        if (closeTook > 2500) {
            std::cerr << "closeFolder() took " << closeTook << " ms\n";
        }
        assert(closeTook < 2500 && "closing a folder does not wait for a drive that does not answer");
        for (const DetectedStick &stick : controller.sticksModel()->sticks()) {
            assert(!stick.isFolder && "the folder's row is gone at once");
        }
        held = false;
        ticksIn(300);
        seabass::infrastructure::media::setStandInSticksForTesting({});
        std::cout << "case 8 (opening and closing a folder do not walk the drives on the GUI thread) OK\n";
    }

    // ---- 9. a window opened while a drive does not answer -------------------
    {
        held = true;
        seabass::infrastructure::media::setStandInSticksForTesting([&]() {
            holdWhileHeld();
            return std::vector<DetectedStick>{aStick(mount)};
        });
        QElapsedTimer clock;
        clock.start();
        MediaController opened;
        const qint64 tookToOpen = clock.elapsed();
        if (tookToOpen > 2500) {
            std::cerr << "the constructor took " << tookToOpen << " ms with a drive that does not answer\n";
        }
        assert(tookToOpen < 2500 && "the window is made after a moment, not after the drive");
        assert(opened.listing() && "the list says it is being looked for");
        assert(opened.sticksModel()->sticks().empty());
        held = false;
        assert(waitUntil([&] { return !opened.listing(); }) && "the answer ends the looking");
        assert(opened.sticksModel()->sticks().size() == 1);
        seabass::infrastructure::media::setStandInSticksForTesting({});
        std::cout << "case 9 (the constructor does not wait for a drive that does not answer) OK\n";
    }

    // ---- 10. a first walk that throws ---------------------------------------
    {
        seabass::infrastructure::media::setStandInSticksForTesting(
            []() -> std::vector<DetectedStick> { throw std::runtime_error("the drive is gone"); });
        MediaController failing;
        assert(waitUntil([&] { return !failing.listing(); }) && "a walk that throws ends the looking, it is not shown for good");
        assert(failing.sticksModel()->sticks().empty());
        seabass::infrastructure::media::setStandInSticksForTesting({});
        std::cout << "case 10 (a first walk that throws does not leave the list looking for ever) OK\n";
    }

    // ---- 11. one drive of two does not answer --------------------------------
    // The app has one window. A second one would list the late drives too, and
    // tell of them through StickEvents, which all share.
    firstWindow.reset();
    {
        namespace media = seabass::infrastructure::media;
        using Model = seabass::gui::DetectedStickListModel;
        static std::atomic<bool> silent{false};
        static std::atomic<int> plugged{1};
        // HERE has a library and a strong identity; the second one comes later,
        // with one (NEW) or with none at all, by what `plugged` says.
        media::setStandInSticksForTesting([mount] {
            DetectedStick here = aStick(mount);
            here.label = "HERE";
            here.identity.label = "HERE";
            here.identity.filesystemUuid = "HERE-0001";
            here.rekordboxPath = mount + "/PIONEER";
            std::vector<DetectedStick> sticks{here};
            if (plugged > 1) {
                DetectedStick second = aStick("/seabass-no-such-place");
                second.devicePath = "/dev/second1";
                if (plugged == 2) {
                    second.label = second.identity.label = "NEW";
                    second.identity.filesystemUuid = "NEW-0001";
                } else {
                    second.label.clear();
                }
                sticks.push_back(second);
            }
            return sticks;
        });
        media::setStandInDriveAskedForTesting([](const std::string &) {
            seabass::tests::holdUntil("the drive that does not answer", [] { return !silent.load(); });
        });
        for (const int second : {2, 3}) {
            plugged = 1;
            silent = false;
            MediaController window;
            assert(waitUntil([&] { return window.sticksModel()->sticks().size() == 1; }));
            QCoreApplication::processEvents();
            int gone = 0;
            int came = 0;
            int back = 0;
            QObject::connect(&window, &MediaController::stickGone, [&] { ++gone; });
            QObject::connect(&window, &MediaController::stickRemoved, [&] { ++gone; });
            QObject::connect(&window, &MediaController::stickReturned, [&] { ++back; });
            QObject::connect(&window, &MediaController::stickAppeared, [&] { ++came; });
            QObject context;
            QObject::connect(&seabass::gui::StickEvents::instance(), &seabass::gui::StickEvents::stickBack, &context,
                             [&] { ++back; });
            const auto shown = [&](int row, int role) {
                return window.sticksModel()->data(window.sticksModel()->index(row), role);
            };

            media::driveListedWithinMs = 300;
            silent = true;
            plugged = second;
            window.detectInBackground();
            assert(waitUntil([&] { return window.sticksModel()->sticks().size() == 2; })
                   && "the drives are listed though none answers");
            const int newRow = shown(0, Model::DevicePathRole).toString() == QStringLiteral("/dev/second1") ? 0 : 1;
            assert(shown(1 - newRow, Model::LabelRole).toString() == QStringLiteral("HERE"));
            assert(shown(1 - newRow, Model::HasRekordboxRole).toBool() && "its row stays as it was");
            assert(!shown(1 - newRow, Model::UnansweredRole).toBool());
            assert(shown(newRow, Model::UnansweredRole).toBool() && "nothing is known of the new one");
            window.detectNow();
            ticksIn(100);
            if (gone + came + back != 0) {
                std::cerr << "case 11: while silent: gone " << gone << ", came " << came << ", back " << back << "\n";
            }
            assert(gone == 0 && came == 0 && back == 0);

            media::driveListedWithinMs = seabass::tests::HangLimitMs;
            silent = false;
            assert(waitUntil([&] { return !shown(newRow, Model::UnansweredRole).toBool(); }) && "it is listed as it answers");
            ticksIn(100);
            if (gone != 0 || back != 1 || came != (second == 2 ? 1 : 0)) {
                std::cerr << "case 11: answered: gone " << gone << ", came " << came << ", back " << back << "\n";
            }
            // Told once, as any stick that comes; of HERE nobody hears.
            assert(gone == 0 && back == 1 && came == (second == 2 ? 1 : 0));
        }
        media::driveListedWithinMs = 3000;
        media::setStandInDriveAskedForTesting({});
        media::setStandInSticksForTesting({});
        std::cout << "case 11 (a drive that does not answer is not taken for one that was pulled) OK\n";
    }

    // ---- 12. quitting with drives that do not answer ------------------------
    {
        namespace media = seabass::infrastructure::media;
        // Outlives the unmounts that were left behind.
        struct Seen
        {
            std::atomic<bool> hang{false};
            std::atomic<int> hanging{0};
            std::atomic<int> othersAsked{0};
            std::atomic<int> unmounts{0};
        };
        for (const bool ownHangs : {false, true}) {
            const auto seen = std::make_shared<Seen>();
            media::setStandInSticksForTesting([mount] {
                DetectedStick own = aStick(mount);
                own.devicePath = "/dev/own1";
                DetectedStick other = aStick("/seabass-no-such-place");
                other.devicePath = "/dev/other1";
                return std::vector<DetectedStick>{own, other};
            });
            MediaController::setMediaTaskForTesting([seen, ownHangs](bool mounts, const QString &devicePath) {
                seabass::gui::MediaTaskResult result;
                result.success = true;
                result.mountedHere = mounts;
                if (!mounts) {
                    assert(devicePath == QStringLiteral("/dev/own1"));
                    ++seen->unmounts;
                    if (ownHangs) {
                        ++seen->hanging;
                        seabass::tests::holdUntil("the unmount that does not end", [&] { return !seen->hang.load(); });
                        --seen->hanging;
                    }
                }
                return result;
            });
            auto window = std::make_unique<MediaController>();
            window->mountStick(QStringLiteral("/dev/own1"));
            assert(waitUntil([&] { return !window->busy(); }));
            // The list made after the mount, so that nothing is out at the end.
            window->detectNow();
            ticksIn(300);
            seen->hang = true;
            media::setStandInDriveAskedForTesting([seen, mount](const std::string &mountPoint) {
                if (mountPoint != mount) {
                    ++seen->othersAsked;
                    seabass::tests::holdUntil("the other drive", [&] { return !seen->hang.load(); });
                }
            });
            MediaController::releaseMountsWithinMs = ownHangs ? 300 : seabass::tests::HangLimitMs;
            window.reset();
            assert(seen->unmounts == 1 && "the stick Seabass mounted is unmounted");
            assert(seen->othersAsked == 0 && "no other drive is asked");
            assert(seen->hanging == (ownHangs ? 1 : 0) && "one that hangs is left to itself");
            seen->hang = false;
            assert(waitUntil([&] { return seen->hanging == 0; }));
        }
        MediaController::releaseMountsWithinMs = 10000;
        MediaController::setMediaTaskForTesting({});
        media::setStandInDriveAskedForTesting({});
        media::setStandInSticksForTesting({});
        std::cout << "case 12 (quitting asks only the sticks Seabass mounted, and not for ever) OK\n";
    }

    // ---- 13. pulled while it does not answer, another stick at its place ----
    {
        namespace media = seabass::infrastructure::media;
        using Model = seabass::gui::DetectedStickListModel;
        static std::atomic<bool> silent{false};
        static std::atomic<int> plugged{1};  // 0 none, 1 HERE, 2 OTHER
        media::setStandInSticksForTesting([mount] {
            std::vector<DetectedStick> sticks;
            if (plugged != 0) {
                DetectedStick stick = aStick(mount);
                stick.label = stick.identity.label = plugged == 1 ? "HERE" : "OTHER";
                stick.identity.filesystemUuid = plugged == 1 ? "HERE-0013" : "OTHER-0013";
                if (plugged == 1) {
                    stick.rekordboxPath = mount + "/PIONEER";
                }
                sticks.push_back(stick);
            }
            return sticks;
        });
        media::setStandInDriveAskedForTesting([](const std::string &) {
            seabass::tests::holdUntil("the drive that does not answer", [] { return !silent.load(); });
        });
        for (const bool anotherAtOnce : {false, true}) {
            plugged = 1;
            silent = false;
            media::driveListedWithinMs = seabass::tests::HangLimitMs;
            MediaController window;
            assert(waitUntil([&] { return window.sticksModel()->sticks().size() == 1; }));
            QCoreApplication::processEvents();
            int gone = 0;
            int removed = 0;
            int returned = 0;
            int came = 0;
            QObject::connect(&window, &MediaController::stickGone, [&] { ++gone; });
            QObject::connect(&window, &MediaController::stickRemoved, [&] { ++removed; });
            QObject::connect(&window, &MediaController::stickReturned, [&] { ++returned; });
            QObject::connect(&window, &MediaController::stickAppeared, [&] { ++came; });
            const auto shown = [&](int role) { return window.sticksModel()->data(window.sticksModel()->index(0), role); };

            media::driveListedWithinMs = 300;
            silent = true;
            window.detectNow();
            assert(window.sticksModel()->sticks().front().silent && "it is silent");
            assert(gone == 0 && removed == 0);

            if (!anotherAtOnce) {
                plugged = 0;
                window.detectNow();
                assert(window.sticksModel()->sticks().empty() && "pulled, it leaves the list");
                assert(gone == 1 && removed == 1 && "and is told of, though it never answered again");
            }
            plugged = 2;
            window.detectNow();
            assert(window.sticksModel()->sticks().size() == 1);
            assert(shown(Model::UnansweredRole).toBool() && "nothing is known of the other stick");
            assert(!shown(Model::HasRekordboxRole).toBool() && "least of all what was on the first");
            assert(removed == 1 && "the first one is gone");
            assert(came == 0 && returned == 0 && "the other is told of when it answers");

            media::driveListedWithinMs = seabass::tests::HangLimitMs;
            silent = false;
            assert(waitUntil([&] { return !shown(Model::UnansweredRole).toBool(); }) && "it is listed as it answers");
            ticksIn(100);
            assert(shown(Model::LabelRole).toString() == QStringLiteral("OTHER"));
            assert(!shown(Model::HasRekordboxRole).toBool());
            assert(removed == 1 && came == 1 && returned == 0 && "and is not the first one come back");
        }
        media::driveListedWithinMs = 3000;
        media::setStandInDriveAskedForTesting({});
        media::setStandInSticksForTesting({});
        std::cout << "case 13 (pulled while it does not answer is gone, another at its place is another) OK\n";
    }

    // ---- 14. a late answer from before a write ------------------------------
    {
        namespace media = seabass::infrastructure::media;
        using Model = seabass::gui::DetectedStickListModel;
        static std::atomic<bool> silent{false};
        static std::atomic<bool> hasLibrary{false};
        static std::atomic<int> hanging{0};
        media::setStandInSticksForTesting([mount] {
            DetectedStick stick = aStick(mount);
            stick.identity.label = "HUNG";
            stick.identity.filesystemUuid = "HUNG-0014";
            if (hasLibrary) {
                stick.rekordboxPath = mount + "/PIONEER";
            }
            return std::vector<DetectedStick>{stick};
        });
        media::setStandInDriveAskedForTesting([](const std::string &) {
            ++hanging;
            seabass::tests::holdUntil("the drive that does not answer", [] { return !silent.load(); });
            --hanging;
        });
        // The write ends before the late answer comes, or just after it.
        for (const bool answersFirst : {false, true}) {
            silent = false;
            hasLibrary = false;
            media::driveListedWithinMs = seabass::tests::HangLimitMs;
            MediaController window;
            assert(waitUntil([&] { return window.sticksModel()->sticks().size() == 1; }));
            const auto listsALibrary = [&] {
                return window.sticksModel()->data(window.sticksModel()->index(0), Model::HasRekordboxRole).toBool();
            };
            assert(!listsALibrary());

            media::driveListedWithinMs = 300;
            silent = true;
            window.detectNow();
            assert(window.sticksModel()->sticks().front().silent);
            media::driveListedWithinMs = seabass::tests::HangLimitMs;
            if (answersFirst) {
                silent = false;
                // Without the event loop: the list it sets off is not made yet.
                seabass::tests::holdUntil("the late answer", [] { return seabass::application::looksRunning == 0; });
                assert(seabass::application::looksRunning == 0);
            }
            hasLibrary = true;
            seabass::gui::StickEvents::instance().announceStickContentsChanged(seabass::gui::pathToQString(scratch / "STICK"));
            ticksIn(50);
            silent = false;
            assert(waitUntil(listsALibrary) && "what was written is listed, not what the stick held before");
            ticksIn(700);  // and stays, after the list the late answer sets off
            assert(listsALibrary() && hanging == 0);
        }
        media::driveListedWithinMs = 3000;
        media::setStandInDriveAskedForTesting({});
        media::setStandInSticksForTesting({});
        std::cout << "case 14 (a late answer from before a write does not hide what was written) OK\n";
    }

    // ---- 15. opening a folder while a stick does not answer ------------------
    {
        namespace media = seabass::infrastructure::media;
        const fs::path folder = scratch / "FOLDER15";
        fs::create_directories(folder / "PIONEER" / "rekordbox");
        {
            std::ofstream out(folder / "PIONEER" / "rekordbox" / "export.pdb");
            out << "x";
        }
        static std::atomic<bool> silent{false};
        static std::atomic<bool> rootHangs{false};
        static std::atomic<int> rootsAsked{0};
        static std::atomic<int> hanging{0};
        media::setStandInSticksForTesting([mount] {
            DetectedStick stick = aStick(mount);
            stick.identity.filesystemUuid = "HUNG-0015";
            return std::vector<DetectedStick>{stick};
        });
        media::setStandInDriveAskedForTesting([](const std::string &) {
            ++hanging;
            seabass::tests::holdUntil("the stick that is silent", [] { return !silent.load(); });
            --hanging;
        });
        MediaController::stickRootAskedForTesting() = [] {
            ++hanging;
            ++rootsAsked;
            seabass::tests::holdUntil("the stick's own root", [] { return !rootHangs.load(); });
            --hanging;
        };
        for (const bool listedAsSilent : {true, false}) {
            silent = false;
            rootHangs = false;
            media::driveListedWithinMs = seabass::tests::HangLimitMs;
            MediaController window;
            assert(waitUntil([&] { return window.sticksModel()->sticks().size() == 1; }));
            media::driveListedWithinMs = 300;
            if (listedAsSilent) {
                silent = true;
                window.detectNow();
                assert(window.sticksModel()->sticks().front().silent);
            }
            rootsAsked = 0;
            rootHangs = true;
            // It returns while the stick still hangs.
            const QString problem = window.openFolder(seabass::gui::pathToQString(folder));
            assert(problem.isEmpty() && hanging > 0 && "the folder is opened, the stick left to itself");
            assert(rootsAsked == (listedAsSilent ? 0 : 1) && "one that is silent already is not asked");
            window.closeFolder(seabass::gui::pathToQString(folder));
            silent = false;
            rootHangs = false;
            media::driveListedWithinMs = seabass::tests::HangLimitMs;
            assert(waitUntil([&] { return hanging == 0; }));
            ticksIn(300);  // the lists still out
        }
        media::driveListedWithinMs = 3000;
        MediaController::stickRootAskedForTesting() = {};
        media::setStandInDriveAskedForTesting({});
        media::setStandInSticksForTesting({});
        std::cout << "case 15 (opening a folder does not wait for a stick that does not answer) OK\n";
    }

    std::cout << "media_controller_hung_stick_test: all passed\n";
    return 0;
}
