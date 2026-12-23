// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What the waveform views' Damaged badge asks of a track's analysis files
// (gui/damaged_analysis_view.hpp, #366), over a copy of a real export:
//
// 1. A sound stick: every state is "".
// 2. A .DAT emptied (worn flash): "damaged", once the check off the GUI
//    thread has landed; the first ask answers "" and starts the check.
// 3. The same through analysisFileStateOf() directly.
// 4. Engine keeps its analysis in its database: no file, no state, and no
//    check is started for it.
// 5. A .DAT removed: "missing". A .DAT that is a folder (bytes that do not
//    come): "unreadable".
// 6. The file made sound again: after refresh() the next ask checks again
//    and answers "".
// 7. A file no row names, and empty paths: "".
// 8. Repeated asks after an answer read nothing more (one check per track).

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "gui/damaged_analysis_view.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        ++failures;
    }
}

void check(const QString &got, const QString &wanted, const char *what)
{
    if (got != wanted) {
        std::cerr << "FAILED: " << what << "\n  got:    " << got.toStdString() << "\n  wanted: " << wanted.toStdString()
                  << std::endl;
        ++failures;
    }
}

// Until `done`; the events delivered meanwhile. The limit only ends a hang.
template <typename Done>
bool waitUntil(Done done)
{
    QElapsedTimer waited;
    waited.start();
    while (!done() && waited.elapsed() < seabass::tests::HangLimitMs) {
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 20);
    }
    return done();
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QCoreApplication app(argc, argv);
    const fs::path stick = testing::scratchRoot() / "damaged_analysis_view_test";
    fs::remove_all(stick);
    fs::create_directories(stick);
    testing::sandboxSeabassHome(stick / "home");
    fs::copy(fs::path(SEABASS_SOURCE_DIR) / "tests/fixtures/testshark_t73/stick/PIONEER", stick / "PIONEER",
             fs::copy_options::recursive);
    for (const auto &entry : fs::recursive_directory_iterator(stick)) {
        fs::permissions(entry.path(), fs::perms::owner_write, fs::perm_options::add);
    }
    const QString pioneer = pathToQString(stick / "PIONEER");
    const std::string pioneerStd = pioneer.toStdString();

    const std::vector<domain::Track> rows =
        LibraryCatalogCache::instance().tracksFor("rekordbox", pioneerStd, LibraryCatalogCache::Detail::Tracks);
    domain::Track row;
    for (const domain::Track &candidate : rows) {
        if (candidate.analysisFile.size() >= 2) {
            row = candidate;
            break;
        }
    }
    if (row.analysisFile.size() < 2 || row.filePath.empty()) {
        std::cerr << "FAILED: the fixture has no row with an analysis file" << std::endl;
        return 1;
    }
    const fs::path dat = stick / pathFromUtf8(row.analysisFile.substr(1));
    const QString filePath = QString::fromStdString(row.filePath);
    if (!fs::is_regular_file(dat)) {
        std::cerr << "FAILED: no analysis file at " << dat << std::endl;
        return 1;
    }

    // 1. A sound stick: nothing, once the check has landed.
    {
        DamagedAnalysisMarks marks;
        QSignalSpy revised(&marks, &DamagedAnalysisMarks::revisionChanged);
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath).isEmpty(),
              "1: the first ask answers nothing");
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "1: the check ran");
        check(revised.count() > 0 || marks.revision() > 0, "1: the revision moved");
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath).isEmpty(), "1: a sound track: nothing");
    }

    // 2. The .DAT emptied: damaged.
    {
        std::ofstream(dat, std::ios::trunc).close();
        DamagedAnalysisMarks marks;
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath).isEmpty(), "2: nothing before the check");
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "2: the check ran");
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath) == QStringLiteral("damaged"),
              "2: damaged");

        // 3. The same directly.
        check(QString::fromStdString(analysisFileStateOf("rekordbox", pioneerStd, row.filePath))
                  == QStringLiteral("damaged"),
              "3: analysisFileStateOf says damaged");

        // 4. Engine: no analysis files, no check.
        const int underway = marks.checksUnderwayForTesting();
        check(marks.stateFor(QStringLiteral("engine"), pioneer, filePath).isEmpty(), "4: Engine: nothing");
        QCoreApplication::processEvents();
        check(marks.checksUnderwayForTesting() == underway, "4: no check started for Engine");

        // 5. Missing, then unreadable.
        fs::remove(dat);
        marks.refresh();
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath).isEmpty(),
              "5: after refresh, nothing until the new check lands");
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "5: the check ran after refresh");
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath) == QStringLiteral("missing"),
              "5: the .DAT gone: missing");
        fs::remove(dat);
        fs::create_directory(dat);
        marks.refresh();
        (void)marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath);
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "5: the check ran again");
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath) == QStringLiteral("unreadable"),
              "5: the .DAT a folder: unreadable");

        // 6. Made sound again: refresh() has the rows ask again.
        fs::remove(dat);
        fs::copy(fs::path(SEABASS_SOURCE_DIR) / "tests/fixtures/testshark_t73/stick"
                     / pathFromUtf8(row.analysisFile.substr(1)),
                 dat);
        marks.refresh();
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath).isEmpty(),
              "6: after refresh, nothing until the new check lands");
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "6: the check ran");
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath).isEmpty(), "6: sound again: nothing");

        // 8. Repeated asks read nothing more.
        const int revision = marks.revision();
        for (int i = 0; i < 100; ++i) {
            (void)marks.stateFor(QStringLiteral("rekordbox"), pioneer, filePath);
        }
        QCoreApplication::processEvents();
        check(marks.checksUnderwayForTesting() == 0 && marks.revision() == revision,
              "8: a hundred asks start no check");
    }

    // 7. A file no row names, and empty paths.
    {
        DamagedAnalysisMarks marks;
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, QStringLiteral("/nowhere/at/all.mp3")).isEmpty(),
              "7: unknown file: nothing at first");
        check(waitUntil([&] { return marks.checksUnderwayForTesting() == 0; }), "7: the check ran");
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, QStringLiteral("/nowhere/at/all.mp3")).isEmpty(),
              "7: unknown file: nothing");
        check(marks.stateFor(QStringLiteral("rekordbox"), QString(), filePath).isEmpty(), "7: no library: nothing");
        check(marks.stateFor(QStringLiteral("rekordbox"), pioneer, QString()).isEmpty(), "7: no file: nothing");
    }

    if (failures > 0) {
        std::cerr << failures << " failure(s)" << std::endl;
        return 1;
    }
    std::cout << "all ok" << std::endl;
    return 0;
}
