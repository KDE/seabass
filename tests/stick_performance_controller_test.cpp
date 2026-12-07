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
#include <QSignalSpy>
#include <QThread>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>

#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_performance_controller.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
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

bool waitUntil(const std::function<bool()> &done, int ms = 120000)
{
    QElapsedTimer timer;
    timer.start();
    while (!done() && timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
    return done();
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

}  // namespace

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
    fs::remove_all(scratch);
    std::cout << "stick_performance_controller_test: "
              << (failures > 0 ? std::to_string(failures) + " FAILED" : std::string("all passed")) << "\n";
    return failures > 0 ? 1 : 0;
}
