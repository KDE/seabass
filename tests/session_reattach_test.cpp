// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #181: a sync page remembers the edit session it connected its own
// signals on, so a second attach to the same session does not connect
// them twice. Remembered by address, a session freed (deleteLater) and a
// new one put at the same address read as "the same session": the new
// one was never connected, and the page heard nothing of it.
//
// Each case puts the new session at the old one's address on purpose
// (reused_address.hpp), asserts that it did, and then checks what the
// page hears from the new session:
//
//   sync     SyncController (Sync Cue Points): the rekordbox import mark
//            staged on the new session and discarded there takes the
//            page's "mark staged" back down (changesDiscarded reaches
//            SyncController's own handler).
//   export   RekordboxExportSyncController (Sync after Rekordbox
//            Export): a change another page stages on the new session
//            reaches the page as analysisOffNoteChanged (pendingChanged).
//
// Both also check the first session the same way, and that every signal
// arrives once: connected again, not twice.
//
// argv[1]: tests/fixtures/anonymized_library; argv[2]: the case.

#include <QCoreApplication>
#include <QEvent>
#include <QSignalSpy>

#include <cassert>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

#include "engine_change_fixture.hpp"
#include "gui/edit/changes/mark_rekordbox_imported_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/sync_controller.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "reused_address.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
namespace testing = seabass::testing;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::MarkRekordboxImportedChange;
using seabass::gui::RekordboxExportSyncController;
using seabass::gui::SyncController;

namespace
{

template<typename Controller>
void waitUntilIdle(Controller &controller)
{
    assert(seabass::tests::waitUntil([&] { return !controller.busy(); }));
}

// The page is left: its session is closed and freed (deleteLater, run
// here), and a new one is opened for the library at the freed one's
// address. Returns the new session.
LibraryEditSession *replaceAtSameAddress(const QString &libraryId, LibraryEditSession *old)
{
    auto *registry = EditSessionRegistry::instance();
    const void *address = old;
    testing::keepBlockOnce(old, sizeof(LibraryEditSession));
    registry->closeSession(libraryId);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    assert(!registry->hasSession(libraryId) && "the old session is closed");
    assert(testing::blockKept() && "the old session was freed, its block kept");
    LibraryEditSession *fresh = registry->sessionFor(libraryId);
    assert(fresh);
    assert(!testing::blockKept() && "the new session took the kept block");
    std::cout << "  old session " << address << ", new one " << static_cast<const void *>(fresh) << std::endl;
    assert(static_cast<const void *>(fresh) == address && "the new session is at the old one's address");
    return fresh;
}

std::unique_ptr<MarkRekordboxImportedChange> otherPagesChange(const testing::EngineChangeStick &stick)
{
    return std::make_unique<MarkRekordboxImportedChange>(stick.enginePath(), 2);
}

void syncCase(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "session_reattach_sync");
    auto *registry = EditSessionRegistry::instance();
    const QString libraryId = registry->libraryIdForPath(stick.pioneerPath());
    assert(!libraryId.isEmpty());

    SyncController controller;
    controller.analyze(stick.pioneerPath(), stick.enginePath());
    waitUntilIdle(controller);
    assert(controller.errorMessage().isEmpty());
    controller.setImportStateForTesting(true);

    // The page stages the mark on its session, and the session's discard
    // takes it back down, through SyncController's own connection.
    const auto markAndDiscard = [&](LibraryEditSession *session, const char *which) {
        controller.markRekordboxImported();
        assert(controller.errorMessage().isEmpty());
        assert(controller.importMarkStaged() && session->hasChange(MarkRekordboxImportedChange::idFor()));
        QSignalSpy told(&controller, &SyncController::importStateChanged);
        session->discard();
        std::cout << "  " << which << " session: discard told the page " << told.count() << " time(s)"
                  << std::endl;
        assert(!controller.importMarkStaged() && "the session's changesDiscarded reaches the page");
        assert(told.count() == 1 && "connected once, not twice");
    };

    LibraryEditSession *first = registry->sessionFor(libraryId);
    assert(first);
    markAndDiscard(first, "first");

    LibraryEditSession *second = replaceAtSameAddress(libraryId, first);
    // The page goes on: its session is gone, so the next stage attaches
    // the library's session, the new one.
    markAndDiscard(second, "new");
    std::cout << "session_reattach_test sync: a new session at the old one's address is connected again OK\n";
}

void exportCase(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "session_reattach_export");
    auto *registry = EditSessionRegistry::instance();
    const QString libraryId = registry->libraryIdForPath(stick.pioneerPath());
    assert(!libraryId.isEmpty());

    RekordboxExportSyncController controller;
    const auto analyze = [&] {
        controller.analyze(QStringLiteral("TEST"), stick.pioneerPath(), stick.enginePath());
        waitUntilIdle(controller);
        assert(controller.errorMessage().isEmpty());
    };
    // Another page stages a change on the session: the page counts what
    // the session holds, so it is told.
    const auto stageElsewhere = [&](LibraryEditSession *session, const char *which) {
        QSignalSpy told(&controller, &RekordboxExportSyncController::analysisOffNoteChanged);
        const bool staged = session->stage(otherPagesChange(stick));
        assert(staged);
        (void)staged;
        std::cout << "  " << which << " session: a change staged told the page " << told.count() << " time(s)"
                  << std::endl;
        assert(told.count() == 1 && "the session's pendingChanged reaches the page, once");
        session->discard();
    };

    analyze();
    LibraryEditSession *first = registry->sessionFor(libraryId);
    assert(first);
    stageElsewhere(first, "first");

    LibraryEditSession *second = replaceAtSameAddress(libraryId, first);
    // The page comes back and is handed the library's session, the new one.
    analyze();
    stageElsewhere(second, "new");
    std::cout << "session_reattach_test export: a new session at the old one's address is connected again OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 3) {
        std::cerr << "usage: session_reattach_test FIXTURE_DIR sync|export\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = seabass::pathFromUtf8(argv[1]);
    const std::string which = argv[2];
    const fs::path scratch = testing::scratchRoot() / ("session_reattach_" + which);
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    // Tests what a selection stages: the list opens ticked, and stageSelected()
    // stages it.
    seabass::gui::RekordboxExportSyncController::setStageByHandForTesting(true);

    if (which == "sync") {
        syncCase(fixture);
    } else if (which == "export") {
        exportCase(fixture);
    } else {
        std::cerr << "unknown case " << which << "\n";
        return 2;
    }
    return 0;
}
