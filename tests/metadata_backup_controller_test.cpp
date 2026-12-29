// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Metadata Backup's beat grids and waveforms through its controller (#149,
// second review), on a stick made of a copy of the anonymised library:
//
//   metadata_backup_controller_test <tests/fixtures/anonymized_library> <scratch dir>
//
// 1. A store an older Seabass filled (every row stored, no analysis kept:
//    the analyses switched off for the first Save) is read against the
//    stick: nothing is staged to add, and the scan still offers the
//    analyses of every stored track to keep (analysesToKeep, dirty). A
//    Save with nothing else staged keeps them, for every stored track on
//    the stick, not only staged ones.
// 2. Read again: nothing left to keep, nothing dirty.
// 3. One track's grid changed on the stick and nothing else (as Analyse
//    again, Copy Beat Grids or a player leaves it): the scan offers that
//    one track, and a Save keeps its new grid beside the old one.
// 4. A problem reaches the run's result: a .DAT that cannot be read is
//    counted and named in lastRun (analysisProblems), while another
//    track's changed grid is kept in the same Save.
// 5. The analyses fail after the rows (the store's analysis folder cannot
//    be written: a file where it would be): the run's result and the
//    page's banner say so, the rows are kept.
// 6. The detailed waveforms' switch: its cost is there after a scan; off
//    and on again, it is remembered, what there is to keep is counted
//    again, and the page's ticks stay.
// 7. An Engine 1.x library (m.db at the top, no Database2) reaches lastRun
//    (analysisEngine1xNotKept), and an Engine 2.x or later one does not.
// 11. Cues of an Engine row whose sample rate nothing tells (#437) are not
//    stored, and the page names the track; its file back on the stick, they
//    are, without the stick being taken out; gone again, they stay.
// 12. Select All leaves the tracks that would replace what another stick may
//    have brought (#460) and says how many; the others are staged without a word.
// 13. Whose that is comes from the stick itself: a comment changed again on
//    the stick it was backed up from is taken, on any other it is left.
// 14. The store changed by another window since the list was read (#460): a
//    Save that waited for a save of the stick unticks the track and stops, and
//    any other Save leaves it; both say so.
// 15. A store that has only ever seen this one stick, backed up several times
//    by an older Seabass (#460): Select All takes every track.
//
// 18. Engine's tracks read and the songs in its playlists do not (#647): no
//    playlists are offered or stored, the page says so, and the backup keeps
//    those it has while everything else is backed up.
//
// 19. A library of the stick does not read at all, Engine's or rekordbox's
//    (#647): a new track is backed up, and nothing the backup has is replaced.
//
// Prints how long the GUI path takes: the scan (catalogs, plan, and the
// count of analyses to keep) and the Save (rows, analyses, read again).

#include <QCoreApplication>
#include <QPointer>

#include <sqlite3.h>
#include <QElapsedTimer>
#include <QSettings>
#include <QVariantMap>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/track_matching.hpp"
#include "engine_rates_fixture.hpp"
#include "fixture_copy.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/metadata_backup_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "gui/unread_cues_text.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/cue_origins_record.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "pulled_stick.hpp"
#include "scratch_path.hpp"
#include "unread_engine_playlists_fixture.hpp"

using namespace seabass;
namespace fs = std::filesystem;
namespace local = infrastructure::local;
using gui::MetadataBackupController;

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

// Only ends a wait that hangs.
constexpr int HangLimitSeconds = seabass::tests::HangLimitMs / 1000;

// Runs the event loop until `done`, or fails after `seconds`.
bool waitFor(const std::function<bool()> &done, int seconds, const std::string &what)
{
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > seconds * 1000LL) {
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

void replaceFile(const fs::path &path, const std::string &bytes)
{
    // The fixture copy's analysis files are hard links: replaced, not
    // written in place.
    std::error_code ec;
    fs::remove(path, ec);
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

int records(const std::string &library = {})
{
    local::MetadataStore store;
    int n = 0;
    for (const auto &[key, newest] : store.newestAnalyses()) {
        n += library.empty() || std::get<1>(key) == library ? 1 : 0;
    }
    return n;
}

// The stick's catalogs folded into files, as the controller reads them.
std::vector<domain::Track> tracksOf(const fs::path &root, bool withCues = false)
{
    application::CancellationToken cancel;
    const std::string pioneer = pathToUtf8(root / "PIONEER");
    const auto read = withCues ? gui::readAllStickCatalogs(pioneer, application::NullProgressReporter::instance(), cancel)
                               : gui::readAllStickCatalogTracks(pioneer, cancel);
    std::vector<domain::Track> rows;
    for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.oneLibrary, &read.catalogs.engine}) {
        if (*catalog) {
            rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
        }
    }
    return application::collapseCatalogRows(application::withoutOneLibraryAnnotations(rows));
}

// The .DAT of each rekordbox row the store holds, as the controller finds
// the stored tracks (#149): the stored row of each of the stick's files.
std::vector<fs::path> storedDats(const fs::path &root)
{
    const auto tracks = tracksOf(root);
    local::MetadataSource source;
    source.stickRoot = root;
    source.wholeStick = tracks;
    local::MetadataStore store;
    const auto rowIds = store.rowIdsFor(tracks, source);
    std::vector<fs::path> dats;
    std::set<fs::path> seen;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (rowIds[i] == 0) {
            continue;
        }
        for (const auto &row : tracks[i].catalogRows) {
            if (row.format == local::AnalysisLibraryRekordbox && !row.analysisFile.empty()) {
                const fs::path dat = local::anlzSetFile(root / "PIONEER", row.analysisFile, "DAT");
                std::error_code ec;
                if (fs::is_regular_file(dat, ec) && seen.insert(dat).second) {
                    dats.push_back(dat);
                }
            }
        }
    }
    return dats;
}

// Moves one beat of the .DAT's grid 1 ms later; false if it has no grid.
bool shiftOneBeat(const fs::path &dat)
{
    auto file = infrastructure::rekordbox::AnlzFile::fromBytes(readFile(dat), "the .DAT");
    bool shifted = false;
    for (auto &section : file.sections) {
        if (section.fourcc == 0x5051545a && section.rawBytes.size() > 40) {  // PQTZ
            auto &raw = section.rawBytes;
            const std::size_t at = static_cast<std::size_t>(static_cast<unsigned char>(raw[4])) << 24
                                   | static_cast<std::size_t>(static_cast<unsigned char>(raw[5])) << 16
                                   | static_cast<std::size_t>(static_cast<unsigned char>(raw[6])) << 8
                                   | static_cast<std::size_t>(static_cast<unsigned char>(raw[7]));
            if (at + 8 <= raw.size()) {
                raw[at + 7] = static_cast<char>(raw[at + 7] + 1);
                shifted = true;
            }
        }
    }
    if (shifted) {
        replaceFile(dat, file.toBytes());
    }
    return shifted;
}

// A save of the stick held inside its apply() until let go (#371); it
// fails when `fails` is set, as a save that meets a pulled stick does.
std::atomic<bool> saveEntered{false};
std::atomic<bool> saveGo{false};
std::atomic<bool> saveFails{false};
class HeldSaveChange : public gui::PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:held-save"); }
    QString description() const override { return QStringLiteral("held save"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    gui::ChangeOutcome apply(gui::SaveContext &) override
    {
        saveEntered = true;
        while (!saveGo) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return saveFails ? gui::ChangeOutcome::failure(QStringLiteral("the test save fails"))
                         : gui::ChangeOutcome::success();
    }
};

// A save of the stick that changes one Engine track's comment as it
// starts, then waits until let go (#371, S1).
bool setEngineComment(const fs::path &db, const std::string &comment, bool everyTrack = false)
{
    sqlite3 *handle = nullptr;
    if (sqlite3_open(pathToUtf8(db).c_str(), &handle) != SQLITE_OK) {
        sqlite3_close(handle);
        return false;
    }
    sqlite3_busy_timeout(handle, 10000);
    sqlite3_stmt *statement = nullptr;
    bool ok = sqlite3_prepare_v2(handle, everyTrack ? "UPDATE Track SET comment = ?1"
                                                    : "UPDATE Track SET comment = ?1 WHERE id = (SELECT min(id) FROM Track)",
                                 -1, &statement, nullptr)
        == SQLITE_OK;
    ok = ok && sqlite3_bind_text(statement, 1, comment.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK
        && sqlite3_step(statement) == SQLITE_DONE;
    if (!ok) {
        std::cerr << "setEngineComment " << pathToUtf8(db) << ": " << sqlite3_errmsg(handle) << "\n";
    }
    sqlite3_finalize(statement);
    sqlite3_close(handle);
    return ok;
}
class CommentSaveChange : public gui::PendingChange
{
public:
    explicit CommentSaveChange(fs::path db, std::optional<fs::file_time_type> dated = {}) : m_db(std::move(db)), m_dated(dated) {}
    QString id() const override { return QStringLiteral("test:comment-save"); }
    QString description() const override { return QStringLiteral("comment save"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    gui::ChangeOutcome apply(gui::SaveContext &) override
    {
        const bool changed = setEngineComment(m_db, "Moved by the stick's save");
        if (m_dated) {
            fs::last_write_time(m_db, *m_dated);
        }
        saveEntered = true;
        while (!saveGo) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return changed ? gui::ChangeOutcome::success() : gui::ChangeOutcome::failure(QStringLiteral("no comment"));
    }

private:
    fs::path m_db;
    std::optional<fs::file_time_type> m_dated;
};

struct Run
{
    MetadataBackupController &controller;
    QString libraryPath;
    QString libraryId = QStringLiteral("library-149");

    // Reads the stick (again), and says how long it took.
    qint64 scan()
    {
        QElapsedTimer timer;
        timer.start();
        controller.discardStagingAndSelectStick(libraryPath, libraryId, QStringLiteral("FIX149"));
        waitFor([&] { return controller.hasScanned() || controller.scanCancelled(); }, 900, "the scan");
        check(controller.hasScanned(), "the stick is read: " + controller.errorMessage().toStdString());
        return timer.elapsed();
    }

    // Saves, and waits for the read that follows it.
    qint64 save()
    {
        QElapsedTimer timer;
        timer.start();
        // save() does nothing on a controller with nothing to save, and
        // saveCompleted would never come.
        if (!controller.dirty()) {
            check(false, "a Save asked of a controller with nothing to save");
            return 0;
        }
        bool completed = false;
        const auto connection =
            QObject::connect(&controller, &MetadataBackupController::saveCompleted, [&] { completed = true; });
        // A save that failed or left tracks alone says so and never comes
        // to saveCompleted.
        bool leftWork = false;
        const auto left = QObject::connect(&controller, &MetadataBackupController::saveLeftWork, [&] { leftWork = true; });
        controller.save();
        waitFor([&] { return (completed || leftWork || !controller.errorMessage().isEmpty()) && !controller.busy(); }, 900,
                "the save and the read after it");
        check(completed, "the save did all it was asked: " + controller.errorMessage().toStdString() + " left alone: "
                             + controller.lastRun().value(QStringLiteral("tracksLeftAlone")).toStringList().join(", ").toStdString());
        QObject::disconnect(connection);
        QObject::disconnect(left);
        return timer.elapsed();
    }
};

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QCoreApplication app(argc, argv);
    if (argc != 3) {
        std::cerr << "usage: metadata_backup_controller_test <tests/fixtures/anonymized_library> <scratch dir>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = pathFromUtf8(argv[2]);
    const std::string cleared = seabass::testing::removeWithSticks(scratch);
    check(cleared.empty(), cleared);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QSettings::setDefaultFormat(QSettings::IniFormat);

    // The stick: the anonymised library's rekordbox and Engine folders.
    const fs::path root = scratch / "stick";
    // Pulled in some cases, on Windows with files below it open.
    const std::string pullable = seabass::testing::makePullable(root);
    check(pullable.empty(), pullable);
    const auto mustHappen = [](const std::string &which, const std::string &why) { check(why.empty(), which + ": " + why); };
    std::error_code ec;
    testing::copyPioneerFixture(fixture / "rekordbox", root / "PIONEER", ec);
    check(!ec, "the rekordbox fixture copied");
    fs::copy(fixture / "engine", root / "Engine Library", fs::copy_options::recursive, ec);
    check(!ec, "the Engine fixture copied");
    const QString libraryPath = gui::pathToQString(root / "PIONEER");

    const auto setAnalyses = [](bool on) {
        QSettings settings = gui::openSeabassSettings();
        settings.setValue(QStringLiteral("metadataBackup/beatGridsAndWaveforms"), on);
        settings.sync();
        // A switch that was not stored is a failure here, not later as a
        // count that is wrong: name the file, the status and the space.
        const QString file = settings.fileName();
        const QSettings fresh = gui::openSeabassSettings();
        const bool readBack = fresh.value(QStringLiteral("metadataBackup/beatGridsAndWaveforms"), !on).toBool();
        if (settings.status() != QSettings::NoError || readBack != on) {
            std::error_code spaceEc;
            const auto space = fs::space(gui::pathFromQString(file).parent_path(), spaceEc);
            check(false,
                  std::string("setAnalyses(") + (on ? "true" : "false") + ") was not stored in " + file.toStdString()
                      + ": status " + std::to_string(static_cast<int>(settings.status())) + ", read back "
                      + (readBack ? "true" : "false") + ", " + std::to_string(spaceEc ? -1 : static_cast<long long>(space.available))
                      + " bytes free");
        }
    };
    MetadataBackupController controller;
    Run run{controller, libraryPath};

    // What Undo Last Save would compare of the stick's libraries (#413):
    // a metadata backup only reads them, so it must leave every one as
    // it was, time and all, with nothing beside them. Compared after 2.
    std::map<fs::path, infrastructure::UndoFingerprint> undoPrints;
    std::map<fs::path, fs::file_time_type> undoTimes;
    std::map<fs::path, bool> shmBefore;  // the fixture's exportLibrary.db comes with one
    for (const fs::path &dir : {root / "PIONEER" / "rekordbox", root / "Engine Library" / "Database2"}) {
        for (const auto &entry : fs::directory_iterator(dir)) {
            if (entry.is_regular_file()) {
                undoPrints.emplace(entry.path(), infrastructure::undoFingerprintOf(entry.path()));
                undoTimes.emplace(entry.path(), entry.last_write_time());
                fs::path shm = entry.path();
                shm += "-shm";
                shmBefore.emplace(entry.path(), fs::exists(shm));
            }
        }
    }
    check(undoPrints.size() >= 4, "the libraries' files are fingerprinted");

    // 1. A store as an older Seabass fills it: the rows, no analysis.
    setAnalyses(false);
    run.scan();
    check(controller.analysesToKeep() == 0, "1: with the analyses switched off, none is offered");
    controller.stageAllForAdd();
    const int stored = controller.stagedAddCount();
    run.save();
    check(stored > 1000 && records() == 0, "1: " + std::to_string(stored) + " rows stored, no analysis kept");

    setAnalyses(true);
    const qint64 firstScan = run.scan();
    const int toKeep = controller.analysesToKeep();
    check(controller.stagedAddCount() == 0 && controller.proposalCount() == 0,
          "1: every row is current, nothing to add (" + std::to_string(controller.proposalCount()) + " proposed)");
    check(toKeep > 100 && controller.dirty() && controller.pendingCount() == toKeep,
          "1: the analyses of the stored tracks are offered to keep (" + std::to_string(toKeep) + ")");
    check(controller.pendingDescriptions().join(QStringLiteral("\n")).contains(QStringLiteral("beat grids")),
          "1: and described for the Save button");
    const qint64 firstSave = run.save();
    const QVariantMap first = controller.lastRun();
    check(first.value(QStringLiteral("analysesAdded")).toInt() >= toKeep && records() >= toKeep,
          "1: the Save keeps them, for every stored track on the stick ("
              + std::to_string(first.value(QStringLiteral("analysesAdded")).toInt()) + " added, "
              + std::to_string(records()) + " records)");
    check(records(local::AnalysisLibraryRekordbox) > 0 && records(local::AnalysisLibraryOneLibrary) > 0
              && records(local::AnalysisLibraryEngine) > 0,
          "1: of all three libraries (" + std::to_string(records(local::AnalysisLibraryRekordbox)) + " rekordbox, "
              + std::to_string(records(local::AnalysisLibraryOneLibrary)) + " OneLibrary, "
              + std::to_string(records(local::AnalysisLibraryEngine)) + " Engine)");

    // 2. Nothing left.
    const qint64 rescan = run.scan();
    check(controller.analysesToKeep() == 0 && !controller.dirty(),
          "2: read again, nothing is left to keep (" + std::to_string(controller.analysesToKeep()) + ")");
    // Three reads and two Saves later: Undo Last Save would see nothing.
    for (const auto &[file, before] : undoPrints) {
        const auto verdict = infrastructure::compareUndoFingerprintWithFile(before, file);
        check(verdict == infrastructure::UndoFingerprintVerdict::Same && fs::last_write_time(file) == undoTimes[file],
              "2: the metadata backup left " + pathToUtf8(file.filename()) + " as it was, time and all");
        fs::path shm = file;
        shm += "-shm";
        check(fs::exists(shm) == shmBefore[file], "2: no -shm made beside " + pathToUtf8(file.filename()));
    }

    // 3. One grid changed on the stick, nothing else: a .DAT a stored
    //    rekordbox row names (one no stored row names is not the store's).
    std::vector<fs::path> dats = storedDats(root);
    check(dats.size() >= 2, "3: stored rows name analysis files (" + std::to_string(dats.size()) + ")");
    if (dats.size() >= 2) {
        const fs::path &dat = dats[0];
        check(shiftOneBeat(dat), "3: the grid shifted");
        run.scan();
        check(controller.stagedAddCount() == 0 && controller.analysesToKeep() == 1 && controller.dirty(),
              "3: a grid changed alone is offered to keep (" + std::to_string(controller.analysesToKeep()) + ")");
        const int before = records();
        run.save();
        const QVariantMap after = controller.lastRun();
        check(after.value(QStringLiteral("analysesAdded")).toInt() >= 1 && records() == before,
              "3: and kept, a record beside the old one ("
                  + std::to_string(after.value(QStringLiteral("analysesAdded")).toInt()) + " added)");
        run.scan();
        check(controller.analysesToKeep() == 0 && !controller.dirty(),
              "3: read again, nothing left (" + std::to_string(controller.analysesToKeep()) + ")");

        // 3b. Where Seabass's moved cue points were first (#192), new on
        //     the stick and nothing else: counted and named apart.
        {
            const std::string pioneer = pathToUtf8(root / "PIONEER");
            domain::CueOrigins record;
            for (const domain::Track &track : infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks()) {
                if (!track.analysisFile.empty() && local::anlzSetFile(root / "PIONEER", track.analysisFile, "DAT") == dat) {
                    record.pathKey = local::cueOriginsKeyOf(pioneer, track);
                }
            }
            check(!record.pathKey.empty(), "3b: the stored track's key");
            record.stickPath = "/" + record.pathKey;
            domain::CueOrigin line;
            line.library = "engine";
            line.origin.kind = domain::CuePoint::Kind::Hot;
            line.origin.hotCueNumber = 1;
            line.origin.positionMs = 1000.0;
            line.lastMs = 1030.0;
            line.movedBy = line.lastBy = "align-cues";
            line.firstUnix = line.lastUnix = 100;
            record.cues.push_back(line);
            local::StickCueOriginsStore(root).keep(record);
            run.scan();
            check(controller.analysesToKeep() == 0 && controller.property("cueOriginsToKeep").toInt() == 1
                      && controller.dirty()
                      && controller.pendingDescriptions().contains(QStringLiteral("Keep where the cue points of 1 track were first")),
                  "3b: one record to keep: " + controller.pendingDescriptions().join(QStringLiteral("; ")).toStdString());
            run.save();
            check(controller.lastRun().value(QStringLiteral("cueOriginsKept")).toInt() == 1, "3b: kept");
            run.scan();
            check(controller.property("cueOriginsToKeep").toInt() == 0 && !controller.dirty(), "3b: and nothing left");
        }

        // 4. A .DAT that cannot be read, and another grid changed: the
        //    Save keeps the grid and names the .DAT it could not read.
        const fs::path &unreadable = dats[0];
        const std::string unreadableBefore = readFile(unreadable);
        replaceFile(unreadable, "not an analysis file at all");
        check(shiftOneBeat(dats[1]), "4: the other grid shifted");
        run.scan();
        check(controller.analysesToKeep() == 1, "4: the changed grid is offered to keep ("
                                                    + std::to_string(controller.analysesToKeep()) + ")");
        run.save();
        const QVariantMap result = controller.lastRun();
        const QStringList problems = result.value(QStringLiteral("analysisProblems")).toStringList();
        check(result.value(QStringLiteral("analysesAdded")).toInt() >= 1,
              "4: the changed grid is kept beside the problem");
        check(result.value(QStringLiteral("analysesUnreadable")).toInt() >= 1
                  && result.value(QStringLiteral("analysisProblemCount")).toInt() >= 1 && !problems.isEmpty()
                  && problems.join(QStringLiteral("\n")).contains(gui::pathToQString(unreadable.filename())),
              "4: the unreadable .DAT reaches the run's result, named ("
                  + problems.join(QStringLiteral("; ")).toStdString() + ")");
        replaceFile(unreadable, unreadableBefore);

        // 5. The analysis phase fails after the rows: said, not swallowed.
        check(shiftOneBeat(dats[1]), "5: a grid changed again");
        const fs::path analysisDir = local::MetadataStore().analysisDir();
        fs::path aside = analysisDir;
        aside += ".aside";
        std::error_code moveEc;
        fs::rename(analysisDir, aside, moveEc);
        check(!moveEc, "5: the analysis folder moved aside");
        std::ofstream(analysisDir, std::ios::binary) << "a file where the analysis folder goes";
        run.scan();
        check(controller.dirty(), "5: something to keep");
        if (controller.dirty()) {
            run.save();
        }
        const QVariantMap failed = controller.lastRun();
        const QString analysisError = failed.value(QStringLiteral("analysisError")).toString();
        check(!analysisError.isEmpty(), "5: the analyses' failure reaches the run's result");
        check(controller.errorMessage().contains(QStringLiteral("beat grids and waveforms were not")),
              "5: and the page's banner (" + controller.errorMessage().toStdString() + ")");
        fs::remove(analysisDir, moveEc);
        fs::rename(aside, analysisDir, moveEc);
        check(!moveEc, "5: the analysis folder back");

        // 6. The detailed waveforms' switch.
        check(!failed.value(QStringLiteral("analysisEngine1xNotKept")).toBool(),
              "7: an Engine 2.x or later library is not said to be 1.x");
        {
            // A row the store does not hold, so there is a tick to keep.
            local::MetadataStore store;
            const auto stored = store.readAll();
            store.removeTracks({std::stoll(stored.front().sourceId)});
        }
        run.scan();
        check(controller.beatGridsAndWaveforms() && controller.detailedWaveformsOffered()
                  && controller.detailedWaveformBytes() > 0 && controller.analysisBytes() > 0,
              "6: on by default, its cost known");
        const auto recounted = [&] { return !controller.busy(); };
        run.save();  // what 5 left to keep
        run.scan();
        controller.stageAllForAdd();
        const int ticked = controller.stagedAddCount();
        check(ticked > 0, "6: something is ticked");
        check(controller.analysesToKeep() == 0, "6: nothing to keep before");
        // A grid changed on the stick: one analysis to keep, on.
        check(shiftOneBeat(dats[1]), "6: a grid shifted");
        controller.unstageAllForAdd();
        run.scan();
        controller.stageAllForAdd();
        check(controller.analysesToKeep() == 1 && controller.pendingCount() == ticked + 1,
              "6: on, the changed grid is there to keep (" + std::to_string(controller.analysesToKeep()) + ")");
        // The one box off: none of the analysis part is kept or counted.
        controller.setBeatGridsAndWaveforms(false);
        waitFor(recounted, HangLimitSeconds, "the count with the box off");
        check(!MetadataBackupController().beatGridsAndWaveforms(), "6: off is remembered");
        check(controller.analysesToKeep() == 0 && controller.cueOriginsToKeep() == 0
                  && controller.stagedAddCount() == ticked && controller.pendingCount() == ticked
                  && !controller.pendingDescriptions().join(QStringLiteral("\n")).contains(QStringLiteral("beat grids")),
              "6: off, nothing of it is pending or described, and the ticks stay");
        // A scan with the box off finds none to keep either, still offers
        // the box and knows its cost.
        controller.unstageAllForAdd();
        const qint64 detailedBefore = controller.detailedWaveformBytes();
        const qint64 analysisBefore = controller.analysisBytes();
        QStringList phases;
        const auto phaseWatch = QObject::connect(&controller, &MetadataBackupController::currentPhaseChanged,
                                                 [&] { phases << controller.currentPhase(); });
        run.scan();
        QObject::disconnect(phaseWatch);
        check(controller.detailedWaveformsOffered() && controller.analysesToKeep() == 0 && !controller.dirty()
                  && controller.detailedWaveformBytes() > 0,
              "6: a scan with the box off keeps nothing pending, the box and its cost stay");
        check(controller.detailedWaveformBytes() == detailedBefore && controller.analysisBytes() == analysisBefore,
              "6: the cost line shows the same figures with the box off ("
                  + std::to_string(controller.detailedWaveformBytes()) + " of " + std::to_string(detailedBefore) + ")");
        check(!phases.isEmpty() && !phases.contains(QStringLiteral("Comparing beat grids and waveforms")),
              "6: a scan with the box off does not read and compare the analyses");
        // A backup of the ticked rows with the box off stores no analysis.
        const int recordsBefore = records();
        const auto plan = controller.stagedAddCount();
        controller.stageAllForAdd();
        run.save();
        check(plan == 0 && records() == recordsBefore,
              "6: a backup with the box off adds no analysis record (" + std::to_string(records()) + ")");
        run.scan();
        controller.stageAllForAdd();
        controller.setBeatGridsAndWaveforms(true);
        waitFor(recounted, HangLimitSeconds, "the count with the box on");
        check(controller.beatGridsAndWaveforms() && controller.analysesToKeep() == 2 && controller.dirty(),
              "6: on again, the changed grid and the rows stored meanwhile are there to keep ("
                  + std::to_string(controller.analysesToKeep()) + ")");
        // Unstage all, the box off and on again: what the person unstaged
        // stays unstaged, and the Save count does not grow back.
        controller.unstageAllForAdd();
        const int pendingUnstaged = controller.pendingCount();
        controller.setBeatGridsAndWaveforms(false);
        waitFor(recounted, HangLimitSeconds, "the count with the box off, unstaged");
        controller.setBeatGridsAndWaveforms(true);
        waitFor(recounted, HangLimitSeconds, "the count with the box on, unstaged");
        check(controller.analysesToKeep() == 0 && controller.pendingCount() == pendingUnstaged,
              "6: unstaged by hand, off and on again keeps the analyses unstaged ("
                  + std::to_string(controller.pendingCount()) + " of " + std::to_string(pendingUnstaged) + ")");
        controller.stageAllForAdd();
        check(controller.analysesToKeep() == 2, "6: staging again brings them back ("
                                                     + std::to_string(controller.analysesToKeep()) + ")");

        // The switch cannot be stored (a folder where the settings file
        // belongs): the box keeps what is stored, nothing of the count is
        // dropped, and the person is told.
        {
            const fs::path ini = gui::pathFromQString(gui::openSeabassSettings().fileName());
            std::error_code rmEc;
            fs::remove(ini, rmEc);
            fs::create_directories(ini, rmEc);
            check(!rmEc && fs::is_directory(ini), "6: a folder stands where the settings file was");
            int changes = 0;
            const auto changeWatch = QObject::connect(&controller, &MetadataBackupController::beatGridsAndWaveformsChanged,
                                                      [&] { ++changes; });
            controller.setBeatGridsAndWaveforms(false);
            QObject::disconnect(changeWatch);
            check(controller.beatGridsAndWaveforms() && !controller.errorMessage().isEmpty() && changes >= 1,
                  "6: a switch that cannot be stored leaves the box on what is stored, with a message ("
                      + controller.errorMessage().toStdString() + ")");
            check(controller.analysesToKeep() == 2, "6: and the count of what to keep stays ("
                                                         + std::to_string(controller.analysesToKeep()) + ")");
            fs::remove_all(ini, rmEc);
            setAnalyses(true);
        }

        // 6b. A playlist picked: the Save count, the list and the backup are
        //     of its tracks only, a track counted once.
        {
            // The row 6 took out of the store is back, so that every .DAT
            // below is a stored track's.
            run.scan();
            controller.stageAllForAdd();
            if (controller.dirty()) {
                run.save();
                run.scan();
            }
            check(!controller.dirty(), "6b: nothing left before");
            // The playlists each stored .DAT's track is in.
            const std::string pioneer = pathToUtf8(root / "PIONEER");
            std::map<fs::path, std::set<std::string>> playlistsOf;
            for (const domain::Track &track : infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks()) {
                if (track.analysisFile.empty()) {
                    continue;
                }
                for (const auto &member : track.playlists) {
                    playlistsOf[local::anlzSetFile(root / "PIONEER", track.analysisFile, "DAT")].insert(member.name);
                }
            }
            // A playlist with one of two stored tracks in it, and one without.
            std::string picked;
            fs::path inside;
            fs::path outside;
            for (const fs::path &one : dats) {
                for (const std::string &name : playlistsOf[one]) {
                    for (const fs::path &other : dats) {
                        if (picked.empty() && other != one && playlistsOf[other].count(name) == 0) {
                            picked = name;
                            inside = one;
                            outside = other;
                        }
                    }
                }
            }
            check(!picked.empty(), "6b: a playlist holds one stored track and not another");
            if (!picked.empty()) {
                check(shiftOneBeat(inside), "6b: a grid shifted inside the playlist");
                check(shiftOneBeat(outside), "6b: a grid shifted outside it");
                run.scan();
                check(controller.analysesToKeep() == 2 && controller.pendingCount() == 2,
                      "6b: the whole stick: both are to keep, each counted once ("
                          + std::to_string(controller.analysesToKeep()) + ", " + std::to_string(controller.pendingCount()) + ")");
                controller.setPlaylist(QString::fromStdString(picked));
                check(controller.analysesToKeep() == 1 && controller.pendingCount() == 1,
                      "6b: the playlist: only its track is to keep, and counted ("
                          + std::to_string(controller.analysesToKeep()) + ", " + std::to_string(controller.pendingCount()) + ")");
                run.save();
                check(controller.lastRun().value(QStringLiteral("analysisTracksKept")).toInt() == 1
                          && controller.lastRun().value(QStringLiteral("analysesAdded")).toInt() >= 1,
                      "6b: the Save keeps that one and reads no other ("
                          + std::to_string(controller.lastRun().value(QStringLiteral("analysisTracksKept")).toInt()) + ")");
                check(controller.selectedPlaylist() == QString::fromStdString(picked) && controller.analysesToKeep() == 0
                          && !controller.dirty(),
                      "6b: nothing left in the playlist");
                controller.setPlaylist(QString());
                check(controller.analysesToKeep() == 1 && controller.dirty(),
                      "6b: the track outside is still to keep on the whole stick");
                run.save();
                run.scan();
                check(!controller.dirty(), "6b: and kept with the whole stick selected");
                // 6c. A track with a grid and a cue origins record both to
                //     keep is one change, not two.
                {
                    domain::CueOrigins record;
                    for (const domain::Track &track :
                         infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks()) {
                        if (!track.analysisFile.empty()
                            && local::anlzSetFile(root / "PIONEER", track.analysisFile, "DAT") == inside) {
                            record.pathKey = local::cueOriginsKeyOf(pioneer, track);
                        }
                    }
                    check(!record.pathKey.empty(), "6c: the stored track's key");
                    record.stickPath = "/" + record.pathKey;
                    domain::CueOrigin line;
                    line.library = "engine";
                    line.origin.kind = domain::CuePoint::Kind::Hot;
                    line.origin.hotCueNumber = 2;
                    line.origin.positionMs = 2000.0;
                    line.lastMs = 2030.0;
                    line.movedBy = line.lastBy = "align-cues";
                    line.firstUnix = line.lastUnix = 200;
                    record.cues.push_back(line);
                    local::StickCueOriginsStore(root).keep(record);
                    check(shiftOneBeat(inside), "6c: the grid shifted");
                    run.scan();
                    check(controller.analysesToKeep() == 1 && controller.cueOriginsToKeep() == 1
                              && controller.pendingCount() == 1,
                          "6c: one track with both is one change ("
                              + std::to_string(controller.pendingCount()) + ")");
                    run.save();
                    run.scan();
                    check(!controller.dirty(), "6c: and both kept");
                }

                // 6e. Where cue points were first, with a playlist picked: the
                //     count is the playlist's tracks', the Save keeps those only.
                {
                    const auto keepOrigin = [&](const fs::path &dat, int hot) {
                        domain::CueOrigins record;
                        for (const domain::Track &track :
                             infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readTracks()) {
                            if (!track.analysisFile.empty()
                                && local::anlzSetFile(root / "PIONEER", track.analysisFile, "DAT") == dat) {
                                record.pathKey = local::cueOriginsKeyOf(pioneer, track);
                            }
                        }
                        check(!record.pathKey.empty(), "6e: the stored track's key");
                        record.stickPath = "/" + record.pathKey;
                        domain::CueOrigin line;
                        line.library = "engine";
                        line.origin.kind = domain::CuePoint::Kind::Hot;
                        line.origin.hotCueNumber = hot;
                        line.origin.positionMs = 3000.0;
                        line.lastMs = 3030.0;
                        line.movedBy = line.lastBy = "align-cues";
                        line.firstUnix = line.lastUnix = 300;
                        record.cues.push_back(line);
                        local::StickCueOriginsStore(root).keep(record);
                    };
                    keepOrigin(inside, 3);
                    keepOrigin(outside, 4);
                    run.scan();
                    check(controller.cueOriginsToKeep() == 2 && controller.analysesToKeep() == 0
                              && controller.pendingCount() == 2,
                          "6e: the whole stick: both records are to keep ("
                              + std::to_string(controller.cueOriginsToKeep()) + ")");
                    controller.setPlaylist(QString::fromStdString(picked));
                    check(controller.cueOriginsToKeep() == 1 && controller.pendingCount() == 1,
                          "6e: the playlist: only its track's record ("
                              + std::to_string(controller.cueOriginsToKeep()) + ")");
                    run.save();
                    check(controller.lastRun().value(QStringLiteral("cueOriginsKept")).toInt() == 1
                              && controller.cueOriginsToKeep() == 0 && !controller.dirty(),
                          "6e: the Save keeps that one only");
                    controller.setPlaylist(QString());
                    check(controller.cueOriginsToKeep() == 1 && controller.dirty(),
                          "6e: the other is still to keep with the whole stick");
                    run.save();
                    run.scan();
                    check(!controller.dirty(), "6e: and kept with it");
                }

                // 6d. Rows staged outside the picked playlist: not counted, not
                //     saved, kept staged through the Save and its refresh, and
                //     counted for the guards that would drop them.
                {
                    {
                        local::MetadataStore store;
                        std::vector<std::int64_t> ids;
                        for (const auto &one : store.readAll()) {
                            ids.push_back(std::stoll(one.sourceId));
                        }
                        store.removeTracks(ids);
                    }
                    run.scan();
                    controller.stageAllForAdd();
                    const int total = controller.stagedAddCount();
                    controller.setPlaylist(QString::fromStdString(picked));
                    const int inPicked = controller.scopedProposalCount();
                    check(inPicked > 0 && inPicked < total && controller.stagedAddCount() == inPicked
                              && controller.pendingCount() == inPicked && controller.stagedAddCountAll() == total,
                          "6d: the playlist's rows are counted, not the stick's ("
                              + std::to_string(controller.pendingCount()) + " of " + std::to_string(total) + ")");
                    controller.unstageAllForAdd();
                    check(controller.stagedAddCount() == 0 && controller.stagedAddCountAll() == total - inPicked
                              && controller.pendingCount() == 0 && controller.dirty(),
                          "6d: Unstage all clears the playlist's rows only, and the rest still asks to be kept");
                    check(!controller.selectStick(QStringLiteral("/nonexistent/OTHER/PIONEER"), QStringLiteral("other"),
                                                  QStringLiteral("OTHER"))
                              && !controller.browseStore(),
                          "6d: another stick or the store is not taken over staging outside the playlist");
                    // Clear is everything, the hidden rows too.
                    controller.clearAllStaging();
                    check(controller.stagedAddCountAll() == 0 && !controller.dirty(),
                          "6d: Clear takes the rows outside the playlist as well");
                    controller.setPlaylist(QString());
                    controller.stageAllForAdd();
                    controller.setPlaylist(QString::fromStdString(picked));
                    check(controller.stagedOutsideCount() == total - inPicked && controller.pendingCount() == inPicked,
                          "6d: the rows outside are told apart from the Save's");
                    run.save();
                    // What the rescan still proposes: some copies of a saved recording
                    // outside the playlist are folded into it now, so not all of them.
                    const int outside = controller.stagedAddCountAll();
                    check(controller.selectedPlaylist() == QString::fromStdString(picked)
                              && controller.stagedAddCount() == 0 && outside > 0 && outside <= total - inPicked
                              && outside == controller.proposalCount(),
                          "6d: after the Save every row the refresh still proposes outside is still staged ("
                              + std::to_string(outside) + " of " + std::to_string(controller.proposalCount()) + ")");
                    const int storedNow = local::MetadataStore().trackCount();
                    check(storedNow > 0 && storedNow < total, "6d: and were left out of it (" + std::to_string(storedNow) + ")");
                    controller.setPlaylist(QString());
                    check(controller.stagedAddCount() == outside, "6d: counted again with the whole stick ("
                                                                    + std::to_string(controller.stagedAddCount()) + ")");
                    run.save();
                    run.scan();
                    check(!controller.dirty(), "6d: and saved with it");
                }

                // Something for 7 to keep.
                check(shiftOneBeat(outside), "6b: a grid shifted for the next case");
            }
        }

        // 7. Engine 1.x.
        std::error_code engineEc;
        fs::rename(root / "Engine Library" / "Database2", scratch / "Database2", engineEc);
        check(!engineEc, "7: the Engine library's Database2 taken away");
        std::ofstream(root / "Engine Library" / "m.db", std::ios::binary) << "an Engine 1.x database";
        run.scan();
        run.save();
        check(controller.lastRun().value(QStringLiteral("analysisEngine1xNotKept")).toBool(),
              "7: an Engine 1.x library reaches the run's result");
    }


    // 8. A save of the stick (#371): the read of it and the Save, which
    //    reads it again, wait for that save to end, however it ends. The
    //    wait ends too on Cancel, when another stick is picked, when the
    //    page closes and when the stick is pulled.
    {
        auto *registry = gui::EditSessionRegistry::instance();
        gui::LibraryEditSession *session =
            registry->openSession(registry->libraryIdForPath(gui::pathToQString(root)), QStringLiteral("FIX149"), libraryPath);
        check(session != nullptr, "8: the stick has an edit session");
        const auto holdASave = [&](bool fails) {
            saveEntered = false;
            saveGo = false;
            saveFails = fails;
            session->stage(std::make_unique<HeldSaveChange>());
            session->save();
            return waitFor([] { return saveEntered.load(); }, HangLimitSeconds, "the stick's save") && session->writing();
        };
        const auto letTheSaveGo = [&] {
            saveGo = true;
            waitFor([&] { return !session->writing(); }, HangLimitSeconds, "the stick's save to end");
            if (session->dirty()) {
                session->discard();
            }
        };
        const auto settle = [] {
            QElapsedTimer timer;
            timer.start();
            while (timer.elapsed() < 400) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            }
        };
        const QString id = QStringLiteral("library-149");
        const QString label = QStringLiteral("FIX149");

        // 8a. Read while saved: waits, then reads.
        check(holdASave(false), "8a: the stick is being saved");
        controller.discardStagingAndSelectStick(libraryPath, id, label);
        settle();
        check(controller.busy() && !controller.hasScanned() && !controller.scanCancelled(),
              "8a: the read waits for the save, and the page says it is busy");
        letTheSaveGo();
        waitFor([&] { return controller.hasScanned() || controller.scanCancelled(); }, 900, "the read after the save");
        check(controller.hasScanned(), "8a: read once the save is over: " + controller.errorMessage().toStdString());

        // 8b. A save that fails: the read still runs after it.
        check(holdASave(true), "8b: the stick is being saved");
        controller.discardStagingAndSelectStick(libraryPath, id, label);
        settle();
        check(controller.busy() && !controller.hasScanned(), "8b: the read waits");
        letTheSaveGo();
        waitFor([&] { return controller.hasScanned() || controller.scanCancelled(); }, 900, "the read after a failed save");
        check(controller.hasScanned(), "8b: read after a failed save too");

        // 8c. Cancel ends the wait, and nothing is read afterwards.
        check(holdASave(false), "8c: the stick is being saved");
        controller.discardStagingAndSelectStick(libraryPath, id, label);
        settle();
        controller.cancel();
        check(!controller.busy() && controller.scanCancelled(), "8c: Cancel ends the wait");
        letTheSaveGo();
        settle();
        check(!controller.hasScanned() && !controller.busy(), "8c: and nothing is read after the save");

        // 8d. Another stick picked meanwhile: that is the one wanted.
        check(holdASave(false), "8d: the stick is being saved");
        controller.discardStagingAndSelectStick(libraryPath, id, label);
        settle();
        controller.discardStagingAndSelectStick(QStringLiteral("/nonexistent/OTHER/PIONEER"), QStringLiteral("other"),
                                                QStringLiteral("OTHER"));
        waitFor([&] { return !controller.busy(); }, HangLimitSeconds, "the other stick's read");
        letTheSaveGo();
        settle();
        check(controller.sourceLibraryPath() == QStringLiteral("/nonexistent/OTHER/PIONEER") && !controller.hasScanned()
                  && !controller.busy(),
              "8d: the stick left is not read after its save");

        // 8e. The page closes during the wait: nothing is left behind.
        check(holdASave(false), "8e: the stick is being saved");
        {
            QPointer<MetadataBackupController> page(new MetadataBackupController);
            page->discardStagingAndSelectStick(libraryPath, id, label);
            settle();
            check(page->busy() && !page->hasScanned(), "8e: the other page's read waits");
            delete page.data();
        }
        letTheSaveGo();
        settle();
        check(true, "8e: closed during the wait, nothing runs after the save");

        // 8f. Pulled during the save: the wait ends, nothing is read.
        check(holdASave(false), "8f: the stick is being saved");
        controller.discardStagingAndSelectStick(libraryPath, id, label);
        settle();
        const fs::path away = scratch / "stick-away";
        mustHappen("8f", seabass::testing::pullStick(root, away));
        letTheSaveGo();
        waitFor([&] { return !controller.busy(); }, HangLimitSeconds, "the wait to end");
        check(!controller.hasScanned() && controller.scanCancelled(), "8f: nothing read from a stick that is gone");
        mustHappen("8f", seabass::testing::putStickBack(away, root));

        // 8g. The Save reads the stick again: it waits too.
        {
            local::MetadataStore store;
            const auto all = store.readAll();
            check(!all.empty(), "8g: the store has rows");
            if (!all.empty()) {
                store.removeTracks({std::stoll(all.front().sourceId)});
            }
        }
        run.scan();
        controller.stageAllForAdd();
        check(controller.pendingCount() > 0, "8g: a row to back up");
        const int before = local::MetadataStore().trackCount();
        check(holdASave(false), "8g: the stick is being saved");
        bool completed = false;
        const auto connection =
            QObject::connect(&controller, &MetadataBackupController::saveCompleted, [&] { completed = true; });
        controller.save();
        settle();
        check(controller.busy() && !completed && controller.lastRun().isEmpty()
                  && local::MetadataStore().trackCount() == before,
              "8g: the Save waits for the stick's save, nothing stored yet");
        letTheSaveGo();
        waitFor([&] { return completed && !controller.busy(); }, 900, "the Save after the stick's save");
        QObject::disconnect(connection);
        const QVariantMap stored = controller.lastRun();
        const int written = stored.value(QStringLiteral("tracksAdded")).toInt() + stored.value(QStringLiteral("tracksUpdated")).toInt();
        check(written > 0 && controller.errorMessage().isEmpty(),
              "8g: then the Save runs and stores (" + std::to_string(written) + " rows added or updated: "
                  + controller.errorMessage().toStdString() + ")");
        registry->closeSession(session->libraryId());
    }

    // 9. The other way round (#371): a save of the stick that starts while
    //    the page reads it stops the read, which runs again after it; while
    //    the Save reads the stick, a save of it is refused, and the mark
    //    that refuses it goes however the Save ends, and with the page,
    //    but never while the Save's worker still reads. And a Save that
    //    waited and did not run says so.
    {
        auto *registry = gui::EditSessionRegistry::instance();
        gui::LibraryEditSession *session =
            registry->openSession(registry->libraryIdForPath(gui::pathToQString(root)), QStringLiteral("FIX149"), libraryPath);
        check(session != nullptr, "9: the stick has an edit session");
        const QString stickRoot = gui::pathToQString(root);
        const auto holdASave = [&](bool fails) {
            saveEntered = false;
            saveGo = false;
            saveFails = fails;
            session->stage(std::make_unique<HeldSaveChange>());
            session->save();
            return waitFor([] { return saveEntered.load(); }, HangLimitSeconds, "the stick's save") && session->writing();
        };
        const auto letTheSaveGo = [&] {
            saveGo = true;
            waitFor([&] { return !session->writing(); }, HangLimitSeconds, "the stick's save to end");
            if (session->dirty()) {
                session->discard();
            }
        };
        const auto settle = [] {
            QElapsedTimer timer;
            timer.start();
            while (timer.elapsed() < 400) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            }
        };
        const QString id = QStringLiteral("library-149");
        const QString label = QStringLiteral("FIX149");

        // 9a. A scan running when the stick's save starts.
        controller.discardStagingAndSelectStick(libraryPath, id, label);
        check(controller.busy() && !controller.hasScanned(), "9a: the stick is being read");
        check(holdASave(false), "9a: a save of it starts meanwhile");
        settle();
        check(controller.busy() && !controller.hasScanned() && !controller.scanCancelled(),
              "9a: the read stops, nothing of it lands, the page stays busy");
        letTheSaveGo();
        waitFor([&] { return controller.hasScanned() || controller.scanCancelled(); }, 900, "the read again");
        check(controller.hasScanned(), "9a: read again once the save is over");

        // 9b. The count of what there is to keep, running when the save starts.
        if (controller.detailedWaveformsOffered()) {
            controller.setBeatGridsAndWaveforms(false);
            controller.setBeatGridsAndWaveforms(true);
            check(controller.busy(), "9b: the count runs");
            check(holdASave(false), "9b: a save of the stick starts meanwhile");
            settle();
            check(controller.busy(), "9b: the count waits for the save");
            letTheSaveGo();
            waitFor([&] { return !controller.busy(); }, HangLimitSeconds, "the count again");
            check(!controller.busy(), "9b: counted once the save is over");
        }

        // A Save held in its worker until let go; `throws` fails it there.
        std::atomic<bool> storeEntered{false};
        std::atomic<bool> storeGo{false};
        std::atomic<bool> storeThrows{false};
        MetadataBackupController::setStoreGateForTesting([&] {
            storeEntered = true;
            while (!storeGo) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (storeThrows) {
                throw std::runtime_error("the test store fails");
            }
        });
        const auto stageOne = [&](MetadataBackupController &page) {
            {
                local::MetadataStore store;
                const auto all = store.readAll();
                if (!all.empty()) {
                    store.removeTracks({std::stoll(all.front().sourceId)});
                }
            }
            page.discardStagingAndSelectStick(libraryPath, id, label);
            waitFor([&] { return page.hasScanned() || page.scanCancelled(); }, 900, "the scan");
            page.stageAllForAdd();
            return page.pendingCount() > 0;
        };
        const auto startHeldStore = [&](MetadataBackupController &page, bool throws) {
            storeEntered = false;
            storeGo = false;
            storeThrows = throws;
            page.save();
            return waitFor([&] { return storeEntered.load(); }, HangLimitSeconds, "the Save's worker");
        };
        const auto markGone = [&] {
            return waitFor([&] { return registry->libraryReadRefusal(stickRoot).isEmpty(); }, HangLimitSeconds, "the mark to go");
        };

        // 9c. While the Save reads the stick, a save of it is refused.
        check(stageOne(controller), "9c: a row to back up");
        check(startHeldStore(controller, false), "9c: the Save reads the stick");
        session->stage(std::make_unique<HeldSaveChange>());
        QVariantMap refused;
        const auto connection = QObject::connect(session, &gui::LibraryEditSession::saveFinished,
                                                 [&](const QVariantMap &summary) { refused = summary; });
        session->save();
        settle();
        QObject::disconnect(connection);
        const QString expected = QStringLiteral(
            "Not saved: Seabass is backing up the metadata of FIX149 to this computer right now, and a write to "
            "FIX149 now would mix the stick before and after in that backup. Nothing was written: save again when "
            "the backup is done, or press Cancel on the Metadata Backup page first.");
        check(refused.value(QStringLiteral("error")).toString() == expected && !session->writing()
                  && session->pendingCount() == 1,
              "9c: the stick's save is refused, its change stays staged: "
                  + refused.value(QStringLiteral("error")).toString().toStdString());
        storeGo = true;
        waitFor([&] { return !controller.busy(); }, 900, "the Save");
        check(markGone(), "9c: after a whole Save the stick may be saved");
        saveGo = true;
        session->save();
        waitFor([&] { return !session->writing(); }, HangLimitSeconds, "the stick's save");
        check(session->pendingCount() == 0, "9c: and its change is saved");

        // 9d. A Save that fails lets go of the mark.
        check(stageOne(controller), "9d: a row to back up");
        check(startHeldStore(controller, true), "9d: the Save reads the stick");
        check(!registry->libraryReadRefusal(stickRoot).isEmpty(), "9d: marked while it reads");
        storeGo = true;
        waitFor([&] { return !controller.busy(); }, 900, "the failing Save");
        check(!controller.errorMessage().isEmpty() && markGone(), "9d: failed, the mark goes");

        // 9e. Cancel.
        check(stageOne(controller), "9e: a row to back up");
        check(startHeldStore(controller, false), "9e: the Save reads the stick");
        controller.cancel();
        settle();
        check(!registry->libraryReadRefusal(stickRoot).isEmpty(), "9e: Cancel pressed, the worker still runs: marked");
        storeGo = true;
        waitFor([&] { return !controller.busy(); }, 900, "the cancelled Save");
        check(markGone(), "9e: cancelled, the mark goes once the worker is done");

        // 9f. Pulled during the Save.
        check(stageOne(controller), "9f: a row to back up");
        check(startHeldStore(controller, false), "9f: the Save reads the stick");
        const fs::path away = scratch / "stick-away-9";
        mustHappen("9f", seabass::testing::pullStick(root, away));
        storeGo = true;
        waitFor([&] { return !controller.busy(); }, 900, "the Save on a stick that went");
        check(markGone(), "9f: the mark goes");
        mustHappen("9f", seabass::testing::putStickBack(away, root));

        // 9g. The page closes during the Save: the mark lasts until the
        //     worker is done, which the page's going waits for.
        {
            auto *page = new MetadataBackupController;
            check(stageOne(*page), "9g: a row to back up");
            check(startHeldStore(*page, false), "9g: the Save reads the stick");
            std::thread letGo([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                check(!registry->libraryReadRefusal(stickRoot).isEmpty(), "9g: marked while the worker reads");
                storeGo = true;
            });
            delete page;
            letGo.join();
            check(markGone(), "9g: the page gone and its worker done, the mark goes");
        }
        MetadataBackupController::setStoreGateForTesting({});

        // 9h. A Save waiting for a save of a stick that is pulled says so,
        //     and keeps what was picked.
        check(stageOne(controller), "9h: a row to back up");
        const int picked = controller.pendingCount();
        check(holdASave(false), "9h: the stick is being saved");
        controller.save();
        settle();
        check(controller.busy(), "9h: the Save waits");
        mustHappen("9h", seabass::testing::pullStick(root, away));
        letTheSaveGo();
        waitFor([&] { return !controller.busy(); }, HangLimitSeconds, "the wait to end");
        check(controller.errorMessage()
                  == QStringLiteral("Nothing was backed up: USB Stick FIX149 was taken out while the Save waited for a "
                                    "save of it to finish. What you picked stays picked: put the stick back and press "
                                    "Save again."),
              "9h: the page says what happened and what next: " + controller.errorMessage().toStdString());
        check(controller.pendingCount() == picked, "9h: what was picked stays picked");
        mustHappen("9h", seabass::testing::putStickBack(away, root));

        // 9k. The same when the Save waits for its second read: the save it
        //     waited for is over, the stick is read again, a second save of
        //     it starts, and then it is pulled. The picks went with the
        //     read that was under way, so the page does not say they stay.
        check(stageOne(controller), "9k: a row to back up");
        check(holdASave(false), "9k: the stick is being saved");
        controller.save();
        settle();
        check(controller.busy(), "9k: the Save waits");
        letTheSaveGo();
        check(controller.busy() && !controller.hasScanned(), "9k: the stick is read again for the Save");
        check(holdASave(false), "9k: a second save of the stick starts meanwhile");
        settle();
        check(controller.busy() && !controller.hasScanned(), "9k: the read waits, and the Save with it");
        mustHappen("9k", seabass::testing::pullStick(root, away));
        letTheSaveGo();
        waitFor([&] { return !controller.busy(); }, HangLimitSeconds, "the wait to end");
        check(controller.errorMessage()
                  == QStringLiteral("Nothing was backed up: USB Stick FIX149 was taken out while the Save waited for a "
                                    "save of it to finish. Put the stick back, pick it again and press Save."),
              "9k: the page says the Save did not run: \"" + controller.errorMessage().toStdString() + "\"");
        mustHappen("9k", seabass::testing::putStickBack(away, root));

        // 9i. A Save waiting while another stick is picked says so; and
        //     while the backups on this computer are opened (9j).
        const fs::path second = scratch / "stick2";
        std::error_code copyEc;
        testing::copyPioneerFixture(fixture / "rekordbox", second / "PIONEER", copyEc);
        check(!copyEc, "9i: a second stick");
        check(stageOne(controller), "9i: a row to back up");
        check(holdASave(false), "9i: the stick is being saved");
        controller.save();
        settle();
        check(controller.busy(), "9i: the Save waits");
        controller.discardStagingAndSelectStick(gui::pathToQString(second / "PIONEER"), QStringLiteral("second"),
                                                QStringLiteral("SECOND"));
        check(controller.errorMessage()
                  == QStringLiteral("Nothing was backed up from USB Stick FIX149: another stick was picked while the "
                                    "Save waited for a save of it to finish. Pick it again to back it up."),
              "9i: the page says the Save did not run: " + controller.errorMessage().toStdString());
        waitFor([&] { return !controller.busy(); }, 900, "the other stick's read");
        letTheSaveGo();
        check(stageOne(controller), "9j: a row to back up");
        check(holdASave(false), "9j: the stick is being saved");
        controller.save();
        settle();
        controller.discardStagingAndBrowseStore();
        check(controller.errorMessage().startsWith(QStringLiteral("Nothing was backed up from USB Stick FIX149: the "
                                                                  "backups on this computer were opened")),
              "9j: the page says the Save did not run: " + controller.errorMessage().toStdString());
        letTheSaveGo();
        registry->closeSession(session->libraryId());
    }

    // 10. A Save that waited for a save of the stick reads the stick again
    //     first (S1): what that save changed is stored, under the date of
    //     the stick after it, and the next backup misses nothing.
    {
        std::error_code engineEc;
        fs::remove(root / "Engine Library" / "m.db", engineEc);
        fs::rename(scratch / "Database2", root / "Engine Library" / "Database2", engineEc);
        const fs::path db = root / "Engine Library" / "Database2" / "m.db";
        check(!engineEc && fs::exists(db), "10: the Engine library is back");
        check(setEngineComment(db, "Before the stick's save"), "10: a comment on the stick");
        {
            local::MetadataStore store;
            std::vector<std::int64_t> ids;
            for (const auto &one : store.readAll()) {
                ids.push_back(std::stoll(one.sourceId));
            }
            store.removeTracks(ids);
        }
        auto *registry = gui::EditSessionRegistry::instance();
        gui::LibraryEditSession *session =
            registry->openSession(registry->libraryIdForPath(gui::pathToQString(root)), QStringLiteral("FIX149"), libraryPath,
                                  gui::pathToQString(root / "Engine Library"));
        check(session != nullptr, "10: the stick has an edit session");
        run.scan();
        controller.stageAllForAdd();
        check(controller.pendingCount() > 0, "10: everything to back up");
        saveEntered = false;
        saveGo = false;
        session->stage(std::make_unique<CommentSaveChange>(db));
        session->save();
        check(waitFor([] { return saveEntered.load(); }, HangLimitSeconds, "the stick's save") && session->writing(),
              "10: the stick's save changes the comment");
        bool completed = false;
        const auto connection =
            QObject::connect(&controller, &MetadataBackupController::saveCompleted, [&] { completed = true; });
        controller.save();
        check(controller.busy() && !completed, "10: the Save waits");
        saveGo = true;
        waitFor([&] { return !session->writing(); }, HangLimitSeconds, "the stick's save to end");
        waitFor([&] { return completed && !controller.busy(); }, 900, "the Save after the stick's save");
        QObject::disconnect(connection);
        const auto stored = [] {
            int moved = 0;
            int before = 0;
            for (const auto &one : local::MetadataStore().readAll()) {
                moved += one.comment == "Moved by the stick's save" ? 1 : 0;
                before += one.comment == "Before the stick's save" ? 1 : 0;
            }
            return std::make_pair(moved, before);
        };
        check(stored().first == 1 && stored().second == 0,
              "10: what the stick's save changed is in the store (" + std::to_string(stored().first) + " new, "
                  + std::to_string(stored().second) + " old)");
        run.scan();
        check(controller.proposalCount() == 0,
              "10: and the next backup misses nothing (" + std::to_string(controller.proposalCount()) + " offered)");
        registry->closeSession(session->libraryId());
    }

    // 11. One Engine row without a sample rate, its file not on the stick:
    //     row 17, pad 1 at sample 435487.5, given a name no other track has.
    {
        const fs::path engine = root / "Engine Library";
        seabass::testing::giveRowsASampleRate(engine);
        {
            sqlite3 *db = nullptr;
            const bool ok = sqlite3_open(pathToUtf8(engine / "Database2" / "m.db").c_str(), &db) == SQLITE_OK
                && sqlite3_exec(db,
                                "UPDATE PerformanceData SET trackData = NULL WHERE trackId = 17;"
                                "UPDATE Track SET title = 'Unplaced', artist = 'Artist 437', filename = 'unplaced437.mp3',"
                                " path = 'Contents/unplaced437.mp3' WHERE id = 17;",
                                nullptr, nullptr, nullptr)
                    == SQLITE_OK;
            check(ok, "11: a row without a sample rate: " + std::string(sqlite3_errmsg(db)));
            sqlite3_close(db);
        }
        const fs::path audio = engine / "Contents" / "unplaced437.mp3";
        const auto storedAt = []() -> std::string {
            for (const auto &one : local::MetadataStore().readAll()) {
                if (one.title == "Unplaced") {
                    return one.cues.empty() ? "no cues" : std::to_string(one.cues.size()) + " at " + std::to_string(one.cues[0].positionMs);
                }
            }
            return "no track";
        };
        const auto saveAll = [&] {
            controller.stageAllForAdd();
            if (controller.dirty()) {
                run.save();
            }
        };
        // The files are not looked at again within a window of the look
        // before: a scan begun after it has to see them as they are.
        const auto scanUntil = [&](bool noted) {
            QElapsedTimer timer;
            timer.start();
            qint64 begun = 0;
            do {
                begun = timer.elapsed();
                run.scan();
            } while (controller.unreadCuesNote().isEmpty() == noted
                     && begun <= gui::LibraryCatalogCache::analysisCheckWindow().count());
            check(controller.unreadCuesNote().isEmpty() != noted,
                  "11: the page's note: \"" + controller.unreadCuesNote().toStdString() + "\"");
        };

        scanUntil(true);
        check(controller.unreadCuesNote()
                  == QStringLiteral("Seabass could not tell the sample rate of 1 track, so its Engine cue points are not "
                                    "backed up this time: Unplaced. Check that the track's file is on the stick and plays, "
                                    "then back up again. If this note comes back, have your player or Engine DJ analyse "
                                    "the track first."),
              "11: the page names the track and says what to do: " + controller.unreadCuesNote().toStdString());
        saveAll();
        check(storedAt() == "no cues", "11: the track is stored, its cues at a guess are not: " + storedAt());

        seabass::testing::writeFileAtRate(audio, 48000);
        scanUntil(false);
        saveAll();
        const std::string right = "1 at " + std::to_string(435487.5 / 48.0);
        check(storedAt() == right, "11: the file back on the stick, the cue is stored where it is: " + storedAt());

        std::error_code gone;
        fs::remove(audio, gone);
        check(!gone, "11: the file taken away again");
        scanUntil(true);
        check(controller.unreadCuesNote().contains(QStringLiteral("Unplaced. The backup keeps the cue points it already has for it. Check")),
              "11: with cues in the backup, the page says they stay: " + controller.unreadCuesNote().toStdString());
        saveAll();
        check(storedAt() == right, "11: and what the backup has stays: " + storedAt());

        // More of them, beside a track whose cues are damaged: each is named
        // once, with its own reason.
        domain::MetadataBackupPlan plan;
        const auto unread = [](const char *title, const char *id, bool guess) {
            domain::Track track;
            track.title = title;
            track.format = "rekordbox";
            track.catalogRows = {domain::CatalogRowRef{"rekordbox", "1"}, domain::CatalogRowRef{"engine", id}};
            track.catalogRows[guess ? 1 : 0].cuesDamaged = true;
            return track;
        };
        plan.cuesKept = {unread("Eins", "1", true), unread("Zwei", "2", true), unread("Drei", "3", false)};
        for (const char *id : {"1", "2"}) {
            domain::Track row;
            row.title = std::string(id) == "1" ? "Eins" : "Zwei";
            row.format = "engine";
            row.sourceId = id;
            plan.cuesAtAGuess.push_back(row);
        }
        const QString said = gui::unreadCuesText(plan);
        check(said
                  == QStringLiteral("Some cues of 1 track could not be read, so the backup keeps the cues it has for it: Drei. "
                                    "Seabass could not tell the sample rate of 2 tracks, so their Engine cue points are not "
                                    "backed up this time: Eins, Zwei. The backup keeps the cue points it already has for them. "
                                    "Check that their files are on the stick and play, then back up again. If this note "
                                    "comes back, have your player or Engine DJ analyse the tracks first."),
              "11: two of them, and a damaged one: " + said.toStdString());
    }
    // 12.
    {
        controller.clearAllStaging();
        const auto offered = [](const char *title, bool replaces) {
            domain::MetadataBackupProposal p;
            p.stickTrack.title = title;
            p.stickTrack.sourceId = title;
            p.storedId = title;
            p.ratingOffered = true;
            if (replaces) {
                p.ratingConflict = true;
                p.replaced.rating = 4;
                p.replaced.conflict = true;
            }
            return p;
        };
        QStringList said;
        const auto feedback = QObject::connect(&controller, &MetadataBackupController::actionFeedback,
                                               [&](const QString &message, bool isError) {
                                                   said << (isError ? QStringLiteral("error: ") : QString()) + message;
                                               });
        controller.proposals()->setProposals({offered("Eins", false), offered("Zwei", true)});
        controller.stageAllForAdd();
        check(controller.stagedAddCount() == 1
                  && said
                      == QStringList{QStringLiteral(
                          "1 track was left as it is: backing it up would replace cues, their names, a rating or a comment "
                          "in the backup that may come from another stick or be newer. Tick it by hand to back it up.")},
              "12: one left, and said: " + said.join(QStringLiteral(" | ")).toStdString());
        said.clear();
        controller.toggleStagedForAdd(1);
        controller.stageAllForAdd();
        check(controller.stagedAddCount() == 2 && said.isEmpty(),
              "12: ticked by hand it stays, and nothing is said: " + said.join(QStringLiteral(" | ")).toStdString());
        controller.proposals()->setProposals({offered("Eins", true), offered("Zwei", true)});
        controller.stageAllForAdd();
        check(controller.stagedAddCount() == 0
                  && said
                      == QStringList{QStringLiteral(
                          "2 tracks were left as they are: backing them up would replace cues, their names, ratings or "
                          "comments in the backup that may come from another stick or be newer. Tick them by hand to back them up.")},
              "12: both left, and said: " + said.join(QStringLiteral(" | ")).toStdString());
        QObject::disconnect(feedback);
        controller.proposals()->clear();
    }

    // 13. The comment of the first Engine row, each time a minute newer.
    {
        const fs::path db = root / "Engine Library" / "Database2" / "m.db";
        const auto standsIn = [](const char *id) {
            gui::EditSessionRegistry::setStickIdentityProbeForTesting(
                [id](const QString &) { return gui::EditSessionRegistry::ProbedIdentity{QString::fromLatin1(id), true}; });
        };
        // What the cases before stored was backed up long ago: by more than a
        // time zone older than what the stick has from here on.
        {
            sqlite3 *handle = nullptr;
            const bool aged = sqlite3_open(pathToUtf8(local::MetadataStore::defaultDatabasePath()).c_str(), &handle) == SQLITE_OK
                && sqlite3_exec(handle, "DELETE FROM field_dates; UPDATE tracks SET authored_at = '2025-06-01T00:00:00Z';", nullptr,
                                nullptr, nullptr)
                    == SQLITE_OK;
            sqlite3_close(handle);
            check(aged, "13: what is in the backup is of last year");
        }
        auto at = fs::file_time_type::clock::now() + std::chrono::hours(1);
        const auto comments = [&](const char *comment) {
            check(setEngineComment(db, comment), "13: the comment on the stick");
            at += std::chrono::minutes(1);
            std::error_code timeEc;
            fs::last_write_time(db, at, timeEc);
            check(!timeEc, "13: and its date");
            run.scan();
            check(controller.proposalCount() == 1,
                  std::string("13: offered: ") + comment + " (" + std::to_string(controller.proposalCount()) + ")");
            controller.stageAllForAdd();
        };
        const auto kept = [](const std::string &comment) {
            const auto rows = local::MetadataStore().readAll();
            return std::any_of(rows.begin(), rows.end(), [&](const domain::Track &row) { return row.comment == comment; });
        };
        run.scan();
        controller.stageAllForAdd();
        if (controller.dirty()) {
            run.save();
        }

        // What is there was backed up without knowing from which stick.
        standsIn("stick-460-a");
        comments("Eins");
        check(controller.stagedAddCount() == 0, "13: of unknown origin, left");
        controller.toggleStagedForAdd(0);
        run.save();
        check(kept("Eins"), "13: ticked by hand, it is taken");
        comments("Zwei");
        check(controller.stagedAddCount() == 1, "13: this stick's own, taken by Select All");
        run.save();
        check(kept("Zwei") && !kept("Eins"), "13: and backed up");
        standsIn("stick-460-b");
        comments("Drei");
        check(controller.stagedAddCount() == 0, "13: another stick's, left");
        controller.clearAllStaging();

        // 14. Another window's backup of another stick, ten seconds after the
        // date this stick has now.
        standsIn("stick-460-c");
        comments("Vier");
        controller.toggleStagedForAdd(0);
        run.save();
        check(kept("Vier"), "14: this stick's own comment in the backup");
        const auto otherWindow = [&](const char *comment) {
            domain::Track row = controller.proposals()->proposals().at(0).stickTrack;
            row.comment = comment;
            local::MetadataSource other;
            other.stickRoot = root;
            other.strongId = other.libraryId = "stick-460-d";
            other.stickLabel = "OTHER";
            other.catalogModifiedAt = gui::catalogsLastModified(libraryPath.toStdString()) + 10;
            local::MetadataStore().store({row}, other, application::NullProgressReporter::instance(),
                                         application::CancellationToken::none());
            check(kept(comment), std::string("14: the other window's: ") + comment);
        };
        bool completed = false;
        bool leftWork = false;
        const auto done = QObject::connect(&controller, &MetadataBackupController::saveCompleted, [&] { completed = true; });
        const auto left = QObject::connect(&controller, &MetadataBackupController::saveLeftWork, [&] { leftWork = true; });

        // 14a. While the Save waits.
        comments("Fuenf");
        check(controller.stagedAddCount() == 1, "14a: this stick's own, ticked by Select All");
        auto *registry = gui::EditSessionRegistry::instance();
        gui::LibraryEditSession *session =
            registry->openSession(registry->libraryIdForPath(gui::pathToQString(root)), QStringLiteral("FIX149"), libraryPath,
                                  gui::pathToQString(root / "Engine Library"));
        check(session != nullptr, "14a: the stick has an edit session");
        saveEntered = false;
        saveGo = false;
        at += std::chrono::minutes(1);
        session->stage(std::make_unique<CommentSaveChange>(db, at));
        otherWindow("Von D");
        session->save();
        check(waitFor([] { return saveEntered.load(); }, HangLimitSeconds, "the stick's save"), "14a: the stick is being saved");
        controller.save();
        check(controller.busy(), "14a: the Save waits");
        saveGo = true;
        waitFor([&] { return !session->writing(); }, HangLimitSeconds, "the stick's save to end");
        waitFor([&] { return (leftWork || completed) && !controller.busy(); }, 900, "the read after the stick's save");
        check(!completed && kept("Von D"), "14a: nothing is backed up");
        check(controller.proposalCount() == 1 && controller.stagedAddCount() == 0, "14a: the track is offered and not ticked");
        check(controller.errorMessage()
                  == QStringLiteral("The stick or the backup changed while the Save waited for a save of the stick: one of the "
                                    "tracks you picked would now replace something in the backup that may come from another "
                                    "stick or be newer, and is no longer ticked. Nothing was backed up yet: check the list and press "
                                    "Save again."),
              "14a: and said: " + controller.errorMessage().toStdString());
        registry->closeSession(session->libraryId());

        // 14b. Ticked for that comment, and another one there as it writes.
        comments("Sechs");
        controller.toggleStagedForAdd(0);
        otherWindow("Von D, neuer");
        at += std::chrono::minutes(1);
        std::error_code laterEc;
        fs::last_write_time(db, at, laterEc);
        check(!laterEc, "14b: the stick is newer still");
        completed = leftWork = false;
        controller.save();
        waitFor([&] { return (leftWork || completed) && !controller.busy(); }, 900, "the Save and the read after it");
        check(!completed && kept("Von D, neuer") && !kept("Sechs"), "14b: the track is left");
        const QVariantMap ran = controller.lastRun();
        check(ran.value(QStringLiteral("tracksLeftAloneCount")).toInt() == 1
                  && ran.value(QStringLiteral("tracksLeftAlone")).toStringList().size() == 1
                  && ran.value(QStringLiteral("tracksUpdated")).toInt() == 0,
              "14b: and counted");
        check(controller.proposalCount() == 1 && controller.stagedAddCount() == 0, "14b: the list has it, not ticked");
        controller.toggleStagedForAdd(0);
        run.save();
        check(kept("Sechs"), "14b: ticked again, it is taken");
        QObject::disconnect(done);
        QObject::disconnect(left);

        // 15. A new store, by the id the page has for the stick, which is
        // not of the shape that is only a name and a size.
        {
            testing::detail::setPathEnv("SEABASS_HOME", scratch / "home-15");
            const fs::path storePath = local::MetadataStore::defaultDatabasePath();
            check(!fs::exists(storePath), "15: no store yet");
            standsIn("library-fx149");
            run.libraryId = QStringLiteral("library-fx149");
            // The fixture's Engine paths name no file of rekordbox's, so its
            // songs are on the stick twice. By name and length two such are one
            // recording, listed once, and a comment only Engine's has waits for
            // the other. Without a length each has a row of its own.
            const auto inEngine = [&](const char *sql) {
                sqlite3 *database = nullptr;
                const bool done = sqlite3_open(pathToUtf8(db).c_str(), &database) == SQLITE_OK
                    && sqlite3_exec(database, sql, nullptr, nullptr, nullptr) == SQLITE_OK && sqlite3_changes(database) > 0;
                sqlite3_close(database);
                return done;
            };
            check(inEngine("UPDATE Track SET length = NULL WHERE length > 0;"), "15: no two files are one recording");
            const auto everyComment = [&](const char *comment) {
                check(setEngineComment(db, comment, true), "15: the comments on the stick");
                at += std::chrono::minutes(1);
                std::error_code timeEc;
                fs::last_write_time(db, at, timeEc);
                check(!timeEc, "15: and their date");
                run.scan();
            };
            QStringList said;
            const auto feedback = QObject::connect(&controller, &MetadataBackupController::actionFeedback,
                                                   [&](const QString &message, bool) { said << message; });
            for (const char *comment : {"Mai", "Juni", "Juli"}) {
                everyComment(comment);
                controller.stageAllForAdd();
                run.save();
            }
            // As an older Seabass leaves it: no table, each row stored again.
            sqlite3 *handle = nullptr;
            const bool older = sqlite3_open(pathToUtf8(storePath).c_str(), &handle) == SQLITE_OK
                && sqlite3_exec(handle, "DROP TABLE field_sources; UPDATE tracks SET first_seen = '2025-01-01T00:00:00Z';",
                                nullptr, nullptr, nullptr)
                    == SQLITE_OK;
            sqlite3_close(handle);
            check(older, "15: the store is an older Seabass's");

            said.clear();
            everyComment("August");
            const auto &offered = controller.proposals()->proposals();
            const auto replacing = std::count_if(offered.begin(), offered.end(), [](const auto &p) {
                return p.replaced.comment == "Juli";
            });
            check(replacing > 1, "15: comments in the backup are replaced: " + std::to_string(replacing));
            controller.stageAllForAdd();
            check(controller.stagedAddCount() == controller.proposalCount() && said.isEmpty(),
                  "15: Select All takes every one: " + std::to_string(controller.stagedAddCount()) + " of "
                      + std::to_string(controller.proposalCount()) + ", " + said.join(QStringLiteral(" | ")).toStdString());
            run.save();
            check(kept("August") && !kept("Juli"), "15: and they are backed up");

            // 16. An evening on a player without a clock (#658): it dates the
            // library 1 January 2017. The comment is listed for the person to
            // decide, and not left out as an old one.
            said.clear();
            check(setEngineComment(db, "Im Club"), "16: a comment on the stick");
            std::error_code clubEc;
            fs::last_write_time(db, infrastructure::stick_backup::fromUnixSeconds(1'483'243'200), clubEc);
            check(!clubEc && gui::catalogsLastModified(libraryPath.toStdString()) == 0, "16: its date says nothing");
            run.scan();
            check(controller.proposalCount() == 1 && controller.proposals()->proposals().at(0).commentOffered,
                  "16: the track is listed (" + std::to_string(controller.proposalCount()) + ")");
            controller.stageAllForAdd();
            check(controller.stagedAddCount() == 0 && said.size() == 1, "16: Select All leaves it, and says so");
            auto *list = controller.proposals();
            const QString note = list->data(list->index(0), gui::BackupProposalListModel::ReplacesNoteRole).toString();
            check(note.endsWith(QStringLiteral("Seabass can't tell which is newer: compare the two before you tick this track.")),
                  "16: the row says why: " + note.toStdString());
            controller.toggleStagedForAdd(0);
            run.save();
            check(kept("Im Club") && kept("August"), "16: ticked by hand, it is backed up, and the others are as they were");
            run.scan();
            check(controller.proposalCount() == 0, "16: and is not listed again");

            // 17. A cue moved on a player that saves it to the analysis files
            // alone (#658), and a later one in the backup.
            said.clear();
            testing::dateLibraryBack(root);
            const std::int64_t libraryAt = gui::catalogsLastModified(libraryPath.toStdString());
            const auto tracks = tracksOf(root, /*withCues=*/true);
            std::int64_t rowId = 0;
            fs::path dat;
            std::string named;
            {
                local::MetadataSource source;
                source.stickRoot = root;
                source.wholeStick = tracks;
                const auto rowIds = local::MetadataStore().rowIdsFor(tracks, source);
                for (std::size_t i = 0; i < tracks.size() && rowId == 0; ++i) {
                    for (const auto &row : tracks[i].catalogRows) {
                        std::error_code datEc;
                        if (rowIds[i] != 0 && row.format == local::AnalysisLibraryRekordbox && !row.analysisFile.empty()
                            && !tracks[i].cues.empty() && domain::cueSetsEqual(row.cues, tracks[i].cues, 1.0)
                            && std::count(rowIds.begin(), rowIds.end(), rowIds[i]) == 1
                            && fs::is_regular_file(local::anlzSetFile(root / "PIONEER", row.analysisFile, "DAT"), datEc)) {
                            rowId = rowIds[i];
                            dat = local::anlzSetFile(root / "PIONEER", row.analysisFile, "DAT");
                            named = tracks[i].filePath;
                        }
                    }
                }
            }
            check(rowId != 0 && libraryAt > 0, "17: a track with rekordbox's cues, on a stick of known date");
            if (rowId == 0) {
                return 1;  // no file to date below
            }
            const auto inStore = [&](const std::string &sql) {
                const bool ok = sqlite3_open(pathToUtf8(storePath).c_str(), &handle) == SQLITE_OK
                    && sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
                sqlite3_close(handle);
                return ok;
            };
            // Backed up from another stick an hour ago, five seconds further on.
            check(inStore("DELETE FROM field_dates WHERE track_id = " + std::to_string(rowId)
                        + "; UPDATE tracks SET authored_at = strftime('%Y-%m-%dT%H:%M:%SZ', 'now', '-1 hour') WHERE id = "
                        + std::to_string(rowId)
                        + "; UPDATE cues SET position_ms = position_ms + 5000, loop_end_ms = loop_end_ms + 5000 WHERE rowid = "
                          "(SELECT min(rowid) FROM cues WHERE track_id = "
                        + std::to_string(rowId) + ");"),
                  "17: a later cue in the backup");
            fs::path ext = dat;
            ext.replace_extension(".EXT");
            std::error_code extEc;
            for (const fs::path &file : {dat, ext}) {
                if (fs::exists(file, extEc)) {
                    testing::ownAnalysisFile(file);
                    fs::last_write_time(file, infrastructure::stick_backup::fromUnixSeconds(libraryAt - 3600));
                }
            }
            const auto listed = [&] {
                const auto &all = controller.proposals()->proposals();
                return std::count_if(all.begin(), all.end(), [&](const auto &p) {
                    return p.stickTrack.filePath == named && p.cuesOffered && p.replaced.orderUnknown;
                });
            };
            run.scan();
            check(listed() == 0, "17: the backup is newer: the cues are not listed");
            fs::last_write_time(dat, infrastructure::stick_backup::fromUnixSeconds(libraryAt + 3600));
            run.scan();
            check(listed() == 1, "17: with an analysis file newer than the library they are");
            controller.stageAllForAdd();
            for (int at = 0; at < controller.proposalCount(); ++at) {
                if (controller.proposals()->proposals().at(at).stickTrack.filePath == named) {
                    controller.toggleStagedForAdd(at);
                }
            }
            run.save();
            check(controller.lastRun().value(QStringLiteral("tracksLeftAloneCount")).toInt() == 0, "17: ticked, the Save takes it");
            run.scan();
            check(listed() == 0, "17: and it is not listed again");
            QObject::disconnect(feedback);

            // 18. A new store, and every playlist of Engine's under a name of
            // its own, so that the tracks have ones only Engine knows.
            testing::detail::setPathEnv("SEABASS_HOME", scratch / "home-18");
            const fs::path newStorePath = local::MetadataStore::defaultDatabasePath();
            check(newStorePath != storePath && !fs::exists(newStorePath), "18: no store yet");
            check(inEngine("UPDATE Playlist SET title = 'Engine ' || title;"), "18: Engine's playlists have names of their own");
            // As on a real stick: seen from Engine Library, a song is one up.
            check(inEngine("UPDATE Track SET path = '../' || path WHERE id IN (SELECT trackId FROM PlaylistEntity);"),
                  "18: the songs in them are the files rekordbox has");
            const auto playlistsKept = [] {
                std::map<std::string, std::set<std::string>> names;
                for (const domain::Track &row : local::MetadataStore().readAll()) {
                    for (const domain::PlaylistMembership &membership : row.playlists) {
                        names[row.sourceId].insert(membership.name);
                    }
                }
                return names;
            };
            everyComment("September");
            check(controller.playlistsUnreadNote().isEmpty(), "18: they read: nothing to say");
            controller.stageAllForAdd();
            run.save();
            const auto before = playlistsKept();
            const auto inBoth = std::count_if(before.begin(), before.end(), [](const auto &row) {
                const auto engines = std::count_if(row.second.begin(), row.second.end(),
                                                   [](const std::string &name) { return name.starts_with("Engine "); });
                return engines > 0 && engines < static_cast<std::ptrdiff_t>(row.second.size());
            });
            check(inBoth > 0, "18: precondition: tracks with playlists of Engine's and of rekordbox's");

            check(setEngineComment(db, "Oktober", true), "18: something else to back up");
            seabass::testing::UnreadEnginePlaylists damage(pathToUtf8(db));
            const auto dated = [&] {
                at += std::chrono::minutes(1);
                std::error_code timeEc;
                fs::last_write_time(db, at, timeEc);
                check(!timeEc, "18: and its date");
                run.scan();
            };
            dated();
            const QString unreadNote = controller.playlistsUnreadNote();
            check(unreadNote.contains(QStringLiteral("could not be read"))
                      && unreadNote.contains(QStringLiteral("no playlists are backed up this time"))
                      && unreadNote.contains(QStringLiteral("The backup keeps the playlists it has"))
                      && !unreadNote.contains(QStringLiteral("Nothing was changed")),
                  "18: the page says so: " + unreadNote.toStdString());
            const auto &found = controller.proposals()->proposals();
            check(found.size() > 1 && std::none_of(found.begin(), found.end(), [](const auto &p) { return p.playlistsOffered; }),
                  "18: the comments are offered, no playlists");
            controller.stageAllForAdd();
            run.save();
            check(kept("Oktober") && !kept("September"), "18: everything else is backed up");
            check(playlistsKept() == before, "18: the backup keeps the playlists it has");

            damage.putBack();
            dated();
            check(controller.playlistsUnreadNote().isEmpty(), "18: they read again: nothing to say");
            check(controller.proposalCount() == 0, "18: and nothing is left to back up");

            // 19. As many cues in the backup as on the stick, one of each track
            // elsewhere, and other ratings and comments than Engine's.
            const auto changed = [](const fs::path &file, const char *sql) {
                sqlite3 *database = nullptr;
                const bool done = sqlite3_open(pathToUtf8(file).c_str(), &database) == SQLITE_OK
                    && sqlite3_exec(database, sql, nullptr, nullptr, nullptr) == SQLITE_OK && sqlite3_changes(database) > 0;
                sqlite3_close(database);
                check(done, std::string("19: changed: ") + sql);
            };
            changed(db, "UPDATE Track SET rating = 20;");
            changed(newStorePath, "UPDATE cues SET position_ms = position_ms + 7000, loop_end_ms = loop_end_ms + 7000 "
                                  "WHERE rowid IN (SELECT min(rowid) FROM cues GROUP BY track_id);");
            changed(newStorePath, "UPDATE tracks SET rating = 5, comment = 'Von rekordbox';");
            using Held = std::tuple<std::string, std::optional<int>, std::string, std::set<std::string>,
                                    std::multiset<std::pair<int, double>>>;
            const auto held = [] {
                std::map<std::string, Held> rows;
                for (const domain::Track &row : local::MetadataStore().readAll()) {
                    std::set<std::string> lists;
                    for (const domain::PlaylistMembership &membership : row.playlists) {
                        lists.insert(membership.name);
                    }
                    std::multiset<std::pair<int, double>> cues;
                    for (const domain::CuePoint &cue : row.cues) {
                        cues.emplace(cue.hotCueNumber, cue.positionMs);
                    }
                    rows.emplace(row.sourceId, Held{row.comment, row.rating, row.genre, lists, cues});
                }
                return rows;
            };
            // Of the rows the backup has: in how many it would write a value.
            const auto replacedRows = [&] {
                const auto &rows = controller.proposals()->proposals();
                return std::count_if(rows.begin(), rows.end(), [](const auto &p) {
                    return !p.isNew
                        && (p.cuesOffered || p.ratingOffered || p.commentOffered || p.genreOffered || p.playCountOffered
                            || p.playlistsOffered);
                });
            };
            // A track both libraries list, which the backup shall not have. It
            // is stored anew in the first round, as the last row.
            std::string forget;
            for (const auto &[id, lists] : before) {
                const auto engines = std::count_if(lists.begin(), lists.end(),
                                                   [](const std::string &name) { return name.starts_with("Engine "); });
                if (engines > 0 && engines < static_cast<std::ptrdiff_t>(lists.size())) {
                    forget = id;
                }
            }
            for (const std::string library : {"engine", "rekordbox"}) {
                const std::string what = "19, " + library + " unread";
                const fs::path file = library == "engine" ? db : root / "PIONEER" / "rekordbox" / "export.pdb";
                const fs::path aside = scratch / ("whole-" + library);
                std::error_code moveEc;
                fs::rename(file, aside, moveEc);
                check(!moveEc, what + ": the library put aside");
                std::ofstream(file, std::ios::binary) << "this is no library at all";
                local::MetadataStore().removeTracks({std::stoll(forget)});
                const auto rows = held();

                dated();
                check(controller.catalogsUnreadable() == QStringList{QString::fromStdString(library)},
                      what + ": named: " + controller.catalogsUnreadable().join(QLatin1Char(',')).toStdString());
                const QString unreadLibrary = controller.playlistsUnreadNote();
                check(unreadLibrary.contains(QStringLiteral("only adds what the backup does not have yet"))
                          && unreadLibrary.contains(QStringLiteral("pick the stick again")),
                      what + ": what it means is said: " + unreadLibrary.toStdString());
                check(replacedRows() == 0, what + ": would be replaced in the backup: " + std::to_string(replacedRows()));
                controller.stageAllForAdd();
                run.save();
                const auto now = held();
                check(now.size() == rows.size() + 1, what + ": the new track is backed up");
                for (const auto &[id, row] : rows) {
                    check(now.contains(id) && now.at(id) == row, what + ": row " + id + " stays as it is");
                }
                for (const auto &[id, row] : now) {
                    if (!rows.contains(id)) {
                        forget = id;
                        check(std::get<3>(row).empty(), what + ": no short list of playlists in the new one");
                    }
                }

                fs::remove(file, moveEc);
                fs::rename(aside, file, moveEc);
                check(!moveEc, what + ": the library put back");
                dated();
                check(controller.catalogsUnreadable().isEmpty() && controller.playlistsUnreadNote().isEmpty() && replacedRows() > 1,
                      what + ": read again, the later values are offered: " + std::to_string(replacedRows()));
            }
        }

        // 16. A cover Engine links by its number alone may be another song's
        // since a newer export, and the store would keep it (#644).
        {
            testing::detail::setPathEnv("SEABASS_HOME", scratch / "home-16");
            const fs::path picture = root / "PIONEER" / "Artwork" / "00001" / "a644.jpg";
            fs::create_directories(picture.parent_path());
            std::ofstream(picture, std::ios::binary) << "\xFF\xD8\xFF another song's";
            check(local::MetadataStore::canTakeArtwork(pathToUtf8(picture)), "16: the store would take the picture");
            sqlite3 *handle = nullptr;
            const std::string link = "INSERT OR REPLACE INTO AlbumArt (id, hash) VALUES (90644, 'image://fileart//media/"
                + pathToUtf8(root.filename()) + "/PIONEER/Artwork/00001/a644.jpg'); "
                  "UPDATE Track SET albumArtId = 90644 WHERE id = (SELECT min(id) FROM Track);";
            const bool linked = sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK
                && sqlite3_exec(handle, link.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
            sqlite3_close(handle);
            check(linked && setEngineComment(db, "case 644"), "16: the first Engine row links to it");
            at += std::chrono::minutes(1);
            std::error_code timeEc;
            fs::last_write_time(db, at, timeEc);
            run.scan();
            const auto &offered = controller.proposals()->proposals();
            const auto row = std::find_if(offered.begin(), offered.end(),
                                          [](const auto &p) { return p.stickTrack.comment == "case 644"; });
            check(row != offered.end(), "16: the track is offered");
            check(row != offered.end() && row->stickTrack.artworkPath.empty(), "16: without the picture of that number");
        }
        gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
    std::cout << "metadata_backup_controller_test: GUI path on " << stored << " tracks: scan with " << toKeep
              << " analyses to keep " << firstScan << " ms, Save keeping them " << firstSave
              << " ms (with the read after it), scan with nothing to keep " << rescan << " ms" << std::endl;

    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    seabass::testing::removeWithSticks(scratch);
    std::cout << "metadata_backup_controller_test: all cases passed" << std::endl;
    return 0;
}
