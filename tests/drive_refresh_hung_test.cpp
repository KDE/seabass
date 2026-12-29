// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #285, the pages that list the drives: Restore a stick backup and Format a USB drive.
//
// Both walked the drives from refresh() on the GUI thread, once when the page was made and again after
// each plug-in or pull. A drive that does not answer held the window up. The walk is held here with a
// stand-in that blocks until the test lets go (at most three seconds, so a window that is held up fails
// the check instead of never ending). While it is held, refresh() must return at once and the GUI
// thread's timer must go on; when it lets go, the drives are listed.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTimer>

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "application/bounded_look.hpp"
#include "application/ports/removable_media_locator.hpp"
#include "infrastructure/media/drive_looks.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/unfinished_restores.hpp"
#include "gui/format_usb_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "scratch_path.hpp"

using seabass::application::DetectedStick;
using seabass::gui::FormatUsbController;
using seabass::gui::RestoreStickBackupController;

namespace
{
std::atomic<bool> held{false};

// Holds while `held` is set, and three seconds at most, on purpose: a page
// that asks it on the GUI thread (the bug) then fails the check of how long
// that took, instead of never ending.
std::vector<DetectedStick> aHungDrive()
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (held.load() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    DetectedStick disk;
    disk.devicePath = "/dev/hung1";
    disk.wholeDiskPath = "/dev/hung";
    disk.label = "HUNG";
    disk.capacityBytes = 32ull << 30;
    return {disk};
}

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

template <typename Controller>
void check(const char *page)
{
    held = true;
    seabass::infrastructure::media::setStandInSticksForTesting(aHungDrive);
    QElapsedTimer asking;
    asking.start();
    Controller controller;  // lists the drives when it is made
    controller.refresh();
    if (asking.elapsed() > 500) {
        std::cerr << page << ": making the page and asking again held the GUI thread for " << asking.elapsed() << " ms\n";
    }
    assert(asking.elapsed() <= 500 && "the page does not wait for the drives on the GUI thread");
    const int ticks = ticksIn(300);
    assert(ticks >= 10 && "the event loop keeps running while a drive does not answer");
    assert(controller.disks().isEmpty() && "nothing is listed before the drives answer");
    held = false;
    assert(waitUntil([&] { return !controller.disks().isEmpty(); }) && "the drives are listed once they answer");
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::cout << page << ": a drive that does not answer does not stop the window OK\n";
}
// The walk throws (a stick pulled while it is asked): the page stops saying it is looking, says so, and a
// later ask lists the drives.
template <typename Controller>
void checkThrow(const char *page)
{
    seabass::infrastructure::media::setStandInSticksForTesting(
        []() -> std::vector<DetectedStick> { throw std::runtime_error("the drive went away"); });
    Controller controller;
    assert(controller.listing() && "the first walk is out");
    assert(waitUntil([&] { return !controller.listing(); }) && "a walk that threw ends the looking");
    assert(controller.disks().isEmpty());
    assert(controller.errorMessage().contains(QStringLiteral("the drive went away")) && "and says why");
    assert(controller.errorMessage().contains(QStringLiteral("again")) && "and what to do");
    // The next plug-in lists again (the page's monitor), with no refresh() called from here.
    seabass::infrastructure::media::setStandInSticksForTesting([]() { return aHungDrive(); });
    held = false;
    seabass::infrastructure::media::announceMediaChangeForTesting();
    assert(waitUntil([&] { return !controller.disks().isEmpty(); }) && "a plug-in lists the drives again");
    assert(!controller.errorMessage().contains(QStringLiteral("could not be listed")) && "and takes the error away");
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::cout << page << ": a walk that throws ends the looking and says so OK\n";
}
// A message the page already has (a restore's, a format's) is not replaced by a failed walk.
void checkKeepsOtherErrors()
{
    seabass::infrastructure::media::setStandInSticksForTesting([]() { return std::vector<DetectedStick>{}; });
    {
        RestoreStickBackupController controller;
        controller.setArchivePath(QStringLiteral("/nonexistent/folder/backup.zip"));
        controller.analyze(QString());
        assert(waitUntil([&] { return !controller.errorMessage().isEmpty(); }) && "the backup cannot be read: said");
        const QString said = controller.errorMessage();
        seabass::infrastructure::media::setStandInSticksForTesting(
            []() -> std::vector<DetectedStick> { throw std::runtime_error("the drive went away"); });
        seabass::infrastructure::media::announceMediaChangeForTesting();
        QElapsedTimer waited;
        waited.start();
        while (waited.elapsed() < 2500) {  // the debounce, and the walk
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        assert(controller.errorMessage() == said && "a failed walk does not replace the restore page's own message");
    }
    seabass::infrastructure::media::setStandInSticksForTesting([]() { return std::vector<DetectedStick>{}; });
    {
        FormatUsbController controller;
        assert(waitUntil([&] { return !controller.listing(); }));
        controller.format(QStringLiteral("/dev/not-chosen"), QStringLiteral("fat32"), QStringLiteral("L"));
        const QString said = controller.errorMessage();
        assert(!said.isEmpty() && "the format of a drive nobody picked is refused, and says so");
        seabass::infrastructure::media::setStandInSticksForTesting(
            []() -> std::vector<DetectedStick> { throw std::runtime_error("the drive went away"); });
        seabass::infrastructure::media::announceMediaChangeForTesting();
        QElapsedTimer waited;
        waited.start();
        while (waited.elapsed() < 2500) {  // the debounce, and the walk
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        assert(controller.errorMessage() == said && "a failed walk does not replace the format page's own message");
    }
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::cout << "a failed walk keeps the message the page already has OK\n";
}
// #402: a drive a backup or a restore has is not formatted, also a blank
// one being restored to, which has no library and so no lock to refuse it.
// The format task is a stand-in, so nothing could be formatted even if the
// refusal were missing.
void checkFormatRefusedDuringJob()
{
    const std::filesystem::path mount = seabass::testing::scratchRoot() / "seabass_format_job_drive";
    std::filesystem::create_directories(mount);
    seabass::infrastructure::media::setStandInSticksForTesting([mount]() {
        DetectedStick disk;
        disk.devicePath = "/dev/jobdisk1";
        disk.wholeDiskPath = "/dev/jobdisk";
        disk.label = "JOB";
        disk.capacityBytes = 32ull << 30;
        disk.mounted = true;
        disk.mountPoint = seabass::pathToUtf8(mount);
        return std::vector<DetectedStick>{disk};
    });
    static std::atomic<bool> formatted{false};
    FormatUsbController::setFormatTaskForTesting([] {
        formatted = true;
        return seabass::gui::FormatUsbTaskResult{};
    });
    {
        FormatUsbController controller;
        assert(waitUntil([&] { return !controller.disks().isEmpty(); }) && "the drive is listed");
        controller.chooseDrive(QStringLiteral("/dev/jobdisk"));
        {
            const auto job = seabass::infrastructure::holdStickForJob(mount, "restore");
            controller.format(QStringLiteral("/dev/jobdisk"), QStringLiteral("fat32"), QStringLiteral("JOB"));
            const QString said = controller.errorMessage();
            // One wording (#342): what the closed Format card says.
            const QString card = seabass::gui::EditSessionRegistry::instance()->jobRefusal(
                QString(), QStringLiteral("format"), seabass::gui::pathToQString(mount));
            if (said != card || !said.startsWith(QStringLiteral("Seabass is restoring a backup to "))
                || !said.endsWith(QStringLiteral(" right now. Format it when the restore is done."))) {
                std::cerr << "format during a restore said: " << said.toStdString() << ", the card: "
                          << card.toStdString() << "\n";
            }
            assert(said == card && said.startsWith(QStringLiteral("Seabass is restoring a backup to "))
                   && said.endsWith(QStringLiteral(" right now. Format it when the restore is done.")));
            waitUntil([] { return formatted.load(); }, 500);
            assert(!controller.busy() && !formatted && "nothing started");
        }
    }
    FormatUsbController::setFormatTaskForTesting({});
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::error_code ec;
    std::filesystem::remove_all(mount, ec);
    std::cout << "format page: a drive a restore has is not formatted OK\n";
}
// #232: a restore that did not finish is remembered for the stick, so a
// backup of the half-restored stick asks first. A format leaves nothing of
// that library: once it has succeeded the record goes. A failed format
// keeps it. The format task is a stand-in.
void checkFormatForgetsAnUnfinishedRestore()
{
    const std::filesystem::path mount = seabass::testing::scratchRoot() / "seabass_format_half_restored";
    std::filesystem::create_directories(mount);
    seabass::infrastructure::media::setStandInSticksForTesting([mount]() {
        DetectedStick disk;
        disk.devicePath = "/dev/halfdisk1";
        disk.wholeDiskPath = "/dev/halfdisk";
        disk.label = "HALF";
        disk.capacityBytes = 32ull << 30;
        disk.mounted = true;
        disk.mountPoint = seabass::pathToUtf8(mount);
        return std::vector<DetectedStick>{disk};
    });
    const QString strongId = QStringLiteral("uuid:half-restored-format");
    seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([mount, strongId](const QString &root) {
        seabass::gui::EditSessionRegistry::ProbedIdentity probed;
        if (seabass::gui::pathFromQString(root) == mount) {
            probed.id = strongId;
            probed.strong = true;
        }
        return probed;
    });
    seabass::gui::UnfinishedRestoreStore store;
    seabass::gui::UnfinishedRestore record;
    record.strongId = strongId;
    record.stickLabel = QStringLiteral("HALF");
    record.backupName = QStringLiteral("HALF");
    record.startedUtc = QStringLiteral("2026-12-22T10:00:00Z");
    assert(store.put(record));
    static std::atomic<bool> failIt{true};
    FormatUsbController::setFormatTaskForTesting([] {
        seabass::gui::FormatUsbTaskResult result;
        if (failIt) {
            result.errorMessage = QStringLiteral("the format failed");
        }
        return result;
    });
    for (const bool fail : {true, false}) {
        failIt = fail;
        FormatUsbController controller;
        assert(waitUntil([&] { return !controller.disks().isEmpty(); }) && "the drive is listed");
        controller.chooseDrive(QStringLiteral("/dev/halfdisk"));
        controller.format(QStringLiteral("/dev/halfdisk"), QStringLiteral("fat32"), QStringLiteral("HALF"));
        assert(controller.busy() && "the format started");
        assert(waitUntil([&] { return !controller.busy(); }));
        const auto left = store.find(strongId).lookup;
        if (fail && left != seabass::gui::UnfinishedRestoreStore::Lookup::Found) {
            std::cerr << "a failed format dropped the unfinished-restore record\n";
        }
        if (!fail && left != seabass::gui::UnfinishedRestoreStore::Lookup::None) {
            std::cerr << "a format left the unfinished-restore record behind\n";
        }
        assert(left == (fail ? seabass::gui::UnfinishedRestoreStore::Lookup::Found
                             : seabass::gui::UnfinishedRestoreStore::Lookup::None));
    }
    FormatUsbController::setFormatTaskForTesting({});
    seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::error_code ec;
    std::filesystem::remove_all(mount, ec);
    std::cout << "format page: a format forgets a restore that did not finish OK\n";
}
// #232: a format that failed once it had begun leaves the drive half
// formatted. The page says so, never formats again by itself, and drops the
// pick and the list, so the next Format cannot reach the old device: after a
// pull the stick may come back with no label or at another device. The text
// promises nothing about the files. A format refused before it began keeps
// its own words and the pick. The format task is a stand-in.
void checkHalfFormatted()
{
    seabass::infrastructure::media::setStandInSticksForTesting([]() {
        DetectedStick disk;
        disk.devicePath = "/dev/cutdisk1";
        disk.wholeDiskPath = "/dev/cutdisk";
        disk.label = "CUT";
        disk.capacityBytes = 32ull << 30;
        disk.identity.label = "CUT";
        disk.identity.filesystemUuid = "CUT-0001";
        disk.identity.capacityBytes = disk.capacityBytes;
        return std::vector<DetectedStick>{disk};
    });
    using seabass::application::FormatState;
    struct Row
    {
        FormatState state;
        bool gone;
    };
    static std::atomic<int> runs{0};
    for (const Row row : {Row{FormatState::Begun, true}, Row{FormatState::Begun, false},
                          Row{FormatState::Busy, false}, Row{FormatState::Untouched, false}}) {
        const bool started = row.state != FormatState::Untouched;
        const bool busy = row.state == FormatState::Busy;
        FormatUsbController::setFormatTaskForTesting([row] {
            ++runs;
            seabass::gui::FormatUsbTaskResult result;
            result.errorMessage = QStringLiteral("udisks said no");
            result.formatState = row.state;
            result.driveGone = row.gone;
            return result;
        });
        runs = 0;
        FormatUsbController controller;
        int wentAway = 0;
        QObject::connect(&controller, &FormatUsbController::chosenDriveWentAway, [&wentAway] { ++wentAway; });
        assert(waitUntil([&] { return !controller.disks().isEmpty(); }) && "the drive is listed");
        controller.chooseDrive(QStringLiteral("/dev/cutdisk"));
        controller.format(QStringLiteral("/dev/cutdisk"), QStringLiteral("fat32"), QStringLiteral("CUT"));
        assert(waitUntil([&] { return !controller.busy(); }));
        const QString said = controller.errorMessage();
        std::cout << "  format cut (state " << int(row.state) << ", gone " << row.gone << "): " << said.toStdString()
                  << "\n";
        const bool half = said.contains(QStringLiteral("half formatted"))
            && said.contains(QStringLiteral("format it again"))
            && said.contains(QStringLiteral("pick it"), Qt::CaseInsensitive);
        assert(half == started && "half formatted, and what to do next, only once the format had begun");
        assert(said.contains(QStringLiteral("disconnected")) == row.gone && "a pull named only when known");
        // Busy: the drive may or may not have been wiped, so the files are
        // what tells the person which; otherwise no promise about them.
        assert(said.contains(QStringLiteral("busy")) == busy && "busy named only when the system said so");
        assert(said.contains(QStringLiteral("If its files are still there, nothing was changed")) == busy
               && "only a busy drive points at its files");
        if (row.state == FormatState::Begun && !row.gone) {
            assert(said.contains(QStringLiteral("udisks said no")) && "the formatter's own words stay");
        }
        if (!started) {
            assert(said == QStringLiteral("udisks said no") && "a refusal keeps its own words");
        }
        assert((wentAway > 0) == started && "the pick is dropped once the format had begun or found it busy");
        // Formatting again at once, with the old path: refused once the format
        // had begun, and nothing runs by itself.
        controller.format(QStringLiteral("/dev/cutdisk"), QStringLiteral("fat32"), QStringLiteral("CUT"));
        if (started) {
            assert(!controller.busy() && controller.errorMessage().startsWith(QStringLiteral("Pick the drive again"))
                   && "the old device is not formatted again without a new pick");
        } else {
            assert(waitUntil([&] { return !controller.busy(); }));
        }
        assert(runs == (started ? 1 : 2));
    }
    // #630: swapped while the permission prompt was open. The format changed
    // nothing and says so; the page lists the drive that is there now, drops
    // the pick, and the message stays.
    {
        static std::atomic<bool> swapped{false};
        swapped = false;
        seabass::infrastructure::media::setStandInSticksForTesting([]() {
            DetectedStick disk;
            disk.devicePath = "/dev/cutdisk1";
            disk.wholeDiskPath = "/dev/cutdisk";
            disk.label = swapped ? "OTHER" : "CUT";
            disk.capacityBytes = 32ull << 30;
            disk.identity.label = disk.label;
            disk.identity.filesystemUuid = swapped ? "OTHER-0002" : "CUT-0001";
            disk.identity.capacityBytes = disk.capacityBytes;
            return std::vector<DetectedStick>{disk};
        });
        FormatUsbController::setFormatTaskForTesting([] {
            swapped = true;
            seabass::gui::FormatUsbTaskResult result;
            result.errorMessage = QStringLiteral("Nothing was formatted: not the one you chose");
            return result;
        });
        FormatUsbController controller;
        int wentAway = 0;
        QObject::connect(&controller, &FormatUsbController::chosenDriveWentAway, [&wentAway] { ++wentAway; });
        assert(waitUntil([&] { return !controller.disks().isEmpty(); }));
        controller.chooseDrive(QStringLiteral("/dev/cutdisk"));
        controller.format(QStringLiteral("/dev/cutdisk"), QStringLiteral("fat32"), QStringLiteral("CUT"));
        assert(waitUntil([&] { return wentAway > 0; }) && "the drives are listed again after the refusal");
        assert(controller.disks().first().toMap().value("label").toString() == QStringLiteral("OTHER"));
        assert(controller.errorMessage() == QStringLiteral("Nothing was formatted: not the one you chose"));
    }
    FormatUsbController::setFormatTaskForTesting({});
    seabass::infrastructure::media::setStandInSticksForTesting({});
    std::cout << "format page: a format cut once begun says half formatted, pick again OK\n";
}
// #637: the drive to be formatted does not answer. The page says so after the
// limit, with nothing touched; and a page that is closed
// meanwhile does not wait for the drive.
void checkFormatOfASilentDrive()
{
    using namespace seabass::infrastructure::media;
    setStandInSticksForTesting([] {
        DetectedStick disk;
        disk.devicePath = "/dev/seabass-no-such-disk1";
        disk.wholeDiskPath = "/dev/seabass-no-such-disk";
        disk.label = "SILENT";
        disk.capacityBytes = 32ull << 30;
        disk.identity.label = "SILENT";
        disk.identity.filesystemUuid = "SILENT-0001";
        disk.mounted = true;
        disk.mountPoint = "/seabass-no-such-place";
        return std::vector<DetectedStick>{disk};
    });
    static std::atomic<bool> silent{false};
    static std::atomic<int> hanging{0};
    setStandInDriveAskedForTesting([](const std::string &) {
        if (silent) {
            ++hanging;
            seabass::tests::holdUntil("the drive that does not answer", [] { return !silent.load(); });
            --hanging;
        }
    });
    for (const bool closed : {false, true}) {
        auto controller = std::make_unique<FormatUsbController>();
        assert(waitUntil([&] { return !controller->disks().isEmpty(); }) && "the drive is listed");
        controller->chooseDrive(QStringLiteral("/dev/seabass-no-such-disk"));
        seabass::application::driveAnswersWithinMs = closed ? seabass::tests::HangLimitMs : 1000;
        silent = true;
        controller->format(QStringLiteral("/dev/seabass-no-such-disk"), QStringLiteral("fat32"), QStringLiteral("NEW"));
        assert(controller->busy() && "the format started");
        assert(waitUntil([] { return hanging.load() > 0; }) && "the drive was asked");
        if (closed) {
            controller.reset();
        } else {
            assert(waitUntil([&] { return !controller->busy(); }));
            const QString said = controller->errorMessage();
            if (!said.contains(QStringLiteral("doesn't answer. Nothing was changed on it. Try again in a moment."))) {
                std::cerr << "format of a silent drive said: " << said.toStdString() << "\n";
                assert(false);
            }
        }
        assert(hanging.load() > 0 && "the page did not wait for the drive");
        silent = false;
        assert(waitUntil([] { return hanging.load() == 0; }));
    }
    seabass::application::driveAnswersWithinMs = 30000;
    setStandInDriveAskedForTesting({});
    setStandInSticksForTesting({});
    std::cout << "format page: a drive that does not answer is said, and closing does not wait OK\n";
}
// #637: one drive does not answer. The other is listed all the same, and the
// silent one marked; a drive that was picked before is not taken for pulled.
template <typename Controller>
void checkListWithASilentDrive(const char *page)
{
    using namespace seabass::infrastructure::media;
    static std::atomic<bool> silent{false};
    // Its own drives in each run: a late answer counts for a while.
    setStandInSticksForTesting([page] {
        std::vector<DetectedStick> disks;
        for (const std::string name : {"quick", "slow"}) {
            DetectedStick disk;
            disk.identity.hardwareSerial = std::string(page) + name;
            disk.devicePath = "/dev/" + name + "1";
            disk.wholeDiskPath = "/dev/" + name;
            disk.label = name;
            disk.capacityBytes = 32ull << 30;
            disk.identity.label = name;
            disk.identity.filesystemUuid = name + "-0001";
            disk.identity.capacityBytes = disk.capacityBytes;
            disk.mounted = true;
            disk.mountPoint = "/seabass-no-such-place-" + name;
            disks.push_back(disk);
        }
        return disks;
    });
    setStandInDriveAskedForTesting([](const std::string &mountPoint) {
        if (mountPoint.ends_with("slow")) {
            seabass::tests::holdUntil("the drive that does not answer", [] { return !silent.load(); });
        }
    });
    Controller controller;
    assert(waitUntil([&] { return controller.disks().size() == 2; }));
    int wentAway = 0;
    if constexpr (std::is_same_v<Controller, FormatUsbController>) {
        QObject::connect(&controller, &FormatUsbController::chosenDriveWentAway, [&wentAway] { ++wentAway; });
        controller.chooseDrive(QStringLiteral("/dev/slow"));
    }
    const auto silentShown = [&](int row) { return controller.disks().at(row).toMap().value("silent").toBool(); };
    assert(!silentShown(0) && !silentShown(1));
    driveListedWithinMs = 300;
    silent = true;
    controller.refresh();
    assert(waitUntil([&] { return silentShown(1); }) && "the drive that does not answer is marked");
    assert(controller.disks().size() == 2 && !silentShown(0));
    assert(controller.disks().at(1).toMap().value("label").toString() == QStringLiteral("slow"));
    // By itself, with no plug-in or pull.
    driveListedWithinMs = seabass::tests::HangLimitMs;
    silent = false;
    assert(waitUntil([&] { return !silentShown(1); }) && "and is as before once it answers");
    assert(wentAway == 0 && controller.errorMessage().isEmpty());
    driveListedWithinMs = 3000;
    setStandInDriveAskedForTesting({});
    setStandInSticksForTesting({});
    std::cout << page << ": one silent drive does not keep the others off the list OK\n";
}
}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    {
        const std::filesystem::path sandbox = seabass::testing::scratchRoot() / "drive_refresh_hung_test_home";
        std::error_code ec;
        std::filesystem::remove_all(sandbox, ec);
        seabass::testing::sandboxSeabassHome(sandbox / "home");
    }
    QCoreApplication app(argc, argv);
    check<RestoreStickBackupController>("restore page");
    check<FormatUsbController>("format page");
    checkThrow<RestoreStickBackupController>("restore page");
    checkThrow<FormatUsbController>("format page");
    checkKeepsOtherErrors();
    checkFormatRefusedDuringJob();
    checkFormatForgetsAnUnfinishedRestore();
    checkHalfFormatted();
    checkFormatOfASilentDrive();
    checkListWithASilentDrive<RestoreStickBackupController>("restore page");
    checkListWithASilentDrive<FormatUsbController>("format page");
    std::cout << "drive_refresh_hung_test: all passed\n";
    return 0;
}
