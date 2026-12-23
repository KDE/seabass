// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// StickPerformanceController's two ways into the write probe, the write
// test and "Measure With Throwaway Files", on a scratch folder as the
// stick (#231): each holds the stick exclusive while it runs, and each is
// refused, writing nothing, while another task has it, another Seabass
// has it, its lock cannot be made, or another stick is at its place. Each
// refusal is said once: by the window's dialog, the lock dialog, or the
// page. No wait decides anything here: a run ends, and lets go, only from
// the event loop.

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QMetaObject>
#include <QSignalSpy>
#include <QStringList>
#include <QThread>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/pulled_task_rerun.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "gui/stick_performance_controller.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/local/stick_performance_history.hpp"
#include "infrastructure/local/stick_write_speed_history.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::DirectWriteHold;
using seabass::gui::EditSessionRegistry;
using seabass::gui::StickPerformanceController;
using seabass::infrastructure::local::FileLibraryEditLockStore;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << "\n";
    failures += ok ? 0 : 1;
}

bool waitUntil(const std::function<bool()> &done, int ms = seabass::tests::HangLimitMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!done() && timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    return done();
}

// Lets events run for `ms`, for checking that something does NOT happen.
void processFor(int ms)
{
    QElapsedTimer timer;
    timer.start();
    waitUntil([&]() { return timer.elapsed() >= ms; }, ms + 1000);
}

void writeTestHoldsTheStick(const fs::path &stick, bool scratchFiles)
{
    const std::string way = scratchFiles ? "throwaway files: " : "write test: ";
    const QString root = seabass::gui::pathToQString(stick);
    auto *registry = EditSessionRegistry::instance();
    const QString id = registry->libraryIdForPath(root);
    check(!id.isEmpty(), way + "the scratch stick has a library id");
    EditSessionRegistry other(std::make_unique<FileLibraryEditLockStore>(FileLibraryEditLockStore::defaultDirectory()));
    QSignalSpy dialogs(registry, &EditSessionRegistry::directWriteRefused);

    StickPerformanceController controller;
    QSignalSpy locked(&controller, &StickPerformanceController::lockRefused);
    // The page reads the stick first: there is nothing on it.
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("one"), true}; });
    controller.measure(QStringLiteral("T"), {}, {}, root);
    check(waitUntil([&]() { return !controller.anyBusy(); }) && controller.needsScratchFiles(), way + "read, and empty");

    const auto start = [&]() {
        if (scratchFiles) {
            controller.measureWithScratchFiles(QStringLiteral("T"), root);
        } else {
            controller.measureWrites({}, {}, root);
        }
    };
    const auto refused = [&](const std::string &why, int inDialog, int inLockDialog, const QString &onPage) {
        start();
        const QString said = scratchFiles ? controller.errorMessage() : controller.writeErrorMessage();
        check(!controller.anyBusy() && fs::is_empty(stick), way + why + ": refused, nothing written");
        check(dialogs.count() == inDialog && locked.count() == inLockDialog
                  && (onPage.isEmpty() ? said.isEmpty() : said.contains(onPage)),
              way + why + ": said once, page: \"" + said.toStdString() + "\"");
    };

    for (const auto kind : {DirectWriteHold::Kind::Exclusive, DirectWriteHold::Kind::Shared}) {
        const bool reads = kind == DirectWriteHold::Kind::Shared;
        DirectWriteHold task;
        check(!task.acquire({id}, QStringLiteral("T"), {}, {}, {}, kind).has_value(), way + "another task has the stick");
        refused(reads ? "a recording being kept" : "a restore", 1, 0, {});
        const QString sentence = dialogs.isEmpty() ? QString() : dialogs.first().at(1).toString();
        check(sentence.contains(reads ? QStringLiteral("is being saved as FLAC") : QStringLiteral("writing to")),
              way + "the dialog: " + sentence.toStdString());
        dialogs.clear();
    }

    const fs::path locks = FileLibraryEditLockStore::defaultDirectory();
    fs::remove_all(locks);
    std::ofstream(locks) << "in the way";
    refused("no lock can be made", 0, 0, QStringLiteral("could not be made"));
    fs::remove(locks);

    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("two"), true}; });
    refused("another stick there", 0, 0, QStringLiteral("not the one this page read"));
    EditSessionRegistry::setStickIdentityProbeForTesting({});

    check(other.tryEnterDirectWrite(id, QStringLiteral("T")), way + "another Seabass has the stick");
    refused("another Seabass", 0, 1, {});
    check(!locked.isEmpty() && locked.first().at(1).toString() == id, way + "for this library");

    // Remove Lock, as the page does it: the refused test runs.
    registry->removeLock(id);
    controller.retryLockedAction();
    check(scratchFiles ? controller.busy() : controller.writeBusy(), way + "runs after Remove Lock");
    check(registry->writesRunning() == 1 && other.isLockedByOther(id), way + "holding the stick, as a write");
    for (const auto kind : {DirectWriteHold::Kind::Exclusive, DirectWriteHold::Kind::Shared}) {
        DirectWriteHold task;
        check(task.acquire({id}, QStringLiteral("T"), {}, {}, {}, kind).has_value(),
              way + (kind == DirectWriteHold::Kind::Shared ? "no recording is kept beside it" : "no format beside it"));
    }
    check(waitUntil([&]() { return !controller.anyBusy(); }), way + "it ends");
    check(controller.errorMessage().isEmpty() && controller.writeErrorMessage().isEmpty()
              && !controller.writeMeasurement().isEmpty(),
          way + "measured: " + (controller.errorMessage() + controller.writeErrorMessage()).toStdString());
    check(!registry->hasDirectHold(id) && registry->writesRunning() == 0 && fs::is_empty(stick),
          way + "the stick is let go, and clean");
    other.leaveDirectWrite(id);
}


// The write test stopped by a pulled stick runs again by itself once that
// very stick is back, with a toast; another stick, or a stop asked for,
// runs nothing (#232).
void pulledWriteTestRunsAgain(const fs::path &stick)
{
    const QString root = seabass::gui::pathToQString(stick);
    auto *registry = EditSessionRegistry::instance();
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("one"), true}; });
    QStringList toasts;
    QObject listening;  // the connection ends with this function
    QObject::connect(registry, &EditSessionRegistry::taskRunsAgain, &listening,
                     [&toasts](const QString &message) { toasts << message; });
    // The pull announced while the test runs, or (as it usually goes: the
    // stick list hears of it after a debounce) only after it ended.
    struct Way {
        QString back;
        bool late;
    };
    for (const Way way : {Way{QStringLiteral("two"), false}, Way{QStringLiteral("one"), false},
                          Way{QStringLiteral("one"), true}}) {
        const QString back = way.back;
        const bool late = way.late;
        const std::string what =
            "pulled write test, " + back.toStdString() + " back" + (late ? ", the pull heard late" : "") + ": ";
        toasts.clear();
        std::atomic<int> runs = 0;
        StickPerformanceController::setWriteTaskForTesting(
            [root, &runs, late](const std::string &, seabass::application::CancellationToken) {
                seabass::gui::StickWriteResult result;
                if (++runs == 1) {
                    if (!late) {
                        QMetaObject::invokeMethod(
                            qApp, [root] { seabass::gui::StickEvents::instance().announceStickGone(root); },
                            Qt::QueuedConnection);
                    }
                    result.errorMessage = QStringLiteral("The stick went away.");
                } else {
                    result.measurement.insert(QStringLiteral("streamingWriteBytesPerSecond"), 1.0);
                }
                return result;
            });
        StickPerformanceController controller;
        controller.writeRerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        controller.measureWrites({}, {}, root);
        check(waitUntil([&]() { return !controller.anyBusy(); }) && runs == 1
                  && !controller.writeErrorMessage().isEmpty(),
              what + "the first run failed");
        if (late) {
            check(!controller.writeRerunForTesting().waiting(), what + "nothing waits before the pull is heard");
            seabass::gui::StickEvents::instance().announceStickGone(root);
        }
        check(controller.writeRerunForTesting().waiting(), what + "it waits for the stick");
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), back);
        waitUntil([&]() { return runs >= 2 && !controller.anyBusy(); },
                  back == QStringLiteral("one") ? seabass::tests::HangLimitMs : 3000);
        if (back == QStringLiteral("one")) {
            check(runs == 2 && controller.writeErrorMessage().isEmpty() && !controller.writeMeasurement().isEmpty(),
                  what + "it ran again and measured");
            check(toasts.size() == 1 && toasts.front().contains(QStringLiteral("The write test"))
                      && toasts.front().contains(QStringLiteral("runs again")),
                  what + "a toast says so");
            check(!registry->hasDirectHold(registry->libraryIdForPath(root)), what + "the stick is let go");
        } else {
            check(runs == 1 && toasts.isEmpty() && controller.writeRerunForTesting().waiting(),
                  what + "nothing runs, it still waits for its own");
        }
    }

    // A pull heard only after the settle window did not stop this run.
    {
        StickPerformanceController::setWriteTaskForTesting(
            [](const std::string &, seabass::application::CancellationToken) {
                seabass::gui::StickWriteResult result;
                result.errorMessage = QStringLiteral("Something else went wrong.");
                return result;
            });
        StickPerformanceController controller;
        controller.writeRerunForTesting().setSettleMsForTesting(100);
        controller.measureWrites({}, {}, root);
        check(waitUntil([&]() { return !controller.anyBusy(); }), "pulled write test, pull heard much later: it ended");
        QElapsedTimer pause;
        pause.start();
        waitUntil([&]() { return pause.elapsed() > 400; }, 1000);
        seabass::gui::StickEvents::instance().announceStickGone(root);
        check(!controller.writeRerunForTesting().waiting(), "pulled write test, pull heard much later: nothing waits");
    }

    // A run again pulled in its turn waits for nothing: once per run the
    // user started.
    {
        std::atomic<int> pulledRuns = 0;
        StickPerformanceController::setWriteTaskForTesting(
            [root, &pulledRuns](const std::string &, seabass::application::CancellationToken) {
                ++pulledRuns;
                QMetaObject::invokeMethod(
                    qApp, [root] { seabass::gui::StickEvents::instance().announceStickGone(root); },
                    Qt::QueuedConnection);
                seabass::gui::StickWriteResult result;
                result.errorMessage = QStringLiteral("The stick went away.");
                return result;
            });
        StickPerformanceController controller;
        controller.writeRerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        controller.measureWrites({}, {}, root);
        waitUntil([&]() { return !controller.anyBusy() && controller.writeRerunForTesting().waiting(); });
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), QStringLiteral("one"));
        waitUntil([&]() { return pulledRuns >= 2 && !controller.anyBusy(); });
        processFor(100);
        check(pulledRuns == 2 && !controller.writeRerunForTesting().waiting(),
              "pulled write test, the run again pulled too: nothing waits any more");
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), QStringLiteral("one"));
        processFor(300);
        check(pulledRuns == 2, "pulled write test, the run again pulled too: it does not run a third time");
    }

    // A stick not back within the wait limit starts nothing when it comes.
    {
        std::atomic<int> limitRuns = 0;
        StickPerformanceController::setWriteTaskForTesting(
            [root, &limitRuns](const std::string &, seabass::application::CancellationToken) {
                ++limitRuns;
                QMetaObject::invokeMethod(
                    qApp, [root] { seabass::gui::StickEvents::instance().announceStickGone(root); },
                    Qt::QueuedConnection);
                seabass::gui::StickWriteResult result;
                result.errorMessage = QStringLiteral("The stick went away.");
                return result;
            });
        StickPerformanceController controller;
        controller.writeRerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        controller.writeRerunForTesting().setWaitLimitMsForTesting(100);
        controller.measureWrites({}, {}, root);
        check(waitUntil([&]() { return !controller.anyBusy() && controller.writeRerunForTesting().waiting(); }),
              "pulled write test, back too late: it waits at first");
        processFor(400);
        check(!controller.writeRerunForTesting().waiting(), "pulled write test, back too late: the wait ran out");
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), QStringLiteral("one"));
        processFor(300);
        check(limitRuns == 1, "pulled write test, back too late: nothing runs again");
    }

    // The same stick back, but its check finds problems: nothing runs
    // again, and the write test's own error line says what was found.
    {
        std::atomic<int> problemRuns = 0;
        StickPerformanceController::setWriteTaskForTesting(
            [root, &problemRuns](const std::string &, seabass::application::CancellationToken) {
                ++problemRuns;
                QMetaObject::invokeMethod(
                    qApp, [root] { seabass::gui::StickEvents::instance().announceStickGone(root); },
                    Qt::QueuedConnection);
                seabass::gui::StickWriteResult result;
                result.errorMessage = QStringLiteral("The stick went away.");
                return result;
            });
        StickPerformanceController controller;
        controller.writeRerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{"the Engine database is damaged."}; });
        controller.measureWrites({}, {}, root);
        check(waitUntil([&]() { return !controller.anyBusy() && controller.writeRerunForTesting().waiting(); }),
              "pulled write test, back with problems: it waits at first");
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), QStringLiteral("one"));
        check(waitUntil([&]() { return controller.writeErrorMessage().contains(QStringLiteral("Check and Repair")); }),
              "pulled write test, back with problems: the error line says so: "
                  + controller.writeErrorMessage().toStdString());
        check(controller.writeErrorMessage().contains(QStringLiteral("the Engine database is damaged. Run")),
              "pulled write test, back with problems: and names the finding, with one full stop");
        check(problemRuns == 1 && !controller.writeRerunForTesting().waiting(),
              "pulled write test, back with problems: nothing runs again, nothing waits");
    }

    // A failure that does not fit a stick that went (lateCounts false):
    // a pull heard just after it does not arm.
    {
        seabass::gui::PulledTaskRerun rerun;
        rerun.begin(QStringLiteral("A task"), {{root, {}, {}}});
        rerun.end(true, false);
        seabass::gui::StickEvents::instance().announceStickGone(root);
        check(!rerun.waiting(), "pulled task refused for another reason, pull heard late: nothing waits");
    }

    // Stopped by the user while the stick went: it stays stopped.
    std::atomic<int> runs = 0;
    StickPerformanceController::setWriteTaskForTesting(
        [root, &runs](const std::string &, seabass::application::CancellationToken) {
            ++runs;
            QMetaObject::invokeMethod(
                qApp, [root] { seabass::gui::StickEvents::instance().announceStickGone(root); }, Qt::QueuedConnection);
            seabass::gui::StickWriteResult result;
            result.cancelled = true;
            return result;
        });
    StickPerformanceController controller;
    controller.measureWrites({}, {}, root);
    check(waitUntil([&]() { return !controller.anyBusy(); }) && !controller.writeRerunForTesting().waiting(),
          "pulled write test, stopped by the user: nothing waits to run again");
    StickPerformanceController::setWriteTaskForTesting({});
    EditSessionRegistry::setStickIdentityProbeForTesting({});
}
}  // namespace

// #352: the graph's series for the stick last measured, from the two histories: this port's lines, all ports'
// lines, the badge's sentence only while it holds, and nothing until a stick has been measured.
void speedSeriesTest()
{
    using seabass::infrastructure::local::StickPerformanceHistory;
    using seabass::infrastructure::local::StickPerformanceRecord;
    using seabass::infrastructure::local::StickWriteSpeedHistory;
    using seabass::domain::WriteSpeedSample;
    const std::string id = "SERIES-STICK";
    StickPerformanceHistory reads;
    for (int i = 0; i < 4; ++i) {
        StickPerformanceRecord r;
        r.measuredAtUtc = "2026-11-0" + std::to_string(i + 1) + "T10:00:00Z";
        r.stickIdentifier = id;
        r.stickLabel = "SERIES";
        r.score = 70;
        r.streamingBytesPerSecond = (60 + i) * 1.0e6;
        r.usbSpeedMbps = 5000.0;
        r.port = i < 3 ? "2-1" : "3-2";
        reads.append(r);
    }
    std::vector<WriteSpeedSample> writes;
    for (int i = 0; i < 4; ++i) {
        writes.push_back({"2026-11-0" + std::to_string(i + 1) + "T11:00:00Z", "2-1", 5000.0, WriteSpeedSample::kWrite, 100.0e6});
    }
    for (int i = 4; i < 14; ++i) {
        writes.push_back({"2026-11-" + std::string(i < 9 ? "0" : "") + std::to_string(i + 1) + "T11:00:00Z", "2-1", 5000.0,
                          WriteSpeedSample::kWrite, 40.0e6});
    }
    writes.push_back({"2026-11-03T11:00:00Z", "2-1", 5000.0, WriteSpeedSample::kBaseline, 100.0e6});
    StickWriteSpeedHistory().append(id, writes);

    StickPerformanceController controller;
    QSignalSpy changed(&controller, &StickPerformanceController::speedSeriesChanged);
    controller.showSpeeds("this");
    QCoreApplication::processEvents();
    check(changed.count() == 0 && controller.speedSeries().isEmpty(), "nothing is asked of a stick that was not measured");

    controller.setMeasuredStickForTesting(
        {{"stickIdentifier", QString::fromStdString(id)}, {"usbPort", "2-1"}, {"usbSpeedMbps", 5000.0}});

    controller.showSpeeds("this");
    check(waitUntil([&] { return changed.count() >= 1; }), "the graph for this port arrives");
    QVariantMap series = controller.speedSeries();
    check(series.value("scope").toString() == "this" && series.value("scopePort").toString() == "2-1", "this port is 2-1");
    int readLines = 0, writeLines = 0, points = 0;
    for (const QVariant &line : series.value("lines").toList()) {
        const QVariantMap l = line.toMap();
        (l.value("write").toBool() ? writeLines : readLines)++;
        points += l.value("points").toList().size();
        check(l.value("port").toString() == "2-1", "only this port's lines");
    }
    check(readLines == 1 && writeLines == 1 && points == 3 + 14, "its three reads and fourteen saves");
    check(series.value("usualWriteMbps").toDouble() == 100.0 && series.value("bandBelowMbps").toDouble() == 50.0, "usual 100, band below 50");
    check(series.value("slowSinceUtc").toString() == "2026-11-10T11:00:00Z", "slowed down at the sixth slow save: " + series.value("slowSinceUtc").toString().toStdString());
    check(series.value("sentence").toString().contains("usually 100 MB/s in this port") && series.value("sentence").toString().contains("40 MB/s"),
          "the sentence says the same in words: " + series.value("sentence").toString().toStdString());
    check(series.value("portChoiceAvailable").toBool() && series.value("ports").toStringList() == QStringList({"2-1", "3-2"}), "both ports to choose from");

    // A blank stick measured next: its own (unknown) port, not the last stick's.
    seabass::gui::StickPerformanceResult blank;
    blank.filesystemInfo = {{"stickIdentifier", "BLANK-STICK"}, {"usbPort", ""}, {"usbSpeedMbps", 480.0}};
    blank.needsScratchFiles = true;
    controller.applyResultForTesting(std::move(blank));
    controller.showSpeeds("this");
    check(waitUntil([&] { return changed.count() >= 2; }), "the blank stick's graph arrives");
    check(controller.speedSeries().value("currentPort").toString().isEmpty(), "it is of the blank stick's port, not the last one's");
    controller.setMeasuredStickForTesting(
        {{"stickIdentifier", QString::fromStdString(id)}, {"usbPort", "2-1"}, {"usbSpeedMbps", 5000.0}});

    controller.showSpeeds("all");
    check(waitUntil([&] { return changed.count() >= 3; }), "all ports arrives");
    series = controller.speedSeries();
    check(series.value("scope").toString() == "all" && series.value("slowSinceUtc").toString().isEmpty()
              && series.value("usualWriteMbps").toDouble() < 0.0,
          "all ports: no usual line, no mark");
    check(series.value("lines").toList().size() == 3, "all ports: reads in two ports, writes in one");
}

int main(int argc, char **argv)
{
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    seabass::tests::assumeNothingElseRunning();
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_stick_performance_controller_test";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    for (const bool scratchFiles : {false, true}) {
        const fs::path stick = scratch / (scratchFiles ? "BLANK" : "STICK");
        fs::create_directories(stick);
        writeTestHoldsTheStick(stick, scratchFiles);
    }
    pulledWriteTestRunsAgain(scratch / "STICK");
    speedSeriesTest();
    fs::remove_all(scratch);
    std::cout << "stick_performance_controller_test: "
              << (failures > 0 ? std::to_string(failures) + " FAILED" : std::string("all passed")) << "\n";
    return failures > 0 ? 1 : 0;
}
