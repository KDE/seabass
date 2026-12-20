// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Create Engine Library writes only to the stick its page read (#383): a
// different stick put in at the same place between the page's read and
// Create is refused, on the page, with nothing written and the stick's
// lock left free. A scratch folder stands in for the stick; the stick's
// identity is the registry's test probe.

#include <QCoreApplication>
#include <QSignalSpy>

#include <filesystem>
#include <iostream>
#include <string>

#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/engine_library_creator_controller.hpp"
#include "gui/qt_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::DirectWriteHold;
using seabass::gui::EditSessionRegistry;
using seabass::gui::EngineLibraryCreatorController;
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

} // namespace

int main(int argc, char **argv)
{
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    seabass::tests::assumeNothingElseRunning();
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_engine_library_creator_controller_test";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path stick = scratch / "STICK";
    fs::create_directories(stick / "PIONEER");
    const QString rekordbox = seabass::gui::pathToQString(stick / "PIONEER");
    const QString id = EditSessionRegistry::instance()->libraryIdForPath(rekordbox);
    check(!id.isEmpty(), "the scratch stick has a library id");

    EngineLibraryCreatorController controller;
    QSignalSpy locked(&controller, &EngineLibraryCreatorController::lockRefused);
    QSignalSpy dialogs(EditSessionRegistry::instance(), &EditSessionRegistry::directWriteRefused);
    setStick("one");
    controller.readStick(rekordbox);
    setStick("two");
    controller.create(rekordbox, 2, QStringLiteral("T"));
    check(!controller.busy() && !fs::exists(stick / "Engine Library"), "another stick there: refused, nothing written");
    check(controller.errorMessage().contains(QStringLiteral("not the one this page read")) && locked.isEmpty()
              && dialogs.isEmpty(),
          "said once, on the page: \"" + controller.errorMessage().toStdString() + "\"");
    DirectWriteHold after;
    check(!after.acquire({id}, QStringLiteral("T")).has_value(), "the stick's lock is left free");
    after.release();
    EditSessionRegistry::setStickIdentityProbeForTesting({});

    fs::remove_all(scratch);
    std::cout << "engine_library_creator_controller_test: "
              << (failures > 0 ? std::to_string(failures) + " FAILED" : std::string("all passed")) << "\n";
    return failures > 0 ? 1 : 0;
}
