// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health's check for broken analysis files (#363) on a copy of a
// real export: what it lists, that a stopped one keeps its list, and what a
// library that cannot be read does to it.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QVariantMap>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <vector>

#include "gui/analysis_files_controller.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(const QString &got, const QString &wanted, const char *what)
{
    if (got != wanted) {
        std::cerr << "FAILED: " << what << "\n  got:    " << got.toStdString() << "\n  wanted: " << wanted.toStdString()
                  << std::endl;
        ++failures;
    }
}

void waitUntilDone(const AnalysisFilesController &controller, const std::function<void()> &meanwhile = {})
{
    QElapsedTimer timer;
    timer.start();
    while (controller.busy() && timer.elapsed() < 60000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (meanwhile) {
            meanwhile();
        }
    }
}

// The states of every file listed, sorted: the fixture's titles are not said.
QString said(const AnalysisFilesController &controller)
{
    QStringList files;
    for (const QVariant &track : controller.broken()) {
        for (const QVariant &file : track.toMap().value("files").toList()) {
            files << file.toMap().value("name").toString() + ' ' + file.toMap().value("state").toString();
        }
    }
    files.sort();
    return files.join(", ") + (controller.stopped() ? "; stopped" : "") + (controller.errorMessage().isEmpty() ? "" : "; error");
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const fs::path stick = testing::scratchRoot() / "analysis_files_controller_test";
    fs::remove_all(stick);
    fs::create_directories(stick);
    fs::copy(fs::path(SEABASS_SOURCE_DIR) / "tests/fixtures/testshark_t73/stick/PIONEER", stick / "PIONEER",
             fs::copy_options::recursive);
    for (const auto &entry : fs::recursive_directory_iterator(stick)) {
        fs::permissions(entry.path(), fs::perms::owner_write, fs::perm_options::add);
    }
    const QString pioneer = pathToQString(stick / "PIONEER");
    std::vector<fs::path> dats;
    for (const auto &entry : fs::recursive_directory_iterator(stick / "PIONEER" / "USBANLZ")) {
        if (entry.path().extension() == ".DAT") {
            dats.push_back(entry.path());
        }
    }

    AnalysisFilesController controller;
    check(controller.checked() ? "checked" : "", "", "nothing is checked by itself");
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(said(controller), "", "a sound stick has none");
    const int tracks = controller.trackCount();
    if (tracks < 3 || controller.checkedCount() != tracks || dats.size() < 3) {
        std::cerr << "FAILED: tracks " << tracks << ", checked " << controller.checkedCount() << ", .DAT " << dats.size()
                  << std::endl;
        return 1;
    }

    std::ofstream(dats[0], std::ios::trunc).close();
    std::ofstream(fs::path(dats[1]).replace_extension("EXT"), std::ios::trunc) << "rubbish";
    fs::remove(dats[2]);
    controller.scan(pioneer);
    waitUntilDone(controller);
    const QString all = "ANLZ0000.DAT damaged, ANLZ0000.DAT missing, ANLZ0000.EXT damaged";
    check(said(controller), all, "each broken file is listed");
    check(QString::number(controller.brokenCount()), "3", "by track");

    // Stopped before it starts on the files: a result, of no track.
    controller.scan(pioneer);
    controller.stop();
    waitUntilDone(controller);
    check(said(controller) + ' ' + QString::number(controller.checkedCount()), "; stopped 0", "a stop ends in a result");
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(said(controller), all, "and the next check runs whole again");

    // One library cannot be read: the other's tracks are checked, and said.
    std::ofstream(stick / "PIONEER" / "rekordbox" / "export.pdb", std::ios::trunc) << "not a library";
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick));
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(controller.unreadLibraries().join(','), "DeviceLibrary", "a library that cannot be read is named");
    check(controller.checkedCount() > 0 ? "some" : "none", "some", "and the other one's tracks are checked");

    // None can: an error, and the list of before stays.
    const QString before = said(controller);
    std::ofstream(stick / "PIONEER" / "rekordbox" / "exportLibrary.db", std::ios::trunc) << "not a library";
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick));
    controller.scan(pioneer);
    waitUntilDone(controller);
    check(said(controller), before + "; error", "no library at all is an error");

    std::cout << (failures ? "analysis_files_controller_test: FAILED\n" : "analysis_files_controller_test: OK\n");
    return failures ? 1 : 0;
}
