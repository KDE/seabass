// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Create Libraries through its controller (#367), on a folder in scratch:
// the stick's lock taken and given back, another stick at the page's place
// refused, a stick another Seabass has refused, the libraries made and
// announced, a page gone while it writes.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>

#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/libraries_creator_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::DirectWriteHold;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibrariesCreatorController;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << "\n";
    failures += ok ? 0 : 1;
}

void setStick(const char *id)
{
    const QString strongId = QString::fromLatin1(id);
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [strongId](const QString &) { return EditSessionRegistry::ProbedIdentity{strongId, true}; });
}

bool waitUntil(const std::function<bool()> &done)
{
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < seabass::tests::HangLimitMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

bool lockIsFree(const QString &id)
{
    DirectWriteHold after;
    const bool free = !after.acquire({id}, QStringLiteral("T")).has_value();
    after.releaseNothingWritten();
    return free;
}

}  // namespace

int main(int argc, char **argv)
{
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    seabass::tests::assumeNothingElseRunning();
    const fs::path scratch = seabass::testing::scratchRoot() / "libraries_creator_controller_test";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path stick = scratch / "STICK";
    const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
    const fs::path oneLibrary = stick / "PIONEER" / "rekordbox" / "exportLibrary.db";
    const fs::path engine = stick / "Engine Library" / "Database2" / "m.db";
    fs::create_directories(stick);
    seabass::testing::everyScratchFolderIsAStick();
    const QString root = seabass::gui::pathToQString(stick);
    const QString id = EditSessionRegistry::instance()->libraryIdForPath(root);
    check(!id.isEmpty(), "a stick without a library has an id to lock");

    int announced = 0;
    QObject listening;
    QObject::connect(&seabass::gui::StickEvents::instance(), &seabass::gui::StickEvents::stickContentsChanged,
                     &listening, [&announced] { ++announced; });

    LibrariesCreatorController controller;
    QSignalSpy finished(&controller, &LibrariesCreatorController::writeFinished);
    QSignalSpy busy(&controller, &LibrariesCreatorController::busyChanged);

    setStick("one");
    controller.readStick(root);
    setStick("two");
    controller.create(root, true, true, true, 2, QStringLiteral("T"));
    check(!controller.busy() && busy.isEmpty() && fs::is_empty(stick), "another stick there: refused, nothing written");
    check(controller.errorMessage().contains(QStringLiteral("not the one this page read")),
          "said on the page: \"" + controller.errorMessage().toStdString() + "\"");
    check(lockIsFree(id), "the stick's lock is left free");

    setStick("one");
    {
        DirectWriteHold other;
        check(!other.acquire({id}, QStringLiteral("T")).has_value(), "something else writes to the stick");
        controller.create(root, true, true, true, 2, QStringLiteral("T"));
        check(!controller.busy() && fs::is_empty(stick), "meanwhile nothing is created");
        other.releaseNothingWritten();
    }

    controller.create(root, true, true, true, 2, QStringLiteral("T"));
    check(controller.busy() && !lockIsFree(id), "the stick is locked while it is written");
    check(waitUntil([&] { return !controller.busy(); }), "the create ends");
    check(controller.errorMessage().isEmpty(), "without an error: \"" + controller.errorMessage().toStdString() + "\"");
    check(fs::exists(pdb) && fs::exists(oneLibrary) && fs::exists(engine), "all three are there");
    check(finished.size() == 1 && announced == 1, "told once, to the page and to the app");
    const QVariantMap said = finished.isEmpty() ? QVariantMap() : finished.front().at(0).toMap();
    check(said.value("written").toInt() == 3 && said.value("total").toInt() == 3 && said.value("detail").toString().isEmpty(),
          "three of three, and nothing to add");
    check(lockIsFree(id), "the lock is given back");

    controller.create(root, true, true, true, 2, QStringLiteral("T"));
    check(waitUntil([&] { return !controller.busy(); }) && !controller.errorMessage().isEmpty(),
          "a stick with libraries: refused, \"" + controller.errorMessage().toStdString() + "\"");
    check(announced == 1, "nothing changed, nothing announced");
    check(lockIsFree(id), "the lock is given back after a refusal");

    // The page goes while it writes: it runs to its end.
    fs::remove_all(stick / "PIONEER");
    fs::remove_all(stick / "Engine Library");
    auto gone = std::make_unique<LibrariesCreatorController>();
    gone->create(root, false, false, true, 1, QStringLiteral("T"));
    check(gone->busy(), "a second one writes");
    gone.reset();
    check(!lockIsFree(id), "its page gone, the stick stays locked");
    check(waitUntil([&] { return announced == 2; }), "it ends and is announced");
    check(waitUntil([&] { return lockIsFree(id); }), "and gives the lock back");
    check(fs::exists(engine) && !fs::exists(stick / "PIONEER"), "only the Engine library was asked for");

    EditSessionRegistry::setStickIdentityProbeForTesting({});
    fs::remove_all(scratch);
    std::cout << "libraries_creator_controller_test: "
              << (failures > 0 ? std::to_string(failures) + " FAILED" : std::string("all passed")) << "\n";
    return failures > 0 ? 1 : 0;
}
