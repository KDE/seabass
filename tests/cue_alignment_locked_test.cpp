// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Measuring the cue points while Engine's m.db stays locked is an error,
// and the last result stays: Engine's tracks dropped out of the count
// without a word, and Library Health could say every cue sits on the beat.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>

#include <filesystem>
#include <iostream>
#include <string>

#include <sqlite3.h>

#include "gui/cue_alignment_controller.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "FAIL  ") << what << "\n";
    failures += ok ? 0 : 1;
}

void scan(gui::CueAlignmentController &controller, const QString &engine)
{
    controller.scan(QString(), engine);
    QElapsedTimer timer;
    timer.start();
    while (controller.busy() && timer.elapsed() < seabass::tests::HangLimitMs) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    check(!controller.busy(), "the scan ends");
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: cue_alignment_locked_test <anonymized_library>\n";
        return 2;
    }
    const fs::path stick = testing::scratchRoot() / "seabass_cue_alignment_locked_test";
    std::error_code ec;
    fs::remove_all(stick, ec);
    fs::create_directories(stick);
    fs::copy(fs::path(argv[1]) / "engine", stick / "Engine Library", fs::copy_options::recursive);
    const QString engine = QString::fromStdString(pathToUtf8(stick / "Engine Library"));
    const std::string file = pathToUtf8(stick / "Engine Library" / "Database2" / "m.db");
    {
        gui::CueAlignmentController controller;
        scan(controller, engine);
        const int measured = controller.tracksMeasured();
        check(measured > 0 && controller.errorMessage().isEmpty(), "Engine's tracks are measured");

        sqlite3 *writer = nullptr;
        check(sqlite3_open_v2(file.c_str(), &writer, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK
                  && sqlite3_exec(writer, "BEGIN EXCLUSIVE;", nullptr, nullptr, nullptr) == SQLITE_OK,
              "m.db is locked");
        scan(controller, engine);
        check(controller.errorMessage().contains(QLatin1String("locked")),
              "the error is shown: " + controller.errorMessage().toStdString());
        check(controller.tracksMeasured() == measured,
              "the last result stays: " + std::to_string(controller.tracksMeasured()) + " of " + std::to_string(measured));
        sqlite3_close(writer);
    }
    fs::remove_all(stick, ec);
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
