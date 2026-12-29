// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Restore Metadata on sticks that lost analysis files (#149, the review of
// the restore), through the controller and the real edit session. Every
// case has its own copy of the cue offsets fixture and its own backup:
//
//   metadata_restore_lost_files_test <tests/fixtures/cue-offsets/stick>
//
//  1. Select All and Save with every track ticked: one that lost its files
//     gets them and its cues back, and nothing stops the save.
//  2. The same with a backup made without the detailed waveforms: the .DAT
//     goes back, DeviceLibrary's cues do not, Engine's do, the row says so.
//  3. Without the beat grids chosen, the lost track's cues go to Engine
//     only; one that only rekordbox lists is listed, not tickable.
//  4. An .EXT that goes after the staging, and an analysis the save
//     refuses: both said in the summary, Engine written, the row stays.
//  5. A lost set whose cues Engine still has: they are offered to
//     DeviceLibrary alone.
//  6. A .DAT changed by no new analysis and kept without the detailed
//     waveforms takes them from the fuller record: all gone, the .EXT and
//     .2EX gone, another grid on the stick.
//  7. With no fuller record, a replace that would leave the stick's .EXT
//     under another grid is refused.
//  8. One library refused, the others offered.
//  9. A copy whose record cannot be told counts only where it lost its own.
// 10. rekordbox's two libraries with different backups of one set: refused
//     on the page.
// 11. A staging that is refused keeps the earlier ticks.
// 12. Files put back from a fuller, older record: the cues in them are not
//     where the DJ had them, so the cue origins record gets no line of it.
// 13. A row ticked for its rating, then its beat grid: the cues that can go
//     back now go behind the files.
// 14. Cues whose file only a replace brings back wait for the DJ to tick
//     the replace.
// 15. What a row says of a lost file: "may bring it back" only before the
//     comparison.
// 16. A set that is as rekordbox's record has it, beside an older backup of
//     OneLibrary's: a healthy track.
// 17. Case 12 with only the .DAT lost: the cue's line starts at the place
//     the stick's .EXT still had, not at the backup's older one.
// 18. A lost .2EX that only OneLibrary's backup has: not a healthy track, so
//     it is said.
// 19. A .DAT lost on its own comes back with the cues the stick's .EXT has
//     now in its lists, one the DJ moved and one added since the backup
//     too, and no line in the cue origins record.
// 20. Cues written to Engine: one only a rounding away from the backup's
//     whole milliseconds stays where it is.
// 21. A .DAT lost beside an .EXT whose cue list cannot be read comes back
//     all the same.
// 22. The cue origins record goes into the backup, and comes back with the
//     cues where the stick lost it: on the stick before any file with a cue
//     in it, its lines as they were, names and colours too.
// 23. One only another stick's backup has does as well.
// 24. A line the stick's record has stays as it is; the cues it has none
//     for get the backup's.
// 25. A damaged record is set aside for the backup's, also where only the
//     analysis files are restored.
// 26. A newer Seabass's record on the stick is named once and left as it
//     is, and so is one in the backup.
// 27. Backed up with the cues, moved on, and backed up without them: the
//     backup's cues keep their first places.
// 28. A library the stick has no row of any more keeps its lines in the
//     backup, unless the stick's record has lines of it.
// 30. An .EXT lost beside a whole .DAT, beat grid and cues together: a
//     memory cue in the first second, which only the .DAT still has, stays
//     (#264).
// 31. Only the .EXT lost, and hot cue 1 moved on a player since the backup
//     (#377): the restore compares the stick's .DAT with the .DAT list the
//     backup kept, so the cue's line starts at the DJ's place.
// 32. Case 31 from a backup that kept no .DAT list: no line, as before.
// 36. The page read the stick with its files, and the comparison finds them
//     gone (#574): the cues go back with the beat grid, names too, into the
//     files that were lost and nowhere else. The page's read is one the
//     catalog cache still held, or the files went while the page was open,
//     also where the page lists the track for its rating, with other cues
//     than the backup's, or for the cues Engine lost before.
// 37. The other way about: cues taken off on a player while the page is
//     open, no file lost. The beat grid ticked alone leaves them off. And
//     both at once: the files lost, and a cue set in Engine that the backup
//     has not. Engine stays as it is, rekordbox alone gets the backup's.
// 38. Lost files put back with the cues not ticked: the summary says that
//     the cue points stayed out, and what to do, with Sync Cue Points only
//     where the stick has an Engine library.
//
// To run one alone, the test takes its place in main()'s list: one more
// than the number here for 3 to 28, its number for 30, 33 and 34 for 31
// and 32, its number for 36 to 38.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSettings>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <sqlite3.h>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "fixture_copy.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/metadata_restore_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/cue_origins_record.hpp"
#include "infrastructure/local/metadata_analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "hang_limit.hpp"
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
        if (timer.elapsed() > seabass::tests::HangLimitMs) {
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

// A file of its own: the fixture's copy may be read-only.
void writeFile(const fs::path &path, const std::string &bytes)
{
    fs::remove(path);
    std::ofstream(path, std::ios::binary) << bytes;
}

bool sqlExec(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    bool ok = sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
    // The store waits this long for another connection too.
    sqlite3_busy_timeout(handle, 5000);
    char *message = nullptr;
    ok = ok && sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &message) == SQLITE_OK;
    if (!ok) {
        std::cerr << sql << ": " << (message ? message : "cannot be opened") << std::endl;
    }
    sqlite3_free(message);
    sqlite3_close(handle);
    return ok;
}

constexpr std::uint32_t Ppth = 0x50505448;
constexpr std::uint32_t Pqtz = 0x5051545a;
constexpr std::uint32_t Pqt2 = 0x50515432;
constexpr std::uint32_t Pcob = 0x50434f42;

std::string sectionBytes(const fs::path &file, std::uint32_t fourcc)
{
    if (!fs::exists(file)) {
        return {};
    }
    for (const auto &section : infrastructure::rekordbox::AnlzFile::fromBytes(readFile(file), "a set's file").sections) {
        if (section.fourcc == fourcc) {
            return std::string(section.rawBytes.begin(), section.rawBytes.end());
        }
    }
    return {};
}

// What a cue edit or a moved file does to a .DAT: other bytes, the same
// analysis.
void changeWithoutAnalysing(const fs::path &dat)
{
    auto file = infrastructure::rekordbox::AnlzFile::fromBytes(readFile(dat), "the .DAT");
    for (auto &section : file.sections) {
        if (section.fourcc == Ppth) {
            auto &last = section.rawBytes[section.rawBytes.size() - 3];
            last = static_cast<char>(last == 'x' ? 'y' : 'x');
        }
    }
    writeFile(dat, file.toBytes());
}

// What analysing again does: another grid, in both files that have it.
void analyseAgain(const fs::path &dat, const fs::path &ext)
{
    const auto addOne = [](auto &bytes, std::size_t lastByte) {
        for (std::size_t at = lastByte; at > lastByte - 4; --at) {
            bytes[at] = static_cast<char>(bytes[at] + 1);
            if (bytes[at] != 0) {
                return;
            }
        }
    };
    for (const fs::path &path : {dat, ext}) {
        auto file = infrastructure::rekordbox::AnlzFile::fromBytes(readFile(path), "a set's file");
        for (auto &section : file.sections) {
            if (section.fourcc == Pqtz || section.fourcc == Pqt2) {
                addOne(section.rawBytes, 31);  // the first beat's time
            }
            if (section.fourcc == Pqt2) {
                addOne(section.rawBytes, 47);  // and the sum
            }
        }
        writeFile(path, file.toBytes());
    }
}

std::vector<domain::Track> tracksOf(const fs::path &root)
{
    const std::string pioneer = pathToUtf8(root / "PIONEER");
    // The cache goes by export.pdb, which a lost analysis file leaves alone.
    gui::LibraryCatalogCache::instance().invalidateWithOneLibraryMirror("rekordbox", pioneer);
    gui::LibraryCatalogCache::instance().invalidate("engine", pathToUtf8(root / "Engine Library"));
    const auto read = gui::readAllStickCatalogs(pioneer, application::NullProgressReporter::instance(),
                                                application::CancellationToken::none());
    std::vector<domain::Track> rows;
    for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.oneLibrary, &read.catalogs.engine}) {
        if (*catalog) {
            rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
        }
    }
    return application::collapseCatalogRows(application::withoutOneLibraryAnnotations(rows));
}

std::size_t cuesIn(const std::vector<domain::Track> &tracks, const std::string &file, const std::string &format)
{
    for (const auto &track : tracks) {
        for (const auto &row : track.catalogRows) {
            if (track.filePath == file && row.format == format) {
                return row.cues.size();
            }
        }
    }
    return 0;
}

// The one backUp() adds.
constexpr double CueMoreMs = 5'000.0;
bool hasCueMore(const std::vector<domain::Track> &tracks, const std::string &file, const std::string &format)
{
    for (const auto &track : tracks) {
        for (const auto &row : track.catalogRows) {
            if (track.filePath == file && row.format == format
                && std::any_of(row.cues.begin(), row.cues.end(), [](const domain::CuePoint &cue) {
                       return cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 7
                              && std::abs(cue.positionMs - CueMoreMs) < 2.0;
                   })) {
                return true;
            }
        }
    }
    return false;
}

struct Picked
{
    std::string file;
    std::string engineId;
    fs::path dat;

    fs::path part(const char *extension) const
    {
        fs::path path = dat;
        return path.replace_extension(extension);
    }
    void lose(std::initializer_list<const char *> extensions) const
    {
        for (const char *extension : extensions) {
            fs::remove(part(extension));
        }
    }
};

class AnotherPagesChange : public gui::PendingChange
{
public:
    QString id() const override { return QStringLiteral("another-page:1"); }
    QString description() const override { return QStringLiteral("another page's change"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    gui::ChangeOutcome apply(gui::SaveContext &) override { return gui::ChangeOutcome::success(); }
};

fs::path fixture;
fs::path scratch;

struct Case
{
    std::string name;
    fs::path root;
    std::vector<domain::Track> tracks;  // as the fixture has them
    std::vector<Picked> picked;         // with cues and a set, in all three libraries
    std::unique_ptr<MetadataRestoreController> controller;
    gui::LibraryEditSession *session = nullptr;
    RestoreProposalListModel *model = nullptr;
    std::string ratedFile;  // the backup has four stars for it

    explicit Case(const std::string &caseName) : name(caseName), root(scratch / caseName / "stick")
    {
        fs::create_directories(scratch / name);
        qputenv("SEABASS_HOME", QByteArray::fromStdString(pathToUtf8(scratch / name / "home")));
        fs::copy(fixture, root, fs::copy_options::recursive);
        testing::dateLibraryBack(root);
        tracks = tracksOf(root);
        for (const auto &track : tracks) {
            Picked one{track.filePath, {}, {}};
            for (const auto &row : track.catalogRows) {
                if (row.format == local::AnalysisLibraryRekordbox && !row.analysisFile.empty() && !row.cues.empty()) {
                    one.dat = local::anlzSetFile(root / "PIONEER", row.analysisFile, "DAT");
                } else if (row.format == local::AnalysisLibraryEngine) {
                    one.engineId = row.sourceId;
                }
            }
            if (!one.dat.empty() && !one.engineId.empty() && fs::exists(pathFromUtf8(one.file)) && fs::exists(one.dat)) {
                picked.push_back(one);
            }
        }
        check(picked.size() >= 3, name + ": three tracks to work with");
    }
    ~Case()
    {
        controller.reset();
        gui::EditSessionRegistry::instance()->discardAll();
    }

    // As Metadata Backup makes it; `cueMore`: the store has a cue more of
    // every track, so the cues are offered; `engineCues`: its cues of that
    // track are the ones Engine has.
    void backUp(bool cueMore, bool detailed = true, const std::string &engineCues = {}, bool analyses = true)
    {
        auto then = tracks;
        for (auto &track : then) {
            if (cueMore) {
                domain::CuePoint cue;
                cue.kind = domain::CuePoint::Kind::Hot;
                cue.hotCueNumber = 7;
                cue.positionMs = CueMoreMs;
                track.cues.push_back(cue);
            }
            if (track.filePath == ratedFile) {
                track.rating = 4;
            }
            for (const auto &row : track.catalogRows) {
                if (track.filePath == engineCues && row.format == local::AnalysisLibraryEngine) {
                    track.cues = row.cues;
                }
            }
        }
        local::MetadataStore store;
        local::MetadataSource source;
        source.stickRoot = root;
        source.libraryId = "library-149";
        source.stickLabel = "FIX149";
        source.wholeStick = tracks;
        source.catalogModifiedAt =
            infrastructure::stick_backup::libraryCatalogModifiedAt(root) + testing::BackedUpLaterSeconds;
        application::NullProgressReporter quiet;
        application::CancellationToken cancel;
        store.store(then, source, quiet, cancel);
        local::AnalysisBackupOptions options;
        options.libraryId = "library-149";
        options.stickLabel = "FIX149";
        options.detailedWaveforms = detailed;
        options.analyses = analyses;
        const auto kept =
            local::backUpAnalyses(store, tracks, store.rowIdsFor(tracks, source), root, options, quiet, cancel);
        check(analyses ? kept.analysesAdded > 0 : kept.analysesAdded == 0 && kept.analysesRead == 0,
              name + ": the analyses are " + (analyses ? "backed up" : "left out"));
    }
    // The cues of this track as the backup has them, whatever it had.
    void storeCues(const std::string &file, const std::vector<domain::CuePoint> &cues)
    {
        check(sqlExec(local::MetadataStore::defaultDatabasePath(), "DELETE FROM cues"), name + ": the old cues go");
        for (auto &track : tracks) {
            if (track.filePath == file) {
                track.cues = cues;
            }
        }
    }
    // `asHeld`: from what the catalog cache holds, not read anew first.
    void scan(bool asHeld = false)
    {
        if (!asHeld) {
            tracksOf(root);
        }
        if (!controller) {
            controller = std::make_unique<MetadataRestoreController>();
            model = controller->proposals();
        }
        const QString libraryPath = gui::pathToQString(root / "PIONEER");
        controller->scan(libraryPath);
        waitFor([&] { return !controller->busy(); }, name + ": the scan");
        auto *registry = gui::EditSessionRegistry::instance();
        session = registry->sessionFor(registry->libraryIdForPath(libraryPath));
        const fs::path engine = root / "Engine Library";
        session->setLibraryPaths(libraryPath, fs::exists(engine) ? gui::pathToQString(engine) : QString());
    }
    void choose()
    {
        controller->setAnalysesChosen(true);
        waitFor([&] { return !controller->busy(); }, name + ": the comparison");
        check(controller->analysesChosen(), name + ": chosen: " + controller->errorMessage().toStdString());
    }
    QVariantMap save()
    {
        QVariantMap summary;
        bool finished = false;
        const auto connection = QObject::connect(session, &gui::LibraryEditSession::saveFinished, session,
                                                 [&](const QVariantMap &map) {
                                                     summary = map;
                                                     finished = true;
                                                 });
        session->save();
        waitFor([&] { return finished; }, name + ": the save");
        QObject::disconnect(connection);
        QCoreApplication::processEvents();
        check(summary.value(QStringLiteral("error")).toString().isEmpty(),
              name + ": the save succeeds: " + summary.value(QStringLiteral("error")).toString().toStdString());
        return summary;
    }
    int indexOf(const Picked &track) const
    {
        for (int i = 0; i < model->totalCount(); ++i) {
            if (model->proposals()[static_cast<std::size_t>(i)].stickTrack.filePath == track.file) {
                return i;
            }
        }
        return -1;
    }
    int rowOf(const Picked &track) const { return model->rowOfSourceIndex(indexOf(track)); }
    Kind kindOf(const Picked &track) const
    {
        const int i = indexOf(track);
        return i < 0 ? Kind::Nothing : model->proposals()[static_cast<std::size_t>(i)].analysis.kind;
    }
    QString text(const Picked &track, const char *role) const
    {
        const int at = model->roleNames().key(role, -1);
        return model->data(model->index(rowOf(track)), at).toString();
    }
    std::string refusals() const { return controller->analysesRefused().join(QStringLiteral(" | ")).toStdString(); }
};

const char *const Rekordbox = local::AnalysisLibraryRekordbox;
const char *const Engine = local::AnalysisLibraryEngine;

void everythingTicked()
{
    Case c("everything");
    c.backUp(true);
    const Picked lost = c.picked[0];
    lost.lose({"DAT", "EXT", "2EX"});
    c.scan();
    c.choose();
    c.controller->stageAll();
    c.save();
    const auto now = tracksOf(c.root);
    check(fs::exists(lost.part("EXT")), "1: the lost files are back");
    for (const Picked &track : c.picked) {
        check(hasCueMore(now, track.file, Rekordbox)
                  && hasCueMore(now, track.file, Engine),
              "1: the backup's cue more is in both libraries: " + track.file);
    }
}

void detailedWaveformsOff()
{
    Case c("detailed-off");
    c.backUp(true, false);
    const Picked lost = c.picked[0];
    lost.lose({"DAT", "EXT", "2EX"});
    c.scan();
    c.choose();
    check(c.kindOf(lost) == Kind::FillsAGap, "2: the .DAT alone is offered: " + c.refusals());
    const QString note = c.text(lost, "analysisNote");
    check(note.contains(QStringLiteral("detailed waveforms are not in the backup")),
          "2: the row says what stays away: " + note.toStdString());
    check(note.contains(QStringLiteral("cannot go to DeviceLibrary")),
          "2: and that its cues cannot go back there: " + note.toStdString());
    c.controller->stageAll();
    c.save();
    check(fs::exists(lost.dat) && !fs::exists(lost.part("EXT")), "2: the .DAT is back, alone");
    const auto now = tracksOf(c.root);
    check(hasCueMore(now, lost.file, Engine), "2: Engine has its cues");
    check(hasCueMore(now, c.picked[1].file, Rekordbox),
          "2: the rest is saved");
}

// A backup made with the one box off (or by a Seabass before #149) holds the
// rows and cues but no analysis part: restoring it still brings the cues back.
void backupWithoutTheAnalysisPart()
{
    Case c("no-analysis-part");
    c.backUp(true, true, {}, false);
    const Picked lost = c.picked[0];
    c.scan();
    c.controller->stageAll();
    check(c.model->isMetadataStaged(c.indexOf(lost)), "9: the cues of the track are ticked");
    check(!c.model->isAnalysisStaged(c.indexOf(lost)), "9: and no analysis file comes with them");
    c.save();
    const auto now = tracksOf(c.root);
    check(hasCueMore(now, lost.file, Engine), "9: Engine has its cues");
    check(hasCueMore(now, lost.file, Rekordbox), "9: rekordbox has its cues");
}

void withoutTheChoice()
{
    Case c("not-chosen");
    c.backUp(true);
    const Picked lost = c.picked[0];
    const Picked rekordboxOnly = c.picked[1];
    lost.lose({"DAT", "EXT", "2EX"});
    rekordboxOnly.lose({"DAT", "EXT", "2EX"});
    check(sqlExec(c.root / "Engine Library" / "Database2" / "m.db",
                  "DELETE FROM Track WHERE id = " + rekordboxOnly.engineId),
          "3: a track Engine does not list");
    c.scan();
    check(c.text(lost, "restoreSummary").contains(QStringLiteral("cannot go to DeviceLibrary")),
          "3: the row says why: " + c.text(lost, "restoreSummary").toStdString());
    c.controller->stageAll();
    check(c.model->isMetadataStaged(c.indexOf(lost)), "3: Engine's half is ticked");
    check(c.indexOf(rekordboxOnly) >= 0 && !c.model->isStaged(c.indexOf(rekordboxOnly)),
          "3: one only rekordbox lists is listed and not ticked");
    check(c.controller->allStaged(), "3: and all that can be ticked is");
    c.save();
    const auto now = tracksOf(c.root);
    check(hasCueMore(now, lost.file, Engine), "3: Engine has its cues");
    // With the beat grids: its cues need them, and bring them.
    c.choose();
    c.controller->unstageAll();
    c.controller->stage(c.rowOf(rekordboxOnly));
    check(c.model->isMetadataStaged(c.indexOf(rekordboxOnly)) && c.model->isAnalysisStaged(c.indexOf(rekordboxOnly)),
          "3: cues that need the analysis files tick them too");
    c.controller->unstageAnalysis(c.rowOf(rekordboxOnly));
    check(!c.model->isStaged(c.indexOf(rekordboxOnly)), "3: and go with them");
}

void goneDuringTheSave()
{
    Case c("during-the-save");
    c.backUp(true);
    const Picked lost = c.picked[0];
    const Picked grown = c.picked[1];
    grown.lose({"DAT", "EXT", "2EX"});
    c.scan();
    c.choose();
    c.controller->stageAll();
    lost.lose({"EXT"});
    std::ofstream(pathFromUtf8(grown.file), std::ios::binary | std::ios::app) << "a tag";
    const std::string notes = c.save().value(QStringLiteral("notes")).toString().toStdString();
    check(notes.find("2 tracks") != std::string::npos && notes.find("DeviceLibrary") != std::string::npos,
          "4: the summary counts the cues left out: " + notes);
    check(notes.find("beat grid") != std::string::npos && notes.find("another size") != std::string::npos,
          "4: and says why the beat grid stayed out: " + notes);
    const auto now = tracksOf(c.root);
    for (const Picked &track : {lost, grown}) {
        check(hasCueMore(now, track.file, Engine), "4: Engine's half is written");
        check(c.indexOf(track) >= 0 && !c.model->isStaged(c.indexOf(track)), "4: the row stays, unticked");
    }
    check(c.kindOf(grown) == Kind::FillsAGap, "4: its beat grid is still offered");
    check(hasCueMore(now, c.picked[2].file, Rekordbox),
          "4: the rest is saved");
}

void cuesEngineStillHas()
{
    Case c("engine-has-them");
    const Picked lost = c.picked[0];
    c.backUp(false, true, lost.file);
    lost.lose({"DAT", "EXT", "2EX"});
    c.scan();
    check(c.indexOf(lost) < 0, "5: the file has its cues, in Engine");
    c.choose();
    const int index = c.indexOf(lost);
    check(index >= 0 && c.model->proposals()[static_cast<std::size_t>(index)].cuesOffered
              && !c.model->isMetadataStaged(index) && c.model->isAnalysisStaged(index),
          "5: the cues are offered with the lost set, and not ticked by it");
    c.controller->stage(c.rowOf(lost));
    for (const QString &id : c.model->stagedChanges(index)) {
        check(!id.contains(QStringLiteral(":engine:")), "5: nothing for Engine: " + id.toStdString());
    }
    const auto engineBefore = cuesIn(c.tracks, lost.file, Engine);
    c.save();
    const auto now = tracksOf(c.root);
    check(cuesIn(now, lost.file, Rekordbox) == engineBefore
              && cuesIn(now, lost.file, Rekordbox) > 0,
          "5: DeviceLibrary has its cues again (" + std::to_string(cuesIn(now, lost.file, Rekordbox)) + ")");
    check(cuesIn(now, lost.file, Engine) == engineBefore, "5: Engine's are as they were");
}

void fullerRecord()
{
    Case c("fuller");
    c.backUp(false);
    const Picked allGone = c.picked[0];
    const Picked detailGone = c.picked[1];
    const Picked replaced = c.picked[2];
    for (const Picked &track : {allGone, detailGone, replaced}) {
        changeWithoutAnalysing(track.dat);
    }
    const std::string ext = readFile(allGone.part("EXT"));
    const std::string grid = sectionBytes(replaced.dat, Pqtz);
    const std::string extGrid = sectionBytes(replaced.part("EXT"), Pqt2);
    const std::string path = sectionBytes(allGone.dat, Ppth);
    c.backUp(false, false);
    analyseAgain(replaced.dat, replaced.part("EXT"));
    allGone.lose({"DAT", "EXT", "2EX"});
    detailGone.lose({"EXT", "2EX"});
    c.scan();
    c.choose();
    check(c.kindOf(allGone) == Kind::FillsAGap && c.kindOf(detailGone) == Kind::FillsAGap,
          "6: both gaps are offered");
    check(c.kindOf(replaced) == Kind::Replaces, "6: and the other grid: " + c.refusals());
    c.controller->stageAnalysis(c.rowOf(replaced));
    c.save();
    check(fs::exists(allGone.part("EXT")) && fs::exists(detailGone.part("EXT"))
              && fs::exists(allGone.part("2EX")) && fs::exists(detailGone.part("2EX")),
          "6: the detailed waveforms are back");
    check(sectionBytes(allGone.part("EXT"), Ppth) == path && sectionBytes(allGone.part("EXT"), Pqt2) != "",
          "6: an .EXT from the older record names the file the newer .DAT names");
    check(sectionBytes(replaced.dat, Pqtz) == grid && sectionBytes(replaced.part("EXT"), Pqt2) == extGrid,
          "6: a replaced grid is one grid in both files");
}

void replaceWithoutTheExt()
{
    Case c("mixed");
    c.backUp(false, false);
    const Picked replaced = c.picked[0];
    const Picked datGone = c.picked[1];
    analyseAgain(replaced.dat, replaced.part("EXT"));
    // The stick's .EXT is of the backup's grid: the .DAT goes back.
    datGone.lose({"DAT"});
    c.scan();
    c.choose();
    check(c.kindOf(replaced) != Kind::Replaces && c.controller->analysesRefusedCount() == 1
              && c.refusals().find("another beat grid") != std::string::npos,
          "7: two grids in one track are refused: " + c.refusals());
    check(c.kindOf(datGone) == Kind::FillsAGap, "7: a .DAT that fits the .EXT goes back");
    analyseAgain(datGone.part("EXT"), datGone.part("EXT"));
    c.scan();
    c.choose();
    check(c.kindOf(datGone) != Kind::FillsAGap && c.controller->analysesRefusedCount() == 2,
          "7: one that does not fit it does not: " + c.refusals());
}

void oneLibraryRefused()
{
    Case c("one-refused");
    c.backUp(false);
    const Picked lost = c.picked[0];
    check(sqlExec(c.root / "Engine Library" / "Database2" / "m.db",
                  "UPDATE PerformanceData SET beatData = NULL, trackData = NULL, overviewWaveFormData = NULL "
                  "WHERE trackId = " + lost.engineId),
          "8: Engine's analysis gone");
    local::MetadataStore store;
    for (const auto &[key, facts] : store.newestAnalyses()) {
        for (const auto &part : facts.parts) {
            if (part.name == "DAT") {
                fs::remove(store.analysisDir() / part.sha.substr(0, 2) / (part.sha + ".z"));
            }
        }
    }
    lost.lose({"DAT", "EXT", "2EX"});
    c.scan();
    c.choose();
    const int index = c.indexOf(lost);
    check(c.kindOf(lost) == Kind::FillsAGap, "8: Engine's is offered: " + c.refusals());
    check(index >= 0 && c.model->proposals()[static_cast<std::size_t>(index)].analysis.parts.size() == 1,
          "8: and only Engine's");
    check(c.text(lost, "analysisNote").contains(QStringLiteral("damaged")),
          "8: the row says why the others are not: " + c.text(lost, "analysisNote").toStdString());
}

void copiesThatCannotBeTold()
{
    Case c("ambiguous");
    c.backUp(false);
    const fs::path db = local::MetadataStore::defaultDatabasePath();
    const auto fileKey = [&](const Picked &track) { return local::MetadataStore::stickFileOf(track.file, c.root); };
    // The records of the first two are of a third file, still there.
    for (int i : {0, 1}) {
        check(sqlExec(db, "UPDATE analyses SET stick_file = '" + fileKey(c.picked[2]) + "' WHERE stick_file = '"
                              + fileKey(c.picked[static_cast<std::size_t>(i)]) + "' COLLATE NOCASE"),
              "9: another file's record");
    }
    c.picked[1].lose({"DAT", "EXT", "2EX"});
    c.scan();
    c.choose();
    check(c.controller->analysesRefusedCount() == 1 && c.refusals().find("another copy") != std::string::npos,
          "9: only the one that lost its files counts: " + c.refusals());
}

void twoBackupsOfOneSet()
{
    Case c("two-backups");
    c.backUp(false);
    const Picked lost = c.picked[0];
    check(sqlExec(local::MetadataStore::defaultDatabasePath(),
                  "DELETE FROM analysis_parts WHERE name = '2EX' AND analysis_id IN "
                  "(SELECT id FROM analyses WHERE library = 'onelibrary')"),
          "10: OneLibrary's records differ");
    lost.lose({"DAT", "EXT", "2EX"});
    c.scan();
    c.choose();
    check(c.kindOf(lost) != Kind::FillsAGap && c.controller->analysesRefusedCount() == 1
              && c.refusals().find("differ") != std::string::npos,
          "10: refused on the page, not in the save: " + c.refusals());
}

void refusedStaging()
{
    Case c("refused-staging");
    c.backUp(true);
    const Picked lost = c.picked[0];
    lost.lose({"DAT", "EXT", "2EX"});
    c.scan();
    c.choose();
    check(c.model->isAnalysisStaged(c.indexOf(lost)), "11: the gap is ticked");
    // Another page that stages the moment nothing is pending here.
    const auto connection = QObject::connect(c.session, &gui::LibraryEditSession::pendingChanged, c.session, [&] {
        if (c.session->pendingCount() == 0) {
            c.session->stage(std::make_unique<AnotherPagesChange>());
        }
    });
    c.controller->stage(c.rowOf(lost));
    QObject::disconnect(connection);
    const QStringList staged = c.model->stagedChanges(c.indexOf(lost));
    check(c.model->isAnalysisStaged(c.indexOf(lost)) && c.model->isMetadataStaged(c.indexOf(lost)),
          "11: the earlier tick is kept, the new one added");
    // Engine's cues can be refused (#433), so they go before anything of the
    // track lands; rekordbox's go into the files the analysis puts back.
    check(staged.size() == 3 && staged[0].startsWith(QStringLiteral("metadata-restore:engine:"))
              && RestoreProposalListModel::isAnalysisChange(staged[1])
              && staged[2].startsWith(QStringLiteral("metadata-restore:rekordbox:")),
          "11: Engine's cues, the analysis, rekordbox's cues: " + staged.join(QLatin1Char(' ')).toStdString());
    // And an analysis ticked after the cues goes ahead of rekordbox's.
    c.controller->unstageAnalysis(c.rowOf(lost));
    c.controller->stage(c.rowOf(lost));
    c.controller->stageAnalysis(c.rowOf(lost));
    const QVariantMap summary = c.save();
    check(summary.value(QStringLiteral("skipped")).toInt() == 0 && fs::exists(lost.part("EXT"))
              && hasCueMore(tracksOf(c.root), lost.file, Rekordbox),
          "11: and the session saves them in that order");
}

// The backup has hot cue 1 two seconds after its first place. `datOnly`:
// the DJ then moved it three seconds on, and the stick lost only its .DAT.
void originsAfterPuttingBack(bool datOnly)
{
    const std::string at = datOnly ? "17" : "12";
    Case c(datOnly ? "origins-dat" : "origins");
    c.backUp(false);
    const Picked lost = c.picked[0];
    std::string analyzePath;
    std::vector<domain::CuePoint> cues;
    for (const auto &track : c.tracks) {
        for (const auto &row : track.catalogRows) {
            if (track.filePath == lost.file && row.format == Rekordbox) {
                analyzePath = row.analysisFile;
                cues = row.cues;
            }
        }
    }
    const auto hotCue = [](std::vector<domain::CuePoint> &list) {
        return std::find_if(list.begin(), list.end(),
                            [](const auto &cue) { return cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 1; });
    };
    if (hotCue(cues) == cues.end()) {
        check(false, at + ": the track has a hot cue 1");
        return;
    }
    const double first = hotCue(cues)->positionMs;
    hotCue(cues)->positionMs = first + 2000.0;
    for (const char *extension : {"DAT", "EXT"}) {
        writeFile(lost.part(extension), readFile(lost.part(extension)));
    }
    infrastructure::rekordbox::RekordboxCueWriter writer(pathToUtf8(c.root / "PIONEER"));
    writer.writeCuesToAnalysisFile(analyzePath, cues);
    auto stored = cues;
    if (datOnly) {
        // A cue more, so the cues are offered.
        domain::CuePoint more;
        more.kind = domain::CuePoint::Kind::Hot;
        more.hotCueNumber = 7;
        more.positionMs = CueMoreMs;
        stored.push_back(more);
    }
    c.storeCues(lost.file, stored);
    c.backUp(false, false);
    if (datOnly) {
        hotCue(cues)->positionMs = first + 5000.0;
        writer.writeCuesToAnalysisFile(analyzePath, cues);
        lost.lose({"DAT"});
    } else {
        lost.lose({"DAT", "EXT", "2EX"});
    }
    c.scan();
    c.choose();
    c.controller->stage(c.rowOf(lost));
    // Engine has pad 1 where it was first.
    check(!c.model->isMetadataStaged(c.indexOf(lost)), at + ": no cues without an answer (#282)");
    // rekordbox's is what it has now: only Engine's moves the cue there.
    c.controller->answerPads(c.rowOf(lost), datOnly);
    const double answer = datOnly ? first : first + 2000.0;
    check(c.model->isMetadataStaged(c.indexOf(lost)) && c.model->isAnalysisStaged(c.indexOf(lost)), at + ": both ticked");
    c.save();
    bool moved = false;
    domain::Track row;
    for (auto &track : tracksOf(c.root)) {
        for (auto &ref : track.catalogRows) {
            if (track.filePath == lost.file && ref.format == Rekordbox) {
                moved = hotCue(ref.cues) != ref.cues.end() && std::abs(hotCue(ref.cues)->positionMs - answer) < 2.0;
                row = track;
            }
        }
    }
    check(moved, at + ": the cue is where the answer has it");
    row.format = Rekordbox;
    const auto record = local::StickCueOriginsStore(c.root).find(local::cueOriginsKeyOf(pathToUtf8(c.root / "PIONEER"), row));
    int fromTheDjs = 0;
    for (const auto &line : record.record.cues) {
        if (datOnly && line.library != Engine && std::abs(line.origin.positionMs - first - 5000.0) < 2.0
            && std::abs(line.lastMs - answer) < 2.0) {
            ++fromTheDjs;
            continue;
        }
        check(line.library == Engine, at + ": no line of a place the stick did not have: " + line.library + " "
                                          + std::to_string(line.origin.positionMs));
    }
    check(fromTheDjs == (datOnly ? 1 : 0), at + ": one line, from the DJ's place to the answer's");
}

void noOriginsFromFilesPutBack()
{
    originsAfterPuttingBack(false);
}

void gridTickedAfterTheRating()
{
    Case c("rating-first");
    const Picked lost = c.picked[0];
    c.ratedFile = lost.file;
    c.backUp(true);
    lost.lose({"EXT"});
    c.scan();
    c.controller->stage(c.rowOf(lost));
    check(c.model->stagedChanges(c.indexOf(lost)).join(QString()).contains(QStringLiteral("rekordbox")),
          "13: rekordbox gets its rating");
    c.choose();  // ticks the gap behind it
    check(c.model->isAnalysisStaged(c.indexOf(lost)), "13: the gap is ticked");
    const QVariantMap summary = c.save();
    check(summary.value(QStringLiteral("skipped")).toInt() == 0 && hasCueMore(tracksOf(c.root), lost.file, Rekordbox),
          "13: the cues went behind the files: " + summary.value(QStringLiteral("notes")).toString().toStdString());
}

void cuesBehindAReplace()
{
    Case c("behind-a-replace");
    c.backUp(true);
    const Picked track = c.picked[0];
    analyseAgain(track.dat, track.part("EXT"));
    track.lose({"EXT"});
    check(sqlExec(c.root / "Engine Library" / "Database2" / "m.db", "DELETE FROM Track WHERE id = " + track.engineId),
          "14: a track Engine does not list");
    c.scan();
    c.choose();
    const auto tickable = [&] {
        return c.model->data(c.model->index(c.rowOf(track)), c.model->roleNames().key("tickable", -1)).toBool();
    };
    check(c.kindOf(track) == Kind::Replaces && !c.model->isStaged(c.indexOf(track)), "14: a replace, not ticked");
    check(!tickable(), "14: no tick for the cues yet");
    c.controller->stage(c.rowOf(track));
    check(!c.model->isStaged(c.indexOf(track)), "14: the cues do not tick the replace");
    c.controller->stageAnalysis(c.rowOf(track));
    check(tickable() && !c.model->isMetadataStaged(c.indexOf(track)), "14: ticked by the DJ, the cues can be too");
    c.controller->stage(c.rowOf(track));
    check(c.model->isMetadataStaged(c.indexOf(track)), "14: and are");
    c.controller->unstageAnalysis(c.rowOf(track));
    check(!c.model->isStaged(c.indexOf(track)) && !tickable(), "14: without it they go again");
}

void whatTheRowSays()
{
    Case c("retagged");
    c.backUp(true);
    const Picked lost = c.picked[0];
    lost.lose({"DAT", "EXT", "2EX"});
    std::ofstream(pathFromUtf8(lost.file), std::ios::binary | std::ios::app) << "a tag";
    c.scan();
    check(c.text(lost, "restoreSummary").contains(QStringLiteral("may bring it back")),
          "15: before: " + c.text(lost, "restoreSummary").toStdString());
    c.choose();
    for (const char *role : {"restoreSummary", "analysisNote"}) {
        const QString text = c.text(lost, role);
        check(text.contains(QStringLiteral("cannot go to DeviceLibrary")) && !text.contains(QStringLiteral("bring it back")),
              "15: compared: " + text.toStdString());
    }
    c.controller->setAnalysesChosen(false);
    check(c.text(lost, "analysisNote").contains(QStringLiteral("may bring it back")), "15: and after it is turned off");
}

void originOfTheCueStillThere()
{
    originsAfterPuttingBack(true);
}

void olderBackupBesideAHealthySet()
{
    Case c("healthy");
    c.backUp(false);
    const Picked track = c.picked[0];
    analyseAgain(track.dat, track.part("EXT"));
    c.backUp(false);
    check(sqlExec(local::MetadataStore::defaultDatabasePath(),
                  "DELETE FROM analyses WHERE library = 'onelibrary' AND id NOT IN "
                  "(SELECT MIN(id) FROM analyses GROUP BY track_id, library, stick_file)"),
          "16: OneLibrary's newer record gone");
    c.scan();
    c.choose();
    check(c.controller->analysesRefusedCount() == 0 && c.kindOf(track) == Kind::Nothing,
          "16: a healthy track does not count: " + c.refusals());
}

void lost2exOneLibraryKnows()
{
    Case c("lost-2ex");
    c.backUp(false);
    check(sqlExec(local::MetadataStore::defaultDatabasePath(), "DELETE FROM analyses WHERE library = 'rekordbox'"),
          "18: DeviceLibrary's full records gone");
    c.backUp(false, false);
    const Picked track = c.picked[0];
    check(fs::exists(track.part("2EX")), "18: the track has a .2EX");
    track.lose({"2EX"});
    c.scan();
    c.choose();
    check(c.controller->analysesRefusedCount() == 1 && c.refusals().find("differ") != std::string::npos,
          "18: the lost .2EX is said: " + c.refusals());
}

// The cues of a file's older lists: kind, pad, place, loop end.
std::multiset<std::string> olderCues(const std::string &bytes)
{
    std::multiset<std::string> out;
    for (const auto &section : infrastructure::rekordbox::AnlzFile::fromBytes(bytes, "a set's file").sections) {
        if (section.fourcc != Pcob) {
            continue;
        }
        for (const auto &cue : infrastructure::rekordbox::AnlzLegacyCueCodec::decodeCues(section.rawBytes)) {
            out.insert((cue.hotCueNumber ? "pad " + std::to_string(cue.hotCueNumber) : std::string("memory")) + " at "
                       + std::to_string(cue.timeMs) + (cue.isLoop ? " to " + std::to_string(cue.loopEndMs) : std::string()));
        }
    }
    return out;
}

void lostDatGetsTheCuesThereNow()
{
    Case c("lost-dat");
    c.backUp(false);
    const Picked lost = c.picked[0];
    domain::Track track;
    std::string analyzePath;
    std::vector<domain::CuePoint> cues;
    for (const auto &one : c.tracks) {
        for (const auto &row : one.catalogRows) {
            if (one.filePath == lost.file && row.format == Rekordbox) {
                track = one;
                analyzePath = row.analysisFile;
                cues = row.cues;
            }
        }
    }
    const auto pad = std::find_if(cues.begin(), cues.end(), [](const auto &cue) {
        return cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 1;
    });
    if (pad == cues.end()) {
        check(false, "19: the track has a hot cue 1");
        return;
    }
    pad->positionMs += 5000.0;
    domain::CuePoint memory;
    memory.kind = domain::CuePoint::Kind::Memory;
    memory.positionMs = 9000.0;
    cues.push_back(memory);
    for (const char *extension : {"DAT", "EXT"}) {
        writeFile(lost.part(extension), readFile(lost.part(extension)));
    }
    infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(c.root / "PIONEER")).writeCuesToAnalysisFile(analyzePath, cues);
    const auto expected = olderCues(readFile(lost.dat));
    const std::string ext = readFile(lost.part("EXT"));
    check(expected.count("memory at 9000") == 1 && expected.size() >= 2, "19: the .DAT has the cues");
    lost.lose({"DAT"});
    c.scan();
    c.choose();
    c.controller->stageAnalysis(c.rowOf(lost));
    check(!c.model->isMetadataStaged(c.indexOf(lost)) && c.model->isAnalysisStaged(c.indexOf(lost)),
          "19: the beat grid alone is ticked");
    c.save();
    const auto now = fs::exists(lost.dat) ? olderCues(readFile(lost.dat)) : std::multiset<std::string>{"no .DAT"};
    std::string has;
    for (const std::string &cue : now) {
        has += cue + "; ";
    }
    check(now == expected, "19: the .DAT's lists have the stick's cues: " + has);
    check(readFile(lost.part("EXT")) == ext, "19: the .EXT is as it was");
    track.format = Rekordbox;
    check(local::StickCueOriginsStore(c.root)
              .find(local::cueOriginsKeyOf(pathToUtf8(c.root / "PIONEER"), track))
              .record.cues.empty(),
          "19: no cue moved, so no line");
}

void engineCuesARoundingAway()
{
    Case c("rounding");
    c.backUp(true);
    const Picked track = c.picked[0];
    const std::string library = pathToUtf8(c.root / "Engine Library");
    std::vector<domain::CuePoint> cues;
    for (const auto &one : c.tracks) {
        for (const auto &row : one.catalogRows) {
            if (one.filePath == track.file && row.format == Rekordbox) {
                std::copy_if(row.cues.begin(), row.cues.end(), std::back_inserter(cues),
                             [](const auto &cue) { return cue.kind == domain::CuePoint::Kind::Hot; });
            }
        }
    }
    {
        infrastructure::engine::LibdjinteropEngineCueWriter writer(library);
        const double shift = writer.cueTimelineShiftMs(track.engineId);
        for (auto &cue : cues) {
            cue.positionMs += 0.5 - shift;
            cue.loopEndMs += cue.isLoop ? 0.5 - shift : 0.0;
        }
        writer.writeEngineStoredCues(track.engineId, cues);
    }
    c.scan();
    c.controller->stage(c.rowOf(track));
    c.save();
    check(hasCueMore(tracksOf(c.root), track.file, Engine), "20: the cues are written to Engine");
    const auto now = infrastructure::engine::LibdjinteropEngineCueWriter(library).storedCues(track.engineId);
    check(!cues.empty() && now.has_value(), "20: Engine has cues");
    for (const auto &was : cues) {
        check(now && std::any_of(now->begin(), now->end(), [&](const auto &cue) {
                  return cue.kind == was.kind && cue.hotCueNumber == was.hotCueNumber
                         && std::abs(cue.positionMs - was.positionMs) < 0.01;
              }),
              "20: pad " + std::to_string(was.hotCueNumber) + " stays at " + std::to_string(was.positionMs));
    }
}

void lostDatBesideAnUnreadableExt()
{
    Case c("unreadable-ext");
    c.backUp(false);
    const Picked lost = c.picked[0];
    std::string ext = readFile(lost.part("EXT"));
    const std::size_t entry = ext.find("PCP2");
    if (entry == std::string::npos) {
        check(false, "21: the .EXT has a cue");
        return;
    }
    ext.replace(entry, 4, "XXXX");
    writeFile(lost.part("EXT"), ext);
    const std::string grid = sectionBytes(lost.dat, Pqtz);
    lost.lose({"DAT"});
    c.scan();
    c.choose();
    check(c.kindOf(lost) == Kind::FillsAGap, "21: the lost .DAT is offered: " + c.refusals());
    c.controller->stageAnalysis(c.rowOf(lost));
    const QVariantMap summary = c.save();
    check(summary.value(QStringLiteral("skipped")).toInt() == 0 && !grid.empty() && sectionBytes(lost.dat, Pqtz) == grid,
          "21: and is back: " + summary.value(QStringLiteral("notes")).toString().toStdString());
    check(readFile(lost.part("EXT")).find("XXXX", entry) == entry, "21: the .EXT's cue list is left as it was");
}

// The track's cues where Seabass moved them to, 30 ms on, in rekordbox's
// files, in Engine and in the backup, and the record that says so.
struct MovedCues
{
    Case &c;
    Picked track;
    std::string key;
    std::string stickPath;
    std::string analyzePath;
    domain::CueOrigins record;

    MovedCues(Case &one, const std::string &at) : c(one), track(one.picked[0])
    {
        const std::string pioneer = pathToUtf8(c.root / "PIONEER");
        std::vector<domain::CuePoint> cues;
        for (const auto &file : c.tracks) {
            for (const auto &row : file.catalogRows) {
                if (file.filePath == track.file && row.format == Rekordbox) {
                    analyzePath = row.analysisFile;
                    cues = row.cues;
                    key = local::cueOriginsKeyOf(pioneer, file);
                }
            }
        }
        stickPath = "/" + pathToGenericUtf8(pathFromUtf8(track.file).lexically_relative(c.root));
        check(!cues.empty() && !key.empty(), at + ": the track has cues");
        auto first = cues;
        first[0].comment = "Drop";
        first[0].color = "#FF0000";
        const auto shifted = [](std::vector<domain::CuePoint> list, double by) {
            for (auto &cue : list) {
                cue.positionMs += by;
                cue.loopEndMs += cue.isLoop ? by : 0.0;
            }
            return list;
        };
        const auto moved = shifted(cues, 30.0);
        record = domain::withCueMoves({key, stickPath, {}}, local::cueOriginsLibraryOf(Rekordbox, analyzePath), first,
                                      moved, "align-cues", 100);
        for (const char *extension : {"DAT", "EXT"}) {
            writeFile(track.part(extension), readFile(track.part(extension)));
        }
        infrastructure::rekordbox::RekordboxCueWriter(pioneer).writeCuesToAnalysisFile(analyzePath, moved);
        infrastructure::engine::LibdjinteropEngineCueWriter engine(pathToUtf8(c.root / "Engine Library"));
        const double shift = engine.cueTimelineShiftMs(track.engineId);
        engine.writeHotCues(track.engineId, moved);
        record = domain::withCueMoves(record, Engine, shifted(first, -shift), shifted(moved, -shift), "align-cues", 100);
        local::StickCueOriginsStore(c.root).keep(record);
        c.tracks = tracksOf(c.root);
    }
    void loseRecords() const { fs::remove_all(local::cueOriginsFile(c.root, key).parent_path()); }
    // The backup's records as kept from the stick the page shows, whose id
    // is not the "library-149" the backups here are made with; and back.
    void keptFromThisStick(bool yes) const
    {
        const std::string id = gui::EditSessionRegistry::instance()
                                   ->libraryIdForPath(gui::pathToQString(c.root / "PIONEER")).toStdString();
        const std::string stick = yes ? local::MetadataStore::stickKeyOf(id, c.root) : "library-149";
        check(sqlExec(local::MetadataStore::defaultDatabasePath(), "UPDATE cue_origins SET stick = '" + stick + "'"),
              "the records are " + stick + "'s");
    }
    // The lost files, the beat grid and the cues, restored.
    void restore(const std::string &at, bool cues = true) const
    {
        c.scan();
        c.choose();
        if (cues) {
            c.controller->stage(c.rowOf(track));
        }
        c.controller->stageAnalysis(c.rowOf(track));
        check(c.model->isMetadataStaged(c.indexOf(track)) == cues && c.model->isAnalysisStaged(c.indexOf(track)),
              at + ": ticked");
        c.save();
    }
    // Whether `now` has the places of every line of `format`, and the cues
    // on the stick go back to them with the names and colours they have.
    bool backIn(const domain::CueOrigins &now, const std::string &format) const
    {
        const std::string library = local::cueOriginsLibraryOf(format, analyzePath);
        int lines = 0;
        for (const auto &was : record.cues) {
            if (was.library != library) {
                continue;
            }
            ++lines;
            if (std::none_of(now.cues.begin(), now.cues.end(), [&](const auto &line) {
                    return line.library == library && line.origin.kind == was.origin.kind
                           && line.origin.hotCueNumber == was.origin.hotCueNumber
                           && std::abs(line.origin.positionMs - was.origin.positionMs) < 1.0
                           && std::abs(line.lastMs - was.lastMs) < 1.0;
                })) {
                return false;
            }
        }
        for (const auto &file : tracksOf(c.root)) {
            for (const auto &row : file.catalogRows) {
                if (file.filePath != track.file || row.format != format || format == Engine) {
                    continue;
                }
                const auto back = domain::restoredCues(now, library, row.cues);
                for (std::size_t i = 0; i < row.cues.size(); ++i) {
                    if (back.cues[i].comment != row.cues[i].comment || back.cues[i].color != row.cues[i].color) {
                        return false;
                    }
                }
            }
        }
        return lines > 0;
    }
};

void cueOriginsComeBack()
{
    Case c("cue-origins");
    const MovedCues moved(c, "22");
    c.backUp(false);
    {
        local::MetadataStore store;
        const std::string stick = local::MetadataStore::stickKeyOf("library-149", c.root);
        check(store.cueOrigins(stick).size() == 1, "22: the record is in the backup");
        {
            const auto own = store.cueOrigins(stick);
            store.keepCueOrigins("another", {{own.begin()->first, own.begin()->second + "x"}});
            check(store.cueOrigins(stick, true) == own, "22: this stick's goes before another's kept later");
            check(store.cueOrigins("a third", true).begin()->second == own.begin()->second + "x", "22: else the newest");
            check(sqlExec(local::MetadataStore::defaultDatabasePath(), "DELETE FROM cue_origins WHERE stick = 'another'"),
                  "22: and away again");
        }
        // A change of it alone is something to keep, once.
        auto again = moved.record;
        again.cues[0].lastUnix = 200;
        local::StickCueOriginsStore(c.root).keep(again);
        local::MetadataSource source;
        source.stickRoot = c.root;
        source.libraryId = "library-149";
        source.wholeStick = c.tracks;
        local::AnalysisBackupOptions options;
        options.libraryId = "library-149";
        application::NullProgressReporter quiet;
        application::CancellationToken cancel;
        const auto run = [&](bool countOnly) {
            options.countOnly = countOnly;
            return local::backUpAnalyses(store, c.tracks, store.rowIdsFor(c.tracks, source), c.root, options, quiet, cancel);
        };
        const auto counted = run(true);
        check(counted.cueOriginsKept == 1 && counted.tracksToKeep == 0, "22: a changed record is counted, apart");
        check(counted.cueOriginsAt.size() == 1 && counted.analysesAt.empty(),
              "22: and named by the track's place in the list, apart from the analyses");
        check(run(false).cueOriginsKept == 1 && run(true).cueOriginsKept == 0, "22: kept, and then no more");
        local::StickCueOriginsStore(c.root).keep(moved.record);
        run(false);
        const fs::path file = local::cueOriginsFile(c.root, moved.key);
        std::string damaged = readFile(file);
        damaged[damaged.size() / 2] ^= 1;
        writeFile(file, damaged);
        const auto broken = run(false);
        check(broken.cueOriginsKept == 0 && !broken.problems.empty() && store.cueOrigins(stick).size() == 1,
              "22: a damaged one is named, and the kept one stays");
        moved.loseRecords();
        check(run(false).cueOriginsKept == 0 && store.cueOrigins(stick).size() == 1, "22: one gone from the stick stays");
    }
    moved.track.lose({"DAT", "EXT", "2EX"});
    bool first = false;
    int writes = 0;
    local::setCueOriginsAfterWriteHookForTesting([&](const std::string &) {
        first = first || (writes++ == 0 && !fs::exists(moved.track.part("EXT")) && !fs::exists(moved.track.dat));
    });
    moved.restore("22");
    local::setCueOriginsAfterWriteHookForTesting({});
    check(first, "22: the record is on the stick before the files with the cues");
    const auto now = local::StickCueOriginsStore(c.root).find(moved.key);
    check(now.status == local::CueOriginsLookup::Status::Found
              && moved.backIn(now.record, Rekordbox),
          "22: the lines are back (" + std::to_string(now.record.cues.size()) + ")");
    {
        // Engine's lines wait: its cues were not written. A run with the
        // stick's shorter record keeps them, its cues being where they say.
        local::MetadataStore store;
        local::MetadataSource source;
        source.stickRoot = c.root;
        source.libraryId = "library-149";
        source.wholeStick = tracksOf(c.root);
        local::AnalysisBackupOptions options;
        options.libraryId = "library-149";
        application::NullProgressReporter quiet;
        application::CancellationToken cancel;
        for (const char *round : {"first", "second"}) {
            const auto kept = local::backUpAnalyses(store, source.wholeStick, store.rowIdsFor(source.wholeStick, source),
                                                    c.root, options, quiet, cancel);
            check(kept.cueOriginsKept == (round == std::string("first") ? 1 : 0), std::string("22: kept on the ") + round);
            const auto blocks = store.cueOrigins(local::MetadataStore::stickKeyOf("library-149", c.root));
            const auto record = blocks.empty() ? domain::CueOrigins{} : local::parseCueOriginsBlock(blocks.begin()->second).record;
            check(moved.backIn(record, Rekordbox) && moved.backIn(record, Engine),
                  std::string("22: every line in the backup, ") + round + " run");
        }
    }
    check(c.session->canUndo(), "22: the save can be undone");
    c.session->undoLastSave();
    waitFor([&] { return !c.session->writing() && !fs::exists(moved.track.dat); }, "22: the undo");
    check(local::StickCueOriginsStore(c.root).find(moved.key).status == local::CueOriginsLookup::Status::None,
          "22: Undo Last Save takes the record away again");
}

void cueOriginsOfAnotherStick()
{
    Case c("cue-origins-other");
    const MovedCues moved(c, "23");
    c.backUp(false);
    check(sqlExec(local::MetadataStore::defaultDatabasePath(), "UPDATE cue_origins SET stick = 'another'"), "23: another stick's");
    moved.loseRecords();
    moved.track.lose({"DAT", "EXT", "2EX"});
    moved.restore("23");
    const auto now = local::StickCueOriginsStore(c.root).find(moved.key);
    check(moved.backIn(now.record, Rekordbox), "23: the lines are there");
}

void cueOriginsOfTheSticksOwn()
{
    Case c("cue-origins-own");
    const MovedCues moved(c, "24");
    c.backUp(false);
    domain::CueOrigins own = moved.record;
    own.cues.resize(1);
    own.cues[0].origin.positionMs += 7.0;
    local::StickCueOriginsStore(c.root).keep(own);
    moved.track.lose({"DAT", "EXT", "2EX"});
    moved.restore("24");
    const auto now = local::StickCueOriginsStore(c.root).find(moved.key).record;
    const std::string library = local::cueOriginsLibraryOf(Rekordbox, moved.analyzePath);
    const auto linesOf = [&](const domain::CueOrigins &record) {
        return std::count_if(record.cues.begin(), record.cues.end(), [&](const auto &line) { return line.library == library; });
    };
    check(std::count(now.cues.begin(), now.cues.end(), own.cues[0]) == 1, "24: the stick's line is as it was");
    check(linesOf(moved.record) > 1 && linesOf(now) == linesOf(moved.record), "24: the other cues have the backup's ("
                                                                                  + std::to_string(linesOf(now)) + ")");
}

void cueOriginsOverADamagedOne()
{
    for (const bool cues : {true, false}) {
        const std::string at = cues ? "25" : "25, files only";
        Case c(cues ? "cue-origins-damaged" : "cue-origins-damaged-files");
        const MovedCues moved(c, at);
        c.backUp(false);
        const fs::path file = local::cueOriginsFile(c.root, moved.key);
        std::string damaged = readFile(file);
        damaged[damaged.size() / 2] ^= 1;
        writeFile(file, damaged);
        moved.keptFromThisStick(true);
        // Files alone come back without cues: the .EXT still has them.
        moved.track.lose({"DAT"});
        if (cues) {
            moved.track.lose({"EXT", "2EX"});
        }
        moved.restore(at, cues);
        check(moved.backIn(local::StickCueOriginsStore(c.root).find(moved.key).record, Rekordbox), at + ": the lines are there");
    }
}

void cueOriginsOfANewerSeabass()
{
    Case c("cue-origins-newer");
    const MovedCues moved(c, "26");
    c.backUp(false);
    const fs::path file = local::cueOriginsFile(c.root, moved.key);
    std::string newer = readFile(file);
    newer.replace(newer.find("\t1\n"), 3, "\t2\n");
    const std::string ours = readFile(file);
    writeFile(file, newer);
    const auto run = [&] {
        local::MetadataStore store;
        local::MetadataSource source;
        source.stickRoot = c.root;
        source.libraryId = "library-149";
        source.wholeStick = c.tracks;
        local::AnalysisBackupOptions options;
        options.libraryId = "library-149";
        application::NullProgressReporter quiet;
        application::CancellationToken cancel;
        return local::backUpAnalyses(store, c.tracks, store.rowIdsFor(c.tracks, source), c.root, options, quiet, cancel);
    };
    const auto named = [](const local::AnalysisBackupSummary &summary) {
        return std::count_if(summary.problems.begin(), summary.problems.end(),
                             [](const std::string &line) { return line.find("newer Seabass") != std::string::npos; });
    };
    const auto first = run();
    check(named(first) == 1 && first.problems.size() == 1, "26: named on the first run ("
                                                               + std::to_string(first.problems.size()) + ")");
    check(run().problems.empty(), "26: and not again");
    moved.track.lose({"DAT"});
    moved.keptFromThisStick(true);
    moved.restore("26", false);
    moved.keptFromThisStick(false);
    check(readFile(file) == newer, "26: files restored, the newer record is as it was");

    writeFile(file, ours);
    check(sqlExec(local::MetadataStore::defaultDatabasePath(), "UPDATE cue_origins SET format = 2, block = 'newer'"),
          "26: a newer block in the backup");
    check(run().cueOriginsKept == 0, "26: nothing to keep over it");
    check(sqlExec(local::MetadataStore::defaultDatabasePath(),
                  "CREATE TABLE seen26 (n INTEGER CHECK (n = 1)); "
                  "INSERT INTO seen26 SELECT COUNT(*) FROM cue_origins WHERE format = 2 AND block = 'newer'"),
          "26: it is as it was");
}

void cueOriginsOfALibraryGone()
{
    Case c("cue-origins-library-gone");
    const MovedCues moved(c, "28");
    c.backUp(false);
    auto tracks = c.tracks;
    for (auto &file : tracks) {
        std::erase_if(file.catalogRows, [](const auto &row) { return row.format == Engine; });
    }
    local::MetadataStore store;
    local::MetadataSource source;
    source.stickRoot = c.root;
    source.libraryId = "library-149";
    source.wholeStick = tracks;
    local::AnalysisBackupOptions options;
    options.libraryId = "library-149";
    application::NullProgressReporter quiet;
    application::CancellationToken cancel;
    const auto run = [&](const domain::CueOrigins &onStick) {
        local::StickCueOriginsStore(c.root).keep(onStick);
        return local::backUpAnalyses(store, tracks, store.rowIdsFor(tracks, source), c.root, options, quiet, cancel)
            .cueOriginsKept;
    };
    const auto kept = [&] {
        const auto blocks = store.cueOrigins(local::MetadataStore::stickKeyOf("library-149", c.root));
        return blocks.empty() ? domain::CueOrigins{} : local::parseCueOriginsBlock(blocks.begin()->second).record;
    };
    domain::CueOrigins device = moved.record;
    std::erase_if(device.cues, [](const auto &line) { return line.library == Engine; });
    device.cues[0].lastBy = "cue-offset";
    check(run(device) == 1 && moved.backIn(kept(), Engine) && moved.backIn(kept(), Rekordbox), "28: Engine's lines stay");
    check(run(device) == 0, "28: and the next run changes nothing");
    domain::CueOrigins own = moved.record;
    std::erase_if(own.cues, [found = false](const auto &line) mutable {
        return line.library == Engine && std::exchange(found, true);
    });
    check(run(own) == 1 && kept() == own, "28: the stick's own line of Engine counts");
}

void cueOriginsMovedSinceTheBackup()
{
    Case c("cue-origins-moved-on");
    const MovedCues moved(c, "27");
    c.backUp(false);
    domain::CueOrigins on = moved.record;
    for (auto &line : on.cues) {
        line.lastMs += 40.0;
        line.lastEndMs += line.origin.isLoop ? 40.0 : 0.0;
    }
    local::StickCueOriginsStore(c.root).keep(on);
    auto tracks = c.tracks;
    for (auto &file : tracks) {
        for (auto &row : file.catalogRows) {
            for (auto &cue : row.cues) {
                cue.positionMs += 40.0;
                cue.loopEndMs += cue.isLoop ? 40.0 : 0.0;
            }
        }
    }
    local::MetadataStore store;
    local::MetadataSource source;
    source.stickRoot = c.root;
    source.libraryId = "library-149";
    source.wholeStick = tracks;
    local::AnalysisBackupOptions options;
    options.libraryId = "library-149";
    application::NullProgressReporter quiet;
    application::CancellationToken cancel;
    const auto run = [&] {
        return local::backUpAnalyses(store, tracks, store.rowIdsFor(tracks, source), c.root, options, quiet, cancel);
    };
    check(run().cueOriginsKept == 1 && run().cueOriginsKept == 0, "27: kept once");
    const auto blocks = store.cueOrigins(local::MetadataStore::stickKeyOf("library-149", c.root));
    const auto kept = blocks.empty() ? domain::CueOrigins{} : local::parseCueOriginsBlock(blocks.begin()->second).record;
    check(moved.backIn(kept, Rekordbox) && moved.backIn(kept, Engine), "27: the stored cues' lines, in both libraries");
    moved.loseRecords();
    moved.track.lose({"DAT", "EXT", "2EX"});
    moved.restore("27");
    check(moved.backIn(local::StickCueOriginsStore(c.root).find(moved.key).record, Rekordbox), "27: restored with them");
}

// Lines that only the backup had when the file was pointed at under another
// name stay under the old one (#269). Two files of one song are one stored
// row: those of one that is not this very file stay away.
void cueOriginsUnderTheOldName()
{
    enum class Old { Gone, OnTheStick, AnotherSticks, OtherAudio, SeenTogether, NoAnalysis, AnotherSticksNow };
    const std::vector<std::pair<Old, std::string>> olds{
        {Old::Gone, "30"},
        {Old::OnTheStick, "30, still a file"},
        {Old::AnotherSticks, "30, another stick's"},
        {Old::OtherAudio, "30, other audio of the song"},
        {Old::SeenTogether, "30, a copy there beside it"},
        {Old::NoAnalysis, "30, no telling which file"},
        {Old::AnotherSticksNow, "30, another stick's under the name now"},
    };
    for (const auto &[old, at] : olds) {
        Case c("cue-origins-old-name-" + std::to_string(static_cast<int>(old)));
        const MovedCues moved(c, at);
        c.backUp(false);
        moved.keptFromThisStick(true);
        std::string name = "contents/where it was.mp3";
        for (const auto &file : c.tracks) {
            if (old == Old::OnTheStick && file.filePath != moved.track.file) {
                name = local::cueOriginsKeyOf(pathToUtf8(c.root / "PIONEER"), file);
            }
        }
        const fs::path db = local::MetadataStore::defaultDatabasePath();
        const std::string own = " WHERE stick_file = '" + moved.key + "'";
        // The backup's analyses: this stick's, and the file's under the old
        // name with its record.
        check(sqlExec(db, "UPDATE analyses SET stick = (SELECT stick FROM cue_origins)"), at + ": the analyses are too");
        check(sqlExec(db, "UPDATE cue_origins SET path_key = '" + name + "'"
                              + (old == Old::AnotherSticks ? ", stick = 'another'" : "")),
              at + ": kept under " + name);
        if (old == Old::SeenTogether || old == Old::OtherAudio || old == Old::OnTheStick) {
            check(sqlExec(db, "INSERT INTO analyses (track_id, library, content_sha, audio_bytes, first_seen, last_seen, "
                              "seen_order, stick_file, stick) SELECT track_id, library, content_sha, audio_bytes"
                                  + std::string(old == Old::OtherAudio   ? " + 1, '2026', '2026'"
                                                : old == Old::OnTheStick ? ", '2026', '2026'"
                                                                         : ", first_seen, last_seen")
                                  + ", seen_order, '" + name + "', stick FROM analyses" + own),
                  at + ": each has its analyses");
        } else if (old != Old::NoAnalysis) {
            check(sqlExec(db, "UPDATE analyses SET stick_file = '" + name + "'" + own), at + ": its analyses too");
        }
        if (old == Old::AnotherSticksNow) {
            domain::CuePoint cue;
            cue.kind = domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 7;
            cue.positionMs = 70000.0;
            auto on = cue;
            on.positionMs += 30.0;
            std::string block = local::serializeCueOrigins(
                domain::withCueMoves({moved.key, moved.stickPath, {}}, Engine, {cue}, {on}, "align-cues", 100));
            check(local::parseCueOriginsBlock(block).status == local::CueOriginsLookup::Status::Found, at + ": a block");
            for (std::size_t q = 0; (q = block.find('\'', q)) != std::string::npos; q += 2) {
                block.insert(q, 1, '\'');
            }
            check(sqlExec(db, "INSERT INTO cue_origins (track_id, stick, path_key, format, block, kept_order) SELECT "
                              "track_id, 'another', '" + moved.key + "', format, '" + block + "', kept_order + 1 "
                              "FROM cue_origins"),
                  at + ": and another stick's");
        }
        moved.loseRecords();
        moved.track.lose({"DAT", "EXT", "2EX"});
        moved.restore(at);
        const auto now = local::StickCueOriginsStore(c.root).find(moved.key);
        check(moved.backIn(now.record, Rekordbox) == (old == Old::Gone),
              at + (old == Old::Gone ? ": the lines are there" : ": those lines do not come"));
    }
}

// One backup, two sticks (#269): this stick's record knows only Engine's
// cues, another stick's knows rekordbox's too. Each cue is asked of this
// stick's first, then of the other's.
void cueOriginsOfTwoSticks()
{
    for (const bool other : {true, false}) {
        const std::string at = other ? "31" : "31, this stick's alone";
        Case c(other ? "cue-origins-two-sticks" : "cue-origins-one-stick");
        const MovedCues moved(c, at);
        c.backUp(false);
        moved.keptFromThisStick(true);
        const fs::path db = local::MetadataStore::defaultDatabasePath();
        const auto quoted = [](std::string block) {
            for (std::size_t q = 0; (q = block.find('\'', q)) != std::string::npos; q += 2) {
                block.insert(q, 1, '\'');
            }
            return "'" + block + "'";
        };
        if (other) {
            check(sqlExec(db, "INSERT INTO cue_origins (track_id, stick, path_key, format, block, kept_order) SELECT "
                              "track_id, 'another', path_key, format, block, kept_order + 1 FROM cue_origins"),
                  at + ": another stick's, kept later");
        }
        domain::CueOrigins own = moved.record;
        std::erase_if(own.cues, [](const domain::CueOrigin &line) { return line.library != Engine; });
        check(!own.cues.empty() && own.cues.size() < moved.record.cues.size(), at + ": this stick's knows Engine's");
        check(sqlExec(db, "UPDATE cue_origins SET block = " + quoted(local::serializeCueOrigins(own))
                              + " WHERE stick <> 'another'"),
              at + ": this stick's record");
        moved.loseRecords();
        moved.track.lose({"DAT", "EXT", "2EX"});
        moved.restore(at);
        const auto now = local::StickCueOriginsStore(c.root).find(moved.key);
        check(moved.backIn(now.record, Rekordbox) == other,
              at + (other ? ": rekordbox's lines come from the other stick" : ": rekordbox's cues have no line"));
    }
}

}  // namespace

void earlyCueOfTheDat()
{
    Case c("early-dat");
    c.backUp(true);
    const Picked lost = c.picked[0];
    domain::CuePoint early;
    early.kind = domain::CuePoint::Kind::Memory;
    early.positionMs = 400.0;
    const auto hasEarly = [&] {
        for (const auto &track : tracksOf(c.root)) {
            for (const auto &row : track.catalogRows) {
                if (track.filePath == lost.file && row.format == Rekordbox) {
                    return std::any_of(row.cues.begin(), row.cues.end(), [](const domain::CuePoint &cue) {
                        return cue.kind == domain::CuePoint::Kind::Memory && std::abs(cue.positionMs - 400.0) < 2.0;
                    });
                }
            }
        }
        return false;
    };
    // Put on after the backup, so no file of the backup has it.
    for (const auto &track : c.tracks) {
        for (const auto &row : track.catalogRows) {
            if (track.filePath == lost.file && row.format == Rekordbox) {
                auto cues = row.cues;
                cues.push_back(early);
                for (const char *extension : {"DAT", "EXT"}) {
                    writeFile(lost.part(extension), readFile(lost.part(extension)));
                }
                infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(c.root / "PIONEER"))
                    .writeCuesToAnalysisFile(row.analysisFile, cues);
            }
        }
    }
    check(hasEarly(), "30: the early cue is on the stick");
    lost.lose({"EXT"});
    check(!hasEarly(), "30: the scan sees none without the .EXT");
    c.scan();
    c.choose();
    c.controller->stage(c.rowOf(lost));
    check(c.model->isMetadataStaged(c.indexOf(lost)) && c.model->isAnalysisStaged(c.indexOf(lost)), "30: both ticked");
    const QVariantMap summary = c.save();
    check(summary.value(QStringLiteral("skipped")).toInt() == 0 && hasCueMore(tracksOf(c.root), lost.file, Rekordbox),
          "30: the backup's cues are back: " + summary.value(QStringLiteral("notes")).toString().toStdString());
    check(hasEarly(), "30: and the early cue is still there");
}

enum class DatList { Kept, Unkept, OfAnotherFile };

void extLostCueMovedSince(DatList kept)
{
    const bool keptList = kept == DatList::Kept;
    const std::string at = kept == DatList::Kept ? "31" : kept == DatList::Unkept ? "32" : "33";
    Case c(kept == DatList::Kept ? "ext-moved" : kept == DatList::Unkept ? "ext-moved-unkept" : "ext-moved-other");
    const Picked lost = c.picked[0];
    std::string analyzePath;
    std::vector<domain::CuePoint> cues;
    for (auto &track : c.tracks) {
        if (track.filePath != lost.file) {
            continue;
        }
        check(track.datCues.has_value(), at + ": the scan read the .DAT's list beside the cues");
        check(application::samePath(track.datCuesFile, track.analysisFile), at + ": of the file the track names");
        if (kept == DatList::Unkept) {
            track.datCues.reset();
        } else if (kept == DatList::OfAnotherFile) {
            // A list kept of another analysis file says nothing of this
            // one's .DAT: no comparison, as with none.
            track.datCuesFile = "/PIONEER/USBANLZ/P000/00000000/ANLZ0000.DAT";
        }
        for (const auto &row : track.catalogRows) {
            if (row.format == Rekordbox) {
                analyzePath = row.analysisFile;
                cues = row.cues;
            }
        }
    }
    const auto hotCue = [](std::vector<domain::CuePoint> &list) {
        return std::find_if(list.begin(), list.end(),
                            [](const auto &cue) { return cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 1; });
    };
    if (hotCue(cues) == cues.end()) {
        check(false, at + ": the track has a hot cue 1");
        return;
    }
    const double first = hotCue(cues)->positionMs;
    c.backUp(true);
    // On a player since: both files have it three seconds on.
    hotCue(cues)->positionMs = first + 3000.0;
    for (const char *extension : {"DAT", "EXT"}) {
        writeFile(lost.part(extension), readFile(lost.part(extension)));
    }
    infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(c.root / "PIONEER")).writeCuesToAnalysisFile(analyzePath, cues);
    lost.lose({"EXT"});
    c.scan();
    c.choose();
    c.controller->stage(c.rowOf(lost));
    check(c.model->isMetadataStaged(c.indexOf(lost)) && c.model->isAnalysisStaged(c.indexOf(lost)), at + ": both ticked");
    const QVariantMap summary = c.save();
    bool back = false;
    domain::Track row;
    for (auto &track : tracksOf(c.root)) {
        for (auto &ref : track.catalogRows) {
            if (track.filePath == lost.file && ref.format == Rekordbox) {
                back = hotCue(ref.cues) != ref.cues.end() && std::abs(hotCue(ref.cues)->positionMs - first) < 2.0;
                row = track;
            }
        }
    }
    check(back, at + ": the backup's cue is back: " + summary.value(QStringLiteral("notes")).toString().toStdString());
    row.format = Rekordbox;
    const auto record = local::StickCueOriginsStore(c.root).find(local::cueOriginsKeyOf(pathToUtf8(c.root / "PIONEER"), row));
    int fromTheDjs = 0;
    for (const auto &line : record.record.cues) {
        if (line.library == Engine) {
            continue;
        }
        if (std::abs(line.origin.positionMs - first - 3000.0) < 2.0 && std::abs(line.lastMs - first) < 2.0) {
            ++fromTheDjs;
            continue;
        }
        check(false, at + ": no line of a place the stick did not have: " + line.library + " "
                         + std::to_string(line.origin.positionMs) + " -> " + std::to_string(line.lastMs));
    }
    check(fromTheDjs == (keptList ? 1 : 0), at + ": lines from the DJ's place to the backup's: " + std::to_string(fromTheDjs));
}

void extLostCueMovedSinceKept()
{
    extLostCueMovedSince(DatList::Kept);
}

void extLostCueMovedSinceUnkept()
{
    extLostCueMovedSince(DatList::Unkept);
}

void extLostCueMovedSinceListOfAnotherFile()
{
    extLostCueMovedSince(DatList::OfAnotherFile);
}

// The catalog cache looks at the analysis files at most once in its window:
// on a clock that stands still, so a slow machine is never past it unasked.
class HeldClock
{
public:
    HeldClock()
    {
        const auto start = std::chrono::steady_clock::now();
        gui::LibraryCatalogCache::instance().setNowFnForTesting([start, on = m_on] { return start + on->load(); });
    }
    ~HeldClock()
    {
        gui::LibraryCatalogCache::instance().setNowFnForTesting([] { return std::chrono::steady_clock::now(); });
    }
    HeldClock(const HeldClock &) = delete;
    HeldClock &operator=(const HeldClock &) = delete;
    void pastTheWindow() { *m_on = m_on->load() + gui::LibraryCatalogCache::analysisCheckWindow() + std::chrono::seconds(1); }

private:
    std::shared_ptr<std::atomic<std::chrono::milliseconds>> m_on =
        std::make_shared<std::atomic<std::chrono::milliseconds>>(std::chrono::milliseconds(0));
};

std::vector<domain::CuePoint> cuesOf(const std::vector<domain::Track> &tracks, const std::string &file,
                                     const std::string &format)
{
    for (const auto &track : tracks) {
        for (const auto &row : track.catalogRows) {
            if (track.filePath == file && row.format == format) {
                return row.cues;
            }
        }
    }
    return {};
}

// `cues` into the track's two files, as a player or an export leaves them.
void writeRekordboxCues(const Case &c, const Picked &track, const std::vector<domain::CuePoint> &cues)
{
    for (const auto &one : c.tracks) {
        for (const auto &row : one.catalogRows) {
            if (one.filePath == track.file && row.format == Rekordbox) {
                for (const char *extension : {"DAT", "EXT"}) {
                    writeFile(track.part(extension), readFile(track.part(extension)));
                }
                infrastructure::rekordbox::RekordboxCueWriter writer(pathToUtf8(c.root / "PIONEER"));
                writer.setNamesNewCues(true);
                writer.writeCuesToAnalysisFile(row.analysisFile, cues);
            }
        }
    }
}

// A named hot cue that rekordbox has and Engine has not, so Engine's cues
// are fewer than the backup's: only then does the comparison offer the
// backup's as the ones to take, and not as the ones that were lost.
constexpr const char *NameEngineLacks = "Drop";
void addCueEngineLacks(Case &c, const Picked &track)
{
    auto cues = cuesOf(c.tracks, track.file, Rekordbox);
    domain::CuePoint more;
    more.kind = domain::CuePoint::Kind::Hot;
    more.hotCueNumber = 7;
    more.positionMs = CueMoreMs;
    more.comment = NameEngineLacks;
    cues.push_back(more);
    writeRekordboxCues(c, track, cues);
    c.tracks = tracksOf(c.root);
}

// A place in the track, in whole milliseconds, with none of its cues near.
double freePlace(const Case &c, const Picked &track)
{
    std::vector<domain::CuePoint> all;
    for (const char *format : {Rekordbox, local::AnalysisLibraryOneLibrary, Engine}) {
        const auto cues = cuesOf(c.tracks, track.file, format);
        all.insert(all.end(), cues.begin(), cues.end());
    }
    double place = 12'000.0;
    while (std::any_of(all.begin(), all.end(), [&](const auto &cue) { return std::abs(cue.positionMs - place) < 2'000.0; })) {
        place += 1'500.0;
    }
    return place;
}

domain::CuePoint memoryCueAt(double positionMs)
{
    domain::CuePoint cue;
    cue.kind = domain::CuePoint::Kind::Memory;
    cue.positionMs = positionMs;
    return cue;
}

// `change` made to the cues Engine has of the track, on its own timeline.
void changeEngineCues(const Case &c, const Picked &track, const std::function<void(std::vector<domain::CuePoint> &)> &change)
{
    infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(c.root / "Engine Library"));
    auto cues = writer.storedCues(track.engineId).value_or(std::vector<domain::CuePoint>{});
    change(cues);
    writer.writeEngineStoredCues(track.engineId, cues);
}

// Engine's main cue, where no library has another cue: the backup then
// knows it as one that Engine alone had.
void giveEngineItsOwnMainCue(Case &c, const Picked &track)
{
    const double place = freePlace(c, track);
    changeEngineCues(c, track, [&](auto &cues) {
        std::erase_if(cues, [](const auto &cue) { return cue.kind == domain::CuePoint::Kind::Memory; });
        cues.push_back(memoryCueAt(place));
    });
    c.tracks = tracksOf(c.root);
}

std::vector<double> memoryCuesOf(const std::vector<domain::CuePoint> &cues)
{
    std::vector<double> places;
    for (const auto &cue : cues) {
        if (cue.kind == domain::CuePoint::Kind::Memory) {
            places.push_back(cue.positionMs);
        }
    }
    return places;
}

enum class LostWhen
{
    BeforeAHeldRead,
    PageOpen,
    PageOpenListedForItsRating,
    // And the cues it had there were not the backup's.
    PageOpenListedWithOtherCues,
    // The page lists it for the cues Engine lost before.
    PageOpenEngineLostItsBefore
};

void filesLostBetweenTheReads(LostWhen when)
{
    const std::string at = when == LostWhen::BeforeAHeldRead ? "36, before the page's read, which the cache answers"
        : when == LostWhen::PageOpen                         ? "36, while the page is open"
        : when == LostWhen::PageOpenListedForItsRating       ? "36, while the page is open and lists it"
        : when == LostWhen::PageOpenListedWithOtherCues      ? "36, while the page is open and lists it with other cues"
                                                             : "36, while the page is open and lists Engine's lost cues";
    Case c("between-the-reads-" + std::to_string(static_cast<int>(when)));
    const Picked lost = c.picked[0];
    const bool engineLost = when == LostWhen::PageOpenEngineLostItsBefore;
    const bool otherCues = when == LostWhen::PageOpenListedWithOtherCues;
    if (engineLost) {
        giveEngineItsOwnMainCue(c, lost);
    }
    addCueEngineLacks(c, lost);
    const auto rekordboxWas = cuesOf(c.tracks, lost.file, Rekordbox);
    const auto oneLibraryWas = cuesOf(c.tracks, lost.file, local::AnalysisLibraryOneLibrary);
    const auto engineWas = cuesOf(c.tracks, lost.file, Engine);
    const auto datWas = olderCues(readFile(lost.dat));
    check(hasCueMore(c.tracks, lost.file, Rekordbox) && !hasCueMore(c.tracks, lost.file, Engine) && !engineWas.empty()
              && !datWas.empty(),
          at + ": rekordbox has a cue that Engine lacks");
    const bool rated = when == LostWhen::PageOpenListedForItsRating || otherCues;
    const bool listed = rated || engineLost;
    if (rated) {
        c.ratedFile = lost.file;
    }
    c.backUp(false);
    if (engineLost) {
        check(memoryCuesOf(engineWas).size() == 1, at + ": Engine has a main cue of its own");
        changeEngineCues(c, lost, [](auto &cues) { cues.clear(); });
    }
    if (otherCues) {
        // One moved and one more, so the stick's are the ones to keep.
        const double place = freePlace(c, lost);
        auto cues = rekordboxWas;
        for (auto &cue : cues) {
            if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 7) {
                cue.positionMs = place;
            }
        }
        cues.push_back(memoryCueAt(place + 700.0));
        writeRekordboxCues(c, lost, cues);
    }

    HeldClock clock;
    if (when == LostWhen::BeforeAHeldRead) {
        tracksOf(c.root);
        lost.lose({"DAT", "EXT", "2EX"});
        c.scan(/*asHeld=*/true);
    } else {
        c.scan();
        lost.lose({"DAT", "EXT", "2EX"});
    }
    check((c.indexOf(lost) >= 0) == listed, at + ": the page's read saw the cues, so it offers none");
    if (c.indexOf(lost) >= 0) {
        const auto &proposal = c.model->proposals()[static_cast<std::size_t>(c.indexOf(lost))];
        check(proposal.cuesOffered == engineLost && proposal.cuesConflict == otherCues,
              at + ": what the list offers of the cues, and whether they differ");
    }
    clock.pastTheWindow();
    c.choose();
    check(c.kindOf(lost) == Kind::FillsAGap && c.model->isAnalysisStaged(c.indexOf(lost)),
          at + ": the lost files are offered and ticked: " + c.refusals());
    if (c.indexOf(lost) >= 0) {
        // The cues that went with the files are not there to be replaced.
        const auto &proposal = c.model->proposals()[static_cast<std::size_t>(c.indexOf(lost))];
        const auto gone = proposal.replaced(true);
        check(gone.cues == 0 && gone.cueNames == 0 && !proposal.cuesConflict,
              at + ": no cue is said to be replaced (" + std::to_string(gone.cues) + ")");
    }
    // Select All leaves a track whose rating would be replaced to the DJ.
    if (rated) {
        c.controller->stage(c.rowOf(lost));
    } else {
        c.controller->stageAll();
    }
    const QString staged = c.model->stagedChanges(c.indexOf(lost)).join(QLatin1Char(' '));
    check(staged.contains(QStringLiteral("metadata-restore:rekordbox:")),
          at + ": the cues are ticked with them: " + staged.toStdString());
    // A rating goes into Engine too.
    check(rated || staged.contains(QStringLiteral("metadata-restore:engine:")) == engineLost,
          at + ": and Engine only for what the list offers it: " + staged.toStdString());
    const std::string notes = c.save().value(QStringLiteral("notes")).toString().toStdString();

    const auto now = tracksOf(c.root);
    check(fs::exists(lost.dat) && fs::exists(lost.part("EXT")), at + ": the files are back: " + notes);
    check(notes.find("without the backup's cue points") == std::string::npos, at + ": and nothing is said to stay out: " + notes);
    check(cuesIn(now, lost.file, Rekordbox) == rekordboxWas.size() && hasCueMore(now, lost.file, Rekordbox),
          at + ": DeviceLibrary has its cues (" + std::to_string(cuesIn(now, lost.file, Rekordbox)) + " of "
              + std::to_string(rekordboxWas.size()) + ")");
    check(cuesIn(now, lost.file, local::AnalysisLibraryOneLibrary) == oneLibraryWas.size() && !oneLibraryWas.empty(),
          at + ": OneLibrary too");
    for (const char *format : {Rekordbox, local::AnalysisLibraryOneLibrary}) {
        const auto cues = cuesOf(now, lost.file, format);
        check(std::any_of(cues.begin(), cues.end(), [](const auto &cue) { return cue.comment.starts_with(NameEngineLacks); }),
              at + ": with its name, in " + format);
    }
    const auto datNow = fs::exists(lost.dat) ? olderCues(readFile(lost.dat)) : std::multiset<std::string>{};
    check(datNow == datWas, at + ": the .DAT's older lists too (" + std::to_string(datNow.size()) + " of "
                                + std::to_string(datWas.size()) + ")");
    const auto engineNow = cuesOf(now, lost.file, Engine);
    if (engineLost) {
        const auto main = memoryCuesOf(engineNow);
        check(engineNow.size() >= engineWas.size() && main.size() == 1 && memoryCuesOf(engineWas).size() == 1
                  && std::abs(main.front() - memoryCuesOf(engineWas).front()) < 2.0,
              at + ": Engine has its cues again, its main cue too (" + std::to_string(engineNow.size()) + " of "
                  + std::to_string(engineWas.size()) + ")");
        return;
    }
    check(engineNow.size() == engineWas.size() && !hasCueMore(now, lost.file, Engine),
          at + ": Engine's cues are as they were");
}

void cuesLostBetweenTheReads()
{
    for (const LostWhen when : {LostWhen::BeforeAHeldRead, LostWhen::PageOpen, LostWhen::PageOpenListedForItsRating,
                                LostWhen::PageOpenListedWithOtherCues, LostWhen::PageOpenEngineLostItsBefore}) {
        filesLostBetweenTheReads(when);
    }
}

void filesLostWhileEngineGotACue()
{
    Case c("lost-and-newer-in-engine");
    const Picked lost = c.picked[0];
    addCueEngineLacks(c, lost);
    // Two cues more than Engine, so that with its new one Engine still has
    // fewer than the backup.
    auto cues = cuesOf(c.tracks, lost.file, Rekordbox);
    cues.push_back(memoryCueAt(freePlace(c, lost)));
    writeRekordboxCues(c, lost, cues);
    c.tracks = tracksOf(c.root);
    const auto rekordboxWas = cuesOf(c.tracks, lost.file, Rekordbox);
    const auto engineWas = cuesOf(c.tracks, lost.file, Engine);
    domain::CuePoint newer;
    newer.kind = domain::CuePoint::Kind::Hot;
    newer.positionMs = freePlace(c, lost);
    const auto taken = [&](int pad) {
        const auto onPad = [&](const auto &cue) { return cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == pad; };
        return std::any_of(rekordboxWas.begin(), rekordboxWas.end(), onPad)
            || std::any_of(engineWas.begin(), engineWas.end(), onPad);
    };
    newer.hotCueNumber = 8;
    while (newer.hotCueNumber > 0 && taken(newer.hotCueNumber)) {
        --newer.hotCueNumber;
    }
    check(newer.hotCueNumber > 0, "37, a cue new in Engine: there is a free pad");
    c.backUp(false);

    HeldClock clock;
    c.scan();
    lost.lose({"DAT", "EXT", "2EX"});
    changeEngineCues(c, lost, [&](auto &engines) { engines.push_back(newer); });
    clock.pastTheWindow();
    c.choose();
    check(c.kindOf(lost) == Kind::FillsAGap, "37, a cue new in Engine: the lost files are offered: " + c.refusals());
    c.controller->stageAll();
    const std::string staged = c.model->stagedChanges(c.indexOf(lost)).join(QLatin1Char(' ')).toStdString();
    check(staged.find("metadata-restore:rekordbox:") != std::string::npos
              && staged.find("metadata-restore:engine:") == std::string::npos,
          "37, a cue new in Engine: the backup's cues are for rekordbox alone: " + staged);
    c.save();
    const auto now = tracksOf(c.root);
    const auto rekordboxNow = cuesOf(now, lost.file, Rekordbox);
    const auto engineNow = cuesOf(now, lost.file, Engine);
    const auto isNewer = [&](const auto &cue) {
        return cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == newer.hotCueNumber;
    };
    check(rekordboxNow.size() == rekordboxWas.size() && hasCueMore(now, lost.file, Rekordbox)
              && std::none_of(rekordboxNow.begin(), rekordboxNow.end(), isNewer),
          "37, a cue new in Engine: rekordbox has the backup's cues (" + std::to_string(rekordboxNow.size()) + " of "
              + std::to_string(rekordboxWas.size()) + ")");
    check(engineNow.size() == engineWas.size() + 1 && !hasCueMore(now, lost.file, Engine)
              && std::any_of(engineNow.begin(), engineNow.end(), isNewer),
          "37, a cue new in Engine: Engine has its own and the new one (" + std::to_string(engineNow.size()) + ")");
}

void cuesTakenOffWhileThePageIsOpen()
{
    filesLostWhileEngineGotACue();
    Case c("taken-off");
    const Picked track = c.picked[0];
    const auto without = cuesOf(c.tracks, track.file, Rekordbox);
    addCueEngineLacks(c, track);
    const std::string grid = sectionBytes(track.dat, Pqtz);
    c.backUp(false);

    HeldClock clock;
    c.scan();
    analyseAgain(track.dat, track.part("EXT"));
    writeRekordboxCues(c, track, without);
    clock.pastTheWindow();
    c.choose();
    check(c.kindOf(track) == Kind::Replaces && !c.model->isStaged(c.indexOf(track)),
          "37: another beat grid, for the DJ to tick: " + c.refusals());
    c.controller->stageAnalysis(c.rowOf(track));
    check(c.model->isAnalysisStaged(c.indexOf(track)) && !c.model->isMetadataStaged(c.indexOf(track)),
          "37: the beat grid alone is ticked");
    c.controller->stageAll();
    check(!c.model->isMetadataStaged(c.indexOf(track)), "37: Select All adds no cues to it");
    const std::string notes = c.save().value(QStringLiteral("notes")).toString().toStdString();
    check(notes.find("without the backup's cue points") == std::string::npos, "37: no lost file, nothing to say: " + notes);
    const auto now = tracksOf(c.root);
    check(!grid.empty() && sectionBytes(track.dat, Pqtz) == grid, "37: the beat grid is back");
    check(cuesIn(now, track.file, Rekordbox) == without.size() && !hasCueMore(now, track.file, Rekordbox),
          "37: the cues are the ones the player left (" + std::to_string(cuesIn(now, track.file, Rekordbox)) + " of "
              + std::to_string(without.size()) + ")");
}

void cuesLeftUnticked(bool engineOnTheStick)
{
    Case c(engineOnTheStick ? "cues-unticked" : "cues-unticked-no-engine");
    const Picked lost = c.picked[0];
    c.backUp(false);
    if (!engineOnTheStick) {
        fs::remove_all(c.root / "Engine Library");
    }
    lost.lose({"DAT", "EXT", "2EX"});
    c.scan();
    c.choose();
    check(c.model->isAnalysisStaged(c.indexOf(lost)) && !c.model->isMetadataStaged(c.indexOf(lost)),
          "38: the beat grid alone is ticked");
    const std::string notes = c.save().value(QStringLiteral("notes")).toString().toStdString();
    check(fs::exists(lost.part("EXT")) && cuesIn(tracksOf(c.root), lost.file, Rekordbox) == 0,
          "38: the files are back, without cues");
    // Undo Last Save takes back every track of the save, so it comes last.
    const auto again = notes.find("still listed in Restore Metadata");
    const auto undo = notes.find("Undo Last Save");
    check(notes.find("without the backup's cue points") != std::string::npos && again != std::string::npos
              && undo != std::string::npos && again < undo,
          "38: the summary says so, and what to do, the least first: " + notes);
    check((notes.find("Sync Cue Points") != std::string::npos) == engineOnTheStick,
          "38: Sync Cue Points only where the stick has an Engine library: " + notes);
}

void cuesLeftUntickedAreSaid()
{
    cuesLeftUnticked(true);
    cuesLeftUnticked(false);
}

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: metadata_restore_lost_files_test <tests/fixtures/cue-offsets/stick> [case]\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    fixture = pathFromUtf8(argv[1]);
    scratch = testing::scratchRoot() / "metadata_restore_lost_files_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QCoreApplication app(argc, argv);

    const std::vector<std::function<void()>> cases{
        everythingTicked, detailedWaveformsOff, backupWithoutTheAnalysisPart,   withoutTheChoice,     goneDuringTheSave,
        cuesEngineStillHas, fullerRecord,         replaceWithoutTheExt, oneLibraryRefused,
        copiesThatCannotBeTold, twoBackupsOfOneSet, refusedStaging,
        noOriginsFromFilesPutBack, gridTickedAfterTheRating, cuesBehindAReplace, whatTheRowSays,
        olderBackupBesideAHealthySet, originOfTheCueStillThere, lost2exOneLibraryKnows, lostDatGetsTheCuesThereNow,
        engineCuesARoundingAway, lostDatBesideAnUnreadableExt, cueOriginsComeBack,
        cueOriginsOfAnotherStick, cueOriginsOfTheSticksOwn, cueOriginsOverADamagedOne,
        cueOriginsOfANewerSeabass, cueOriginsMovedSinceTheBackup,
        cueOriginsOfALibraryGone, earlyCueOfTheDat, cueOriginsUnderTheOldName, cueOriginsOfTwoSticks,
        extLostCueMovedSinceKept, extLostCueMovedSinceUnkept,
        extLostCueMovedSinceListOfAnotherFile, cuesLostBetweenTheReads, cuesTakenOffWhileThePageIsOpen,
        cuesLeftUntickedAreSaid};
    const int only = argc > 2 ? std::atoi(argv[2]) : 0;
    for (std::size_t i = 0; i < cases.size(); ++i) {
        if (only == 0 || static_cast<std::size_t>(only) == i + 1) {
            cases[i]();
        }
    }
    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "metadata_restore_lost_files_test: all cases passed" << std::endl;
    return 0;
}
