// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Restore Metadata's beat grids and waveforms (#149) through its
// controller and the real edit session, on a copy of the cue offsets
// fixture (six tracks in all three libraries, with their audio):
//
//   metadata_restore_controller_test <tests/fixtures/cue-offsets/stick>
//
// Everything is backed up first. Then, on the stick: one track loses its
// analysis files and gets its cues from the backup too (a gap), one gets
// another grid (a conflict), one gets another grid and another audio size
// (refused), and the rest stay.
//
// 1. Before the choice no beat grid is offered.
// 2. Chosen: the gap is ticked, the conflict listed unticked, the refused
//    one counted with its reason, the unchanged ones not listed.
// 3. Select All ticks cues and gaps, never the conflict; a conflict ticked
//    by hand stays; the analysis is staged ahead of the track's cues.
// 4. Turned off, every beat grid leaves the save and the list.
// 5. Saved: the lost files are back, with the cues; the conflict's grid is
//    the backup's; the refused and the unchanged ones are as they were.
// 6. Undo Last Save puts every analysis file back as it was.
// 7. The stick, backed up as it is now under an identity of its own, is the
//    replacement of a lost one: it has nothing to restore by itself, and
//    picking the lost stick offers that one's grids.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSettings>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "fixture_copy.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/metadata_restore_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/metadata_analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
namespace fs = std::filesystem;
namespace local = infrastructure::local;
using Kind = domain::RestoreAnalysisOffer::Kind;
using gui::MetadataRestoreController;
using gui::RestoreProposalListModel;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        ++failures;
    }
}

bool waitFor(const std::function<bool()> &done, const std::string &what)
{
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 60'000) {
            check(false, "timed out waiting for " + what);
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::string gridOf(const std::string &dat)
{
    for (const auto &section : infrastructure::rekordbox::AnlzFile::fromBytes(dat, "the .DAT").sections) {
        if (section.fourcc == 0x5051545a) {  // PQTZ
            return std::string(section.rawBytes.begin(), section.rawBytes.end());
        }
    }
    return {};
}

// Moves the grid's first beat 1 ms later.
void shiftOneBeat(const fs::path &dat)
{
    auto file = infrastructure::rekordbox::AnlzFile::fromBytes(readFile(dat), "the .DAT");
    for (auto &section : file.sections) {
        if (section.fourcc == 0x5051545a && section.rawBytes.size() > 32) {
            section.rawBytes[31] = static_cast<char>(section.rawBytes[31] + 1);
        }
    }
    const std::string bytes = file.toBytes();
    fs::remove(dat);
    std::ofstream(dat, std::ios::binary) << bytes;
}

std::vector<domain::Track> tracksOf(const fs::path &root)
{
    const auto read = gui::readAllStickCatalogs(pathToUtf8(root / "PIONEER"),
                                                application::NullProgressReporter::instance(),
                                                application::CancellationToken::none());
    std::vector<domain::Track> rows;
    for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.oneLibrary, &read.catalogs.engine}) {
        if (*catalog) {
            rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
        }
    }
    return application::collapseCatalogRows(application::withoutOneLibraryAnnotations(rows));
}

// One spelling for a path, whichever way it was put together: on Windows
// root / "PIONEER/USBANLZ/..." keeps its forward slashes, and the files
// found by listing the folder have backslashes.
std::string keyOf(const fs::path &file)
{
    return pathToUtf8(file.lexically_normal());
}

std::map<std::string, std::string> analysisFiles(const fs::path &root)
{
    std::map<std::string, std::string> files;
    for (const auto &entry : fs::recursive_directory_iterator(root / "PIONEER" / "USBANLZ")) {
        if (entry.is_regular_file()) {
            files[keyOf(entry.path())] = readFile(entry.path());
        }
    }
    return files;
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc != 2) {
        std::cerr << "usage: metadata_restore_controller_test <tests/fixtures/cue-offsets/stick>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = testing::scratchRoot() / "metadata_restore_controller_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QCoreApplication app(argc, argv);

    const fs::path root = scratch / "stick";
    fs::copy(pathFromUtf8(argv[1]), root, fs::copy_options::recursive);
    const auto tracks = tracksOf(root);

    // Three tracks with cues and a set each.
    struct Picked
    {
        std::string file;
        fs::path dat;
    };
    std::vector<Picked> picked;
    for (const auto &track : tracks) {
        for (const auto &row : track.catalogRows) {
            std::error_code ec;
            if (row.format == local::AnalysisLibraryRekordbox && !row.analysisFile.empty() && !row.cues.empty()
                && fs::exists(pathFromUtf8(track.filePath), ec)) {
                picked.push_back({track.filePath, local::anlzSetFile(root / "PIONEER", row.analysisFile, "DAT")});
                break;
            }
        }
    }
    if (picked.size() < 4) {
        std::cerr << "FAILED: the fixture has " << picked.size() << " tracks with cues, a set and audio\n";
        return 1;
    }
    // The backup, as Metadata Backup makes it. The first track has a cue
    // more there: Engine still has the others when rekordbox's files go,
    // and a file's cues are offered where the backup has more.
    {
        auto tracksThen = tracks;
        for (auto &track : tracksThen) {
            if (track.filePath == picked[0].file) {
                domain::CuePoint cue;
                cue.kind = domain::CuePoint::Kind::Hot;
                cue.hotCueNumber = 7;
                cue.positionMs = 5'000.0;
                track.cues.push_back(cue);
            }
        }
        local::MetadataStore store;
        local::MetadataSource source;
        source.stickRoot = root;
        source.libraryId = "library-149";
        source.stickLabel = "FIX149";
        source.wholeStick = tracks;
        application::NullProgressReporter quiet;
        application::CancellationToken cancel;
        store.store(tracksThen, source, quiet, cancel);
        local::AnalysisBackupOptions options;
        options.libraryId = "lost-stick";
        options.stickLabel = "LOST";
        const auto kept =
            local::backUpAnalyses(store, tracks, store.rowIdsFor(tracks, source), root, options, quiet, cancel);
        check(kept.analysesAdded > 0, "the analyses are backed up");
    }

    const Picked gap = picked[0];
    const Picked conflict = picked[1];
    const Picked refused = picked[2];
    const auto backedUp = analysisFiles(root);
    for (const char *extension : {".DAT", ".EXT", ".2EX"}) {
        fs::path file = gap.dat;
        fs::remove(file.replace_extension(extension));
    }
    shiftOneBeat(conflict.dat);
    shiftOneBeat(refused.dat);
    std::ofstream(pathFromUtf8(refused.file), std::ios::binary | std::ios::app) << "a tag";
    const auto before = analysisFiles(root);

    MetadataRestoreController controller;
    auto *registry = gui::EditSessionRegistry::instance();
    const QString libraryPath = gui::pathToQString(root / "PIONEER");
    const auto idle = [&] { return !controller.busy(); };
    controller.scan(libraryPath);
    waitFor(idle, "the scan");
    check(controller.hasScanned(), "the stick is read: " + controller.errorMessage().toStdString());
    auto *model = controller.proposals();
    const auto indexOf = [&](const Picked &track) {
        for (int i = 0; i < model->totalCount(); ++i) {
            if (model->proposals()[static_cast<std::size_t>(i)].stickTrack.filePath == track.file) {
                return i;
            }
        }
        return -1;
    };
    const auto kindOf = [&](const Picked &track) {
        const int i = indexOf(track);
        return i < 0 ? Kind::Nothing : model->proposals()[static_cast<std::size_t>(i)].analysis.kind;
    };

    // 1.
    const int withoutGrids = model->totalCount();
    check(!controller.analysesChosen() && kindOf(gap) == Kind::Nothing && kindOf(conflict) == Kind::Nothing,
          "1: no beat grid is offered before it is chosen");

    // 2.
    const auto choose = [&] {
        controller.setAnalysesChosen(true);
        waitFor(idle, "the comparison");
        check(controller.analysesChosen(), "chosen: " + controller.errorMessage().toStdString());
    };
    choose();
    check(kindOf(gap) == Kind::FillsAGap && model->isAnalysisStaged(indexOf(gap)), "2: the gap is offered and ticked");
    check(kindOf(conflict) == Kind::Replaces && !model->isAnalysisStaged(indexOf(conflict)),
          "2: the other grid is offered, not ticked");
    check(kindOf(refused) != Kind::FillsAGap && kindOf(refused) != Kind::Replaces
              && controller.analysesRefusedCount() == 1
              && controller.analysesRefused().join(QString()).contains(QStringLiteral("another size")),
          "2: another audio size is refused, and said (" + controller.analysesRefused().join(QString()).toStdString() + ")");
    for (std::size_t i = 3; i < picked.size(); ++i) {
        check(kindOf(picked[i]) == Kind::Nothing, "2: an unchanged one offers nothing: " + picked[i].file);
    }

    // 3.
    gui::LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(libraryPath));
    // As the page's save host does.
    session->setLibraryPaths(libraryPath, gui::pathToQString(root / "Engine Library"));
    controller.stageAll();
    check(model->isAnalysisStaged(indexOf(gap)) && !model->isAnalysisStaged(indexOf(conflict)),
          "3: Select All ticks the gap, never the other grid");
    const bool gapHasCues = model->proposals()[static_cast<std::size_t>(indexOf(gap))].cuesOffered;
    check(gapHasCues, "3: the lost track's cues are offered too");
    const QStringList staged = model->stagedChanges(indexOf(gap));
    check(staged.size() > 1 && RestoreProposalListModel::isAnalysisChange(staged.front())
              && !RestoreProposalListModel::isAnalysisChange(staged.back()),
          "3: the analysis goes ahead of the cues: " + staged.join(QStringLiteral(", ")).toStdString());

    // 4.
    controller.setAnalysesChosen(false);
    check(model->totalCount() == withoutGrids && !model->isAnalysisStaged(indexOf(gap))
              && model->isMetadataStaged(indexOf(gap)) == gapHasCues,
          "4: turned off, the beat grids go and the cues' tick stays");
    controller.unstageAll();
    check(session->pendingCount() == 0, "4: Select None leaves nothing to save");

    // 5.
    choose();
    controller.stageAnalysis(model->rowOfSourceIndex(indexOf(conflict)));
    controller.stageAll();
    check(model->isAnalysisStaged(indexOf(conflict)), "5: ticked by hand, it stays through Select All");
    // Unticked and ticked again, and saved with everything else the
    // fixture offers, tracks without analysis files among them.
    controller.unstage(model->rowOfSourceIndex(indexOf(gap)));
    controller.stage(model->rowOfSourceIndex(indexOf(gap)));
    check(session->pendingCount() > 2 && RestoreProposalListModel::isAnalysisChange(model->stagedChanges(indexOf(gap)).front()),
          "5: the cues ticked after the analysis still go after it");
    QString error;
    bool finished = false;
    QObject::connect(session, &gui::LibraryEditSession::saveFinished, &app, [&](const QVariantMap &summary) {
        error = summary.value(QStringLiteral("error")).toString();
        finished = true;
    });
    session->save();
    waitFor([&] { return finished; }, "the save");
    check(error.isEmpty() && session->lastSkippedIds().isEmpty(),
          "5: saved: " + error.toStdString() + session->lastSkippedIds().join(QStringLiteral(", ")).toStdString());
    const auto after = analysisFiles(root);
    for (const char *extension : {".DAT", ".EXT", ".2EX"}) {
        fs::path file = gap.dat;
        const std::string name = keyOf(file.replace_extension(extension));
        check(after.count(name) == backedUp.count(name), "5: the lost file is back: " + name);
    }
    check(backedUp.count(keyOf(gap.dat)) == 1 && after.count(keyOf(gap.dat)) == 1,
          "5: the lost .DAT is found, in the backup and back on the stick: " + keyOf(gap.dat));
    // A grid that is not found is a failure of its own, never "" == "".
    const auto gridAt = [](const std::map<std::string, std::string> &files, const Picked &track, const char *which) {
        const auto at = files.find(keyOf(track.dat));
        const std::string grid = at == files.end() ? std::string() : gridOf(at->second);
        check(!grid.empty(), std::string("5: a grid is found ") + which + ": " + keyOf(track.dat));
        return grid;
    };
    check(gridAt(after, gap, "after") == gridAt(backedUp, gap, "in the backup"), "5: with its grid");
    check(gridAt(after, conflict, "after") == gridAt(backedUp, conflict, "in the backup")
              && gridAt(after, conflict, "after") != gridAt(before, conflict, "before"),
          "5: the ticked grid is the backup's");
    check(gridAt(after, refused, "after") == gridAt(before, refused, "before"), "5: the refused one keeps the stick's");
    const auto cuesOf = [](const std::vector<domain::Track> &list, const std::string &file) {
        for (const auto &track : list) {
            for (const auto &one : track.catalogRows) {
                if (track.filePath == file && one.format == local::AnalysisLibraryRekordbox) {
                    return one.cues.size();
                }
            }
        }
        return std::size_t{0};
    };
    check(cuesOf(tracksOf(root), gap.file) > cuesOf(tracks, gap.file) && cuesOf(tracks, gap.file) > 0,
          "5: and rekordbox has its cues, the backup's one more too (" + std::to_string(cuesOf(tracksOf(root), gap.file)) + " of "
              + std::to_string(cuesOf(tracks, gap.file)) + ")");
    waitFor([&] { return indexOf(gap) < 0; }, "the restored row to leave the list");
    check(kindOf(conflict) == Kind::Nothing, "5: nothing more to offer for the other one");

    // 6.
    finished = false;
    session->undoLastSave();
    waitFor([&] { return finished; }, "the undo");
    check(error.isEmpty() && analysisFiles(root) == before, "6: Undo puts every analysis file back: " + error.toStdString());

    // 7.
    {
        local::MetadataStore store;
        local::MetadataSource source;
        source.stickRoot = root;
        source.wholeStick = tracks;
        application::NullProgressReporter quiet;
        application::CancellationToken cancel;
        local::AnalysisBackupOptions options;
        options.libraryId = registry->libraryIdForPath(libraryPath).toStdString();
        options.stickLabel = "NEW";
        check(local::backUpAnalyses(store, tracks, store.rowIdsFor(tracks, source), root, options, quiet, cancel)
                      .analysesAdded
                  > 0,
              "7: the stick backed up as another");
    }
    controller.scan(libraryPath);
    waitFor(idle, "the scan again");
    choose();
    check(kindOf(conflict) == Kind::Nothing, "7: its own grid is the backup's");
    const QStringList sticks = controller.analysisSticks();
    check(sticks.size() == 3 && sticks[1] == QStringLiteral("NEW (this stick)") && sticks[2] == QStringLiteral("LOST"),
          "7: both sticks to pick: " + sticks.join(QStringLiteral(", ")).toStdString());
    controller.setAnalysisStickIndex(2);
    waitFor(idle, "the comparison with the lost stick");
    check(controller.analysisStickIndex() == 2 && kindOf(conflict) == Kind::Replaces
              && !model->isAnalysisStaged(indexOf(conflict)),
          "7: the lost stick's grid is offered, not ticked");
    check(model->proposals()[static_cast<std::size_t>(std::max(0, indexOf(conflict)))].analysis.otherStick == "LOST",
          "7: and says whose it is");

    registry->discardAll();
    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "metadata_restore_controller_test: all cases passed" << std::endl;
    return 0;
}
