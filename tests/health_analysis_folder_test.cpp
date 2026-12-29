// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health on analysis files in another folder than the track's path
// gives (#551): the fixture's tracks are listed, those rekordbox wrote are
// not ticked, ticking stages one change for exactly the ticked tracks, and
// after a save only the others are left.

#include "engine_change_fixture.hpp"
#include "gui/edit/changes/fix_analysis_folder_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_consistency_controller.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"

#include <QGuiApplication>
#include <QSignalSpy>
#include <QTest>

#include <cstdlib>
#include <iostream>
#include <string>

using seabass::gui::FixAnalysisFolderChange;
using seabass::gui::LibraryConsistencyController;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failed += ok ? 0 : 1;
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const auto stick = seabass::testing::makeEngineChangeStick(seabass::pathFromUtf8(argv[1]), "health_analysis_folder");

    LibraryConsistencyController health;
    const auto scan = [&] {
        health.scan(stick.pioneerPath(), {}, {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the scan ends");
        QCoreApplication::processEvents();
        require(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());
    };

    scan();
    check(health.analysisFoldersChecked() && health.analysisFolderError().isEmpty(),
          "checked: " + health.analysisFolderError().toStdString());
    const auto rows = health.analysisFolders();
    require(rows.size() > 1, "the fixture has tracks with analysis elsewhere: " + std::to_string(rows.size()));
    bool allUnticked = true;
    for (const QVariant &row : rows) {
        const QVariantMap map = row.toMap();
        allUnticked = allUnticked && !map.value(QStringLiteral("ticked")).toBool()
            && (!map.value(QStringLiteral("rekordbox")).toBool() || map.value(QStringLiteral("rekordboxOwn")).toBool());
    }
    check(allUnticked && health.analysisFolderTickedCount() == 0 && health.analysisFolderStagedCount() == 0,
          "rekordbox put them there, so none is ticked");

    auto *registry = seabass::gui::EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(stick.pioneerPath()), QStringLiteral("STICK"),
                                          stick.pioneerPath(), stick.enginePath());
    require(session != nullptr, "the stick's edit session");
    const QString changeId = FixAnalysisFolderChange(stick.pioneerPath(), {}).id();

    const QString key = rows.front().toMap().value(QStringLiteral("key")).toString();
    health.setAnalysisFolderTicked(key, true);
    check(health.analysisFolderTickedCount() == 1 && health.analysisFolderStagedCount() == 1 && session->hasChange(changeId)
              && session->pendingCount() == 1,
          "one tick stages one change: " + health.errorMessage().toStdString());
    const QString second = rows.at(1).toMap().value(QStringLiteral("key")).toString();
    health.setAnalysisFolderTicked(second, true);
    check(health.analysisFolderStagedCount() == 2 && session->pendingCount() == 1, "a second tick joins that change");
    health.setAnalysisFolderTicked(second, false);
    health.setAnalysisFolderTicked(key, false);
    check(health.analysisFolderTickedCount() == 0 && health.analysisFolderStagedCount() == 0 && !session->hasChange(changeId),
          "unticked, nothing is left to save");

    health.setAnalysisFolderTicked(key, true);
    QSignalSpy saved(session, &seabass::gui::LibraryEditSession::saveFinished);
    session->save();
    require(QTest::qWaitFor([&] { return !saved.isEmpty(); }, seabass::tests::HangLimitMs), "the save ends");
    require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the check runs again");
    QCoreApplication::processEvents();
    bool stillListed = false;
    for (const QVariant &row : health.analysisFolders()) {
        stillListed = stillListed || row.toMap().value(QStringLiteral("key")).toString() == key;
    }
    check(!stillListed && health.analysisFolderCount() == rows.size() - 1 && health.analysisFolderStagedCount() == 0,
          "after the save only the others are listed: " + std::to_string(health.analysisFolderCount()) + " of "
              + std::to_string(rows.size()) + " " + health.errorMessage().toStdString());

    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
