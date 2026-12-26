// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #427: Clean Up on an Engine library with one song twice, one row of which
// names no file. Its empty path is the shortest, so it was kept as the one
// the other goes into. Now the group is held back and said, and picking the
// two rows by hand is refused. With both paths there the group is offered.

#include <QCoreApplication>
#include <QTest>

#include <sqlite3.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "gui/cleanup_controller.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using seabass::gui::CleanupController;
using seabass::gui::pathToQString;
namespace fs = std::filesystem;

namespace
{

[[noreturn]] void fail(const std::string &why)
{
    std::cerr << "FAIL: " << why << "\n";
    std::exit(1);
}

void waitIdle(CleanupController &controller)
{
    if (!QTest::qWaitFor([&] { return !controller.busy(); }, 30000)) {
        fail("the scan never finished");
    }
    if (!controller.errorMessage().isEmpty()) {
        fail("scan: " + controller.errorMessage().toStdString());
    }
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        fail("usage: cleanup_row_without_path_test <duplicate_engine_library>");
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "cleanup_row_without_path_test";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    std::vector<QString> ids;
    for (const bool pathGone : {false, true}) {
        const std::string which = pathGone ? "path gone: " : "both paths: ";
        const fs::path engine = scratch / (pathGone ? "GONE" : "WHOLE") / "Engine Library";
        fs::create_directories(engine / "Database2");
        const fs::path db = engine / "Database2" / "m.db";
        fs::copy_file(fs::path(argv[1]) / "Database2" / "m.db", db);
        if (pathGone) {
            sqlite3 *raw = nullptr;
            const std::string sql = "UPDATE Track SET path = '' WHERE id = " + ids[1].toStdString() + ";";
            if (sqlite3_open(seabass::pathToUtf8(db).c_str(), &raw) != SQLITE_OK
                || sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK || sqlite3_changes(raw) != 1) {
                fail("could not empty the row's path");
            }
            sqlite3_close(raw);
        }

        CleanupController controller;
        controller.scan(QStringLiteral("engine"), pathToQString(engine));
        waitIdle(controller);
        const auto &plans = controller.plansModel()->plans();
        const QString note = controller.audioComparisonNote();
        if (!pathGone) {
            if (plans.size() != 1 || plans.front().group.tracks.size() != 2 || note.contains("could not be read")) {
                fail(which + "expected the one group and no note, got " + std::to_string(plans.size()) + ", "
                     + note.toStdString());
            }
            for (const auto &track : plans.front().group.tracks) {
                ids.push_back(QString::fromStdString(track.sourceId));
            }
            std::cout << "case (both paths there: the group is offered) OK\n";
            continue;
        }
        if (!plans.empty()) {
            fail(which + "the group is offered, keeping row " + plans.front().survivor.sourceId + " at \""
                 + plans.front().survivor.filePath + "\"");
        }
        // A build without a decoder says so in front of it.
        if (!note.endsWith(QStringLiteral("The file path of \"Duplicate Song\" by Test Artist in the Engine DJ library on this "
                                   "stick could not be read, so its group of copies is not offered. Remove that track "
                                   "and add it again in Engine DJ Desktop, then scan again."))) {
            fail(which + "the held back group is not said: " + note.toStdString());
        }
        std::cout << "case (a row without a path: the group is held back and said) OK\n";

        CleanupController byHand;
        byHand.planManualMerge(QStringLiteral("engine"), pathToQString(engine), ids[0], ids[1]);
        if (!QTest::qWaitFor([&] { return !byHand.busy(); }, 30000) || !byHand.plansModel()->plans().empty()
            || !byHand.errorMessage().contains("could not be read from the library")) {
            fail(which + "picked by hand, it is not refused: " + byHand.errorMessage().toStdString());
        }
        std::cout << "case (a row without a path, picked by hand: refused) OK\n";
    }
    fs::remove_all(scratch);
    std::cout << "all cases passed\n";
    return 0;
}
