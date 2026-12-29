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
// 9. Cues that would replace a rekordbox list that could not be read (#446)
//    are left out of Select All, which says so; ticked by hand they go.
// 10. So are tracks where something the stick has now would be replaced
//    (#463); one message for both reasons, naming what else is to choose.
// 11. A track that changed on the stick since it was chosen (#425) is left
//    out of it too, said in the same message; ticked by hand it goes.
// 12. With a library on the stick unread (#661) its tracks are listed, and only
//    a tick by hand restores them; OneLibrary's own rating and comment stay,
//    also where it can be read again at the save; and one that fails only when
//    the beat grids are compared is named too.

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
#include "gui/library_catalog_cache.hpp"
#include "gui/metadata_backup_controller.hpp"
#include "gui/metadata_restore_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/metadata_analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/stick_backup/library_catalog_mtime.hpp"
#include "engine_rates_fixture.hpp"  // after the headers that bring sqlcipher_dyn.hpp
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

// 8. A pad from the DJ's hands through Metadata Backup and Restore (#280,
//    #282), each step through the controllers.
void padsThroughTheApp(const fs::path &fixture, const fs::path &scratch, gui::EditSessionRegistry &registry)
{
    // Not the home all tests share under ctest: a backup another run left
    // there has its own pads.
    testing::detail::setPathEnv("SEABASS_HOME", scratch / "pads-home");
    const fs::path root = scratch / "pads-stick";
    fs::copy(fixture, root, fs::copy_options::recursive);
    const QString libraryPath = gui::pathToQString(root / "PIONEER");
    const QString libraryId = registry.libraryIdForPath(libraryPath);

    // A track in rekordbox and Engine.
    domain::Track track;
    std::string rekordboxSet;
    std::string engineId;
    for (const auto &one : tracksOf(root)) {
        rekordboxSet.clear();
        engineId.clear();
        for (const auto &row : one.catalogRows) {
            if (row.format == "rekordbox" && !row.cues.empty()) {
                rekordboxSet = row.analysisFile;
            } else if (row.format == "engine") {
                engineId = row.sourceId;
            }
        }
        if (!rekordboxSet.empty() && !engineId.empty()) {
            track = one;
            break;
        }
    }
    check(!track.filePath.empty(), "8: a track with cues in rekordbox and Engine");
    if (track.filePath.empty()) {
        return;
    }
    const auto cue = [](int pad, double ms) {
        domain::CuePoint one;
        one.kind = pad ? domain::CuePoint::Kind::Hot : domain::CuePoint::Kind::Memory;
        one.hotCueNumber = pad;
        one.positionMs = ms;
        return one;
    };
    // What the DJ does on a player or in rekordbox.
    const auto set = [&](const std::vector<domain::CuePoint> &rekordbox, const std::vector<domain::CuePoint> &engine) {
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(root / "PIONEER")).writeCuesToAnalysisFile(rekordboxSet, rekordbox);
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(root / "Engine Library")).writeHotCues(engineId, engine);
        infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(root / "PIONEER")).writeCuesForPath(track.filePath, rekordbox);
        // In life it happens elsewhere, with the stick out.
        gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(root));
    };
    const auto padAt = [&](int pad, const std::string &format) {
        for (const auto &one : tracksOf(root)) {
            for (const auto &row : one.catalogRows) {
                for (const auto &has : row.cues) {
                    if (one.filePath == track.filePath && row.format == format && has.kind == domain::CuePoint::Kind::Hot
                        && has.hotCueNumber == pad) {
                        return std::lround(has.positionMs / 1000.0);
                    }
                }
            }
        }
        return -1L;
    };
    // Backs up what the page offers, as Save does; the cues it offered for
    // the track.
    const auto backUp = [&] {
        gui::MetadataBackupController backup;
        backup.selectStick(libraryPath, libraryId, QStringLiteral("PADS"));
        waitFor([&] { return backup.hasScanned() && !backup.busy(); }, "8: the backup's scan");
        bool offered = false;
        for (const auto &proposal : backup.proposals()->proposals()) {
            offered = offered || (proposal.stickTrack.filePath == track.filePath && proposal.cuesOffered);
        }
        backup.stageAllForAdd();
        if (backup.dirty()) {
            bool completed = false;
            QObject::connect(&backup, &gui::MetadataBackupController::saveCompleted, [&] { completed = true; });
            backup.save();
            waitFor([&] { return completed && !backup.busy(); }, "8: the backup");
        }
        return offered;
    };
    gui::MetadataRestoreController restore;
    auto *session = registry.sessionFor(libraryId);
    session->setLibraryPaths(libraryPath, gui::pathToQString(root / "Engine Library"));
    bool finished = false;
    QString error;
    QObject::connect(session, &gui::LibraryEditSession::saveFinished, [&](const QVariantMap &summary) {
        finished = true;
        error = summary.value(QStringLiteral("error")).toString();
    });
    const auto scan = [&] {
        restore.scan(libraryPath);
        waitFor([&] { return !restore.busy(); }, "8: the restore's scan");
        const auto &proposals = restore.proposals()->proposals();
        for (std::size_t i = 0; i < proposals.size(); ++i) {
            if (proposals[i].stickTrack.filePath == track.filePath) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto save = [&] {
        finished = false;
        session->save();
        waitFor([&] { return finished && !restore.busy(); }, "8: the restore's save");
        check(error.isEmpty(), "8: saved: " + error.toStdString());
    };

    // Pad 3 is Engine's copy of rekordbox's memory cue.
    set({cue(1, 10'000), cue(0, 30'000)}, {cue(1, 10'000), cue(3, 30'000)});
    backUp();
    // Then the DJ sets it in rekordbox too: the file's cues together are the
    // same as before, and the backup still takes it.
    set({cue(1, 10'000), cue(3, 30'000), cue(0, 30'000)}, {cue(1, 10'000), cue(3, 30'000)});
    check(backUp(), "8: the pad is offered to the backup now that it is rekordbox's");
    set({cue(1, 10'000), cue(0, 30'000)}, {cue(1, 10'000)});
    check(scan() >= 0, "8: the lost pad is offered");
    restore.stageAll();
    save();
    check(padAt(3, "rekordbox") == 30 && padAt(3, "engine") == 30, "8: pad 3 is back in rekordbox ("
              + std::to_string(padAt(3, "rekordbox")) + " s) and Engine (" + std::to_string(padAt(3, "engine")) + " s)");

    // rekordbox loses it, and Engine has it elsewhere: the DJ is asked.
    for (const bool engine : {false, true}) {
        const std::string which = engine ? "8, Engine's: " : "8, rekordbox's: ";
        set({cue(1, 10'000)}, {cue(1, 10'000), cue(3, 45'000)});
        const int row = scan();
        // The fixture has questions of its own: four files of one song with
        // different cues share a row of the backup.
        const int questions = restore.padQuestions();
        check(row >= 0 && restore.proposals()->proposals()[static_cast<std::size_t>(std::max(0, row))].padsOpen(),
              which + "a question");
        if (row < 0) {
            return;
        }
        restore.stageAll();
        check(!restore.proposals()->isMetadataStaged(row), which + "Select All does not answer it");
        restore.answerPads(row, !engine);
        restore.answerPads(row, engine);
        check(restore.proposals()->isMetadataStaged(row) && restore.padQuestions() == questions - 1, which + "answered and ticked");
        save();
        const long at = engine ? 45 : 30;
        check(padAt(3, "rekordbox") == at && padAt(3, "engine") == at && padAt(1, "rekordbox") == 10,
              which + "both have it there: rekordbox " + std::to_string(padAt(3, "rekordbox")) + " s, Engine "
                  + std::to_string(padAt(3, "engine")) + " s");
    }

    // #425: ticked, then the DJ sets another pad on the track. The save leaves
    // it alone; read again it is marked, not ticked, and Select All leaves it.
    set({cue(1, 10'000)}, {cue(1, 10'000)});
    auto *model = restore.proposals();
    int row = scan();
    check(row >= 0 && !model->changedSinceChosen(row), "8, changed: the lost pad is offered, unmarked");
    if (row < 0) {
        return;
    }
    restore.stage(model->rowOfSourceIndex(row));
    check(model->isMetadataStaged(row), "8, changed: ticked");
    // In both libraries: one left as it was would get its pad back.
    set({cue(1, 10'000), cue(5, 50'000)}, {cue(1, 10'000), cue(5, 50'000)});
    save();
    for (const std::string format : {"rekordbox", "engine"}) {
        check(padAt(5, format) == 50 && padAt(3, format) == -1,
              "8, changed: the save left the track as the DJ made it in " + format + ": pad 5 at "
                  + std::to_string(padAt(5, format)) + " s, pad 3 at " + std::to_string(padAt(3, format)) + " s");
    }
    row = scan();
    check(row >= 0 && model->changedSinceChosen(row) && !model->isStaged(row), "8, changed: listed again, marked and not ticked: row " + std::to_string(row));
    restore.stageAll();
    check(row >= 0 && !model->isStaged(row), "8, changed: Select All leaves it");
    restore.unstageAll();
}

// A library's database put aside with what SQLite keeps beside it, a file that
// is none in its place, and back again.
class UnreadLibrary
{
public:
    UnreadLibrary(const fs::path &root, const std::string &format, const fs::path &aside)
        : m_root(root)
        , m_file(format == "engine" ? root / "Engine Library" / "Database2" / "m.db"
                                    : root / "PIONEER" / "rekordbox" / (format == "rekordbox" ? "export.pdb" : "exportLibrary.db"))
        , m_aside(aside)
    {
        fs::remove_all(m_aside);
        fs::create_directories(m_aside);
        move(m_file.parent_path(), m_aside);
        check(fs::exists(m_aside / m_file.filename()), "12: put aside: " + pathToUtf8(m_file));
        std::ofstream(m_file, std::ios::binary) << "this is no library at all";
        gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(m_root));
    }
    ~UnreadLibrary()
    {
        putBack();
    }
    UnreadLibrary(const UnreadLibrary &) = delete;
    UnreadLibrary &operator=(const UnreadLibrary &) = delete;

    void putBack()
    {
        if (!fs::exists(m_aside / m_file.filename())) {
            return;
        }
        for (const char *beside : {"", "-wal", "-shm", "-journal"}) {
            fs::remove(m_file.parent_path() / named(beside));
        }
        move(m_aside, m_file.parent_path());
        gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(m_root));
    }

private:
    fs::path named(const char *beside) const
    {
        return pathFromUtf8(pathToUtf8(m_file.filename()) + beside);
    }
    void move(const fs::path &from, const fs::path &to) const
    {
        for (const char *beside : {"", "-wal", "-shm", "-journal"}) {
            if (fs::exists(from / named(beside))) {
                fs::rename(from / named(beside), to / named(beside));
            }
        }
    }

    fs::path m_root;
    fs::path m_file;
    fs::path m_aside;
};

// 12. #661, through the controller and a real save.
void withALibraryUnread(const fs::path &fixture, const fs::path &scratch, gui::EditSessionRegistry &registry)
{
    testing::detail::setPathEnv("SEABASS_HOME", scratch / "unread-home");
    const fs::path root = scratch / "unread-stick";
    fs::copy(fixture, root, fs::copy_options::recursive);
    testing::giveRowsASampleRate(root / "Engine Library");
    testing::dateLibraryBack(root);
    const std::string pioneer = pathToUtf8(root / "PIONEER");
    const QString libraryPath = gui::pathToQString(root / "PIONEER");
    const QString libraryId = registry.libraryIdForPath(libraryPath);

    // A track in all three libraries, with no rating or comment in any.
    domain::Track track;
    std::string rekordboxSet;
    std::string engineId;
    for (const auto &one : tracksOf(root)) {
        std::string set;
        std::string id;
        bool oneLibrary = false;
        bool blank = true;
        for (const auto &row : one.catalogRows) {
            set = row.format == "rekordbox" && !row.cues.empty() ? row.analysisFile : set;
            id = row.format == "engine" ? row.sourceId : id;
            oneLibrary = oneLibrary || row.format == "onelibrary";
            blank = blank && !row.annotation.rating && row.annotation.comment.empty();
        }
        if (!set.empty() && !id.empty() && oneLibrary && blank) {
            track = one;
            rekordboxSet = set;
            engineId = id;
            break;
        }
    }
    check(!track.filePath.empty(), "12: a track in all three libraries, without a rating or a comment");
    if (track.filePath.empty()) {
        return;
    }
    const auto pad = [](int number, double ms) {
        domain::CuePoint one;
        one.kind = domain::CuePoint::Kind::Hot;
        one.hotCueNumber = number;
        one.positionMs = ms;
        return one;
    };
    const auto set = [&](const std::vector<domain::CuePoint> &rekordbox, const std::vector<domain::CuePoint> &engine) {
        infrastructure::rekordbox::RekordboxCueWriter(pioneer).writeCuesToAnalysisFile(rekordboxSet, rekordbox);
        infrastructure::onelibrary::OneLibraryCueWriter(pioneer).writeCuesForPath(track.filePath, rekordbox);
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(root / "Engine Library")).writeHotCues(engineId, engine);
        gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(root));
    };

    // The backup: pads 1 and 3, two stars and a comment.
    set({pad(1, 10'000), pad(3, 30'000)}, {pad(1, 10'000), pad(3, 30'000)});
    {
        std::vector<domain::Track> kept;
        for (domain::Track one : tracksOf(root)) {
            if (one.filePath == track.filePath) {
                one.rating = 2;
                one.comment = "the backup's";
                kept.push_back(std::move(one));
            }
        }
        local::MetadataStore store;
        local::MetadataSource source;
        source.stickRoot = root;
        source.libraryId = "library-661";
        source.stickLabel = "FIX661";
        source.wholeStick = kept;
        source.catalogModifiedAt = infrastructure::stick_backup::libraryCatalogModifiedAt(root);
        application::NullProgressReporter quiet;
        application::CancellationToken cancel;
        store.store(kept, source, quiet, cancel);
        check(store.trackCount() == 1, "12: backed up");
    }

    MetadataRestoreController restore;
    auto *model = restore.proposals();
    auto *session = registry.sessionFor(libraryId);
    session->setLibraryPaths(libraryPath, gui::pathToQString(root / "Engine Library"));
    QStringList said;
    QObject::connect(&restore, &MetadataRestoreController::actionFeedback, [&](const QString &message, bool) { said << message; });
    const auto scan = [&](const std::string &what) {
        restore.scan(libraryPath);
        waitFor([&] { return !restore.busy(); }, what + ": the scan");
        for (int i = 0; i < model->totalCount(); ++i) {
            if (model->proposals()[static_cast<std::size_t>(i)].stickTrack.filePath == track.filePath) {
                return i;
            }
        }
        return -1;
    };
    const auto listed = [&](int row, const std::string &what) {
        check(row >= 0, what + ": the track is listed: " + restore.errorMessage().toStdString());
        return row >= 0;
    };
    const auto at = [&](int index) -> const domain::MetadataRestoreProposal & {
        return model->proposals()[static_cast<std::size_t>(index)];
    };

    const auto leftToThePerson = [&](const std::string &library) {
        const std::string what = "12, " + library + " unread";
        if (library == "engine") {
            // Engine's own, newer: pad 3 elsewhere, four stars.
            set({pad(1, 10'000)}, {pad(1, 10'000), pad(3, 45'000)});
            infrastructure::onelibrary::OneLibraryCueWriter(pioneer).writeAnnotationForPath(track.filePath, 0, std::string());
            infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(root / "Engine Library"))
                .writeAnnotation(engineId, 4, std::string("Engine's"));
        } else {
            set({pad(1, 10'000)}, {pad(1, 10'000)});
        }
        UnreadLibrary unread(root, library, scratch / "unread-aside");
        const int row = scan(what);
        if (!listed(row, what)) {
            return;
        }
        check(restore.catalogsUnreadable() == QStringList{QString::fromStdString(library)},
              what + ": named: " + restore.catalogsUnreadable().join(QLatin1Char(',')).toStdString());
        check(at(row).cuesOffered && at(row).ratingOffered && at(row).commentOffered && at(row).metadataGoes(false),
              what + ": everything is offered");
        check(!at(row).replaced(false).any() && at(row).cannotCompare(), what + ": nothing is seen to go, and it cannot be compared");
        said.clear();
        restore.stageAll();
        check(!model->isStaged(row), what + ": Select All leaves it");
        check(said.size() == 1 && said[0].contains(QStringLiteral("couldn't read ") + gui::unreadLibraryNames({library}))
                  && said[0].contains(QStringLiteral("by hand")),
              what + ": and says why: " + said.join(QStringLiteral(" | ")).toStdString());
        restore.stage(model->rowOfSourceIndex(row));
        check(model->isMetadataStaged(row), what + ": ticked by hand, it is staged");
        restore.unstageAll();

        unread.putBack();
        scan(what + ", read again");
        const auto &all = model->proposals();
        check(restore.hasScanned() && restore.catalogsUnreadable().isEmpty()
                  && std::none_of(all.begin(), all.end(), [](const auto &p) { return p.cannotCompare(); }),
              what + ": read again, it is compared");
    };
    leftToThePerson("rekordbox");

    // OneLibrary unread at the look and back at the save: its own stay.
    {
        const std::string what = "12, OneLibrary unread";
        set({pad(1, 10'000)}, {pad(1, 10'000)});
        infrastructure::onelibrary::OneLibraryCueWriter(pioneer).writeAnnotationForPath(track.filePath, 5, std::string("OneLibrary's"));
        UnreadLibrary unread(root, "onelibrary", scratch / "unread-aside");
        const int row = scan(what);
        if (!listed(row, what)) {
            return;
        }
        check(restore.catalogsUnreadable() == QStringList{QStringLiteral("onelibrary")}, what + ": named");
        restore.stage(model->rowOfSourceIndex(row));
        check(model->isMetadataStaged(row), what + ": the cues can be ticked");
        unread.putBack();
        bool finished = false;
        QString error;
        const auto saved = QObject::connect(session, &gui::LibraryEditSession::saveFinished, [&](const QVariantMap &summary) {
            finished = true;
            error = summary.value(QStringLiteral("error")).toString();
        });
        session->save();
        waitFor([&] { return finished && !restore.busy(); }, what + ": the save");
        QObject::disconnect(saved);
        check(error.isEmpty(), what + ": saved: " + error.toStdString());
        const auto read = gui::readAllStickCatalogs(pioneer, application::NullProgressReporter::instance(),
                                                    application::CancellationToken::none());
        check(read.failed.empty() && read.catalogs.oneLibrary && read.catalogs.rekordbox, what + ": every library reads after it");
        int found = 0;
        for (const auto *catalog : {&read.catalogs.oneLibrary, &read.catalogs.rekordbox}) {
            for (const auto &one : catalog->value_or(std::vector<domain::Track>{})) {
                if (one.filePath != track.filePath) {
                    continue;
                }
                ++found;
                check(one.cues.size() == 2, what + ": " + one.format + " has the pads, " + std::to_string(one.cues.size()));
                if (one.format == "onelibrary") {
                    check(one.rating == 5 && one.comment == "OneLibrary's",
                          what + ": its own rating and comment stay: " + std::to_string(one.rating.value_or(0)) + ", " + one.comment);
                }
            }
        }
        check(found == 2, what + ": the track is in both");
    }
    leftToThePerson("engine");

    // Read for the list, and not for the comparison.
    {
        const std::string what = "12, compared";
        restore.scan(libraryPath);
        waitFor([&] { return !restore.busy(); }, what + ": the scan");
        UnreadLibrary unread(root, "engine", scratch / "unread-aside");
        restore.setAnalysesChosen(true);
        waitFor([&] { return !restore.busy(); }, what + ": the comparison");
        check(restore.analysesChosen() && restore.catalogsUnreadable().isEmpty()
                  && restore.analysisCatalogsUnreadable() == QStringList{QStringLiteral("engine")},
              what + ": Engine is named: " + restore.analysisCatalogsUnreadable().join(QLatin1Char(',')).toStdString());
        restore.setAnalysesChosen(false);
        check(restore.analysisCatalogsUnreadable().isEmpty(), what + ": and not without the choice");
    }
    restore.unstageAll();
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
    testing::freshSeabassHome();
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QCoreApplication app(argc, argv);

    const fs::path root = scratch / "stick";
    fs::copy(pathFromUtf8(argv[1]), root, fs::copy_options::recursive);
    testing::giveRowsASampleRate(root / "Engine Library");  // no cues without a rate (#433)
    testing::dateLibraryBack(root);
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
        source.catalogModifiedAt =
            infrastructure::stick_backup::libraryCatalogModifiedAt(root) + testing::BackedUpLaterSeconds;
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
    // Engine's cues can be refused (#433), so they go before anything of the
    // track lands; rekordbox's go into the files the analysis puts back.
    const auto inOrder = [](const QStringList &ids) {
        return ids.size() == 3 && ids[0].startsWith(QStringLiteral("metadata-restore:engine:"))
            && RestoreProposalListModel::isAnalysisChange(ids[1])
            && ids[2].startsWith(QStringLiteral("metadata-restore:rekordbox:"));
    };
    const QStringList staged = model->stagedChanges(indexOf(gap));
    check(inOrder(staged), "3: Engine's cues, the analysis, rekordbox's cues: "
                               + staged.join(QStringLiteral(", ")).toStdString());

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
    check(session->pendingCount() > 2 && inOrder(model->stagedChanges(indexOf(gap))),
          "5: rekordbox's cues ticked after the analysis still go after it");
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

    // 8.
    padsThroughTheApp(pathFromUtf8(argv[1]), scratch, *registry);

    // 12.
    withALibraryUnread(pathFromUtf8(argv[1]), scratch, *registry);

    // 9. #446: a track whose rekordbox cue list could not be read, offered
    //    the backup's cues for that row alone, beside one whose list could.
    {
        std::vector<domain::Track> two;
        for (const auto &track : tracksOf(root)) {
            const bool hasRekordbox = std::any_of(track.catalogRows.begin(), track.catalogRows.end(), [](const auto &row) {
                return row.format == local::AnalysisLibraryRekordbox && !row.cues.empty();
            });
            if (hasRekordbox && two.size() < 2) {
                two.push_back(track);
            }
        }
        check(two.size() == 2, "9: two tracks with rekordbox cues");
        if (two.size() == 2) {
            const auto offered = [](domain::Track track, bool unread) {
                domain::MetadataRestoreProposal p;
                domain::CuePoint added;
                added.kind = domain::CuePoint::Kind::Hot;
                added.hotCueNumber = 8;
                added.positionMs = 7'000.0;
                // rekordbox's libraries alone: the fixture's Engine has its
                // pads elsewhere, which is a question of its own (8.).
                std::erase_if(track.catalogRows, [](const auto &row) { return row.format == "engine"; });
                for (auto &row : track.catalogRows) {
                    if (row.format == local::AnalysisLibraryRekordbox) {
                        p.cues = row.cues;
                        if (unread) {
                            row.cuesDamaged = true;
                            p.cuesOnlyTo.insert(domain::MetadataRestoreProposal::rowKey(row));
                        }
                    }
                }
                p.cues.push_back(added);
                p.stickTrack = std::move(track);
                p.storedId = "446-" + p.stickTrack.sourceId;
                p.storedFrom = "FIX149";
                p.storedFromLibraryId = "library-149";
                p.cuesOffered = true;
                p.cuesToleranceMs = 50.0;
                return p;
            };
            gui::MetadataRestoreTaskResult result;
            result.libraryPath = libraryPath;
            result.proposals = {offered(two[0], true), offered(two[1], false)};
            result.stickTrackCount = result.storedTrackCount = 2;
            check(result.proposals[0].metadataGoes(false) && result.proposals[0].replacesUnreadCues(false)
                      && result.proposals[1].metadataGoes(false) && !result.proposals[1].replacesUnreadCues(false),
                  "9: the first goes over a list that could not be read, the second does not");
            // What the cases above left staged (none of this test's).
            const int pendingBefore = session->pendingCount();
            controller.applyScanResult(std::move(result));
            QStringList said;
            const auto feedback = QObject::connect(&controller, &MetadataRestoreController::actionFeedback, &app,
                                                   [&](const QString &message, bool) { said << message; });
            const auto unreadIndex = [&] {
                for (int i = 0; i < model->totalCount(); ++i) {
                    if (model->proposals()[static_cast<std::size_t>(i)].replacesUnreadCues(false)) {
                        return i;
                    }
                }
                return -1;
            }();
            check(model->totalCount() == 2 && unreadIndex >= 0, "9: both are listed");
            controller.stageAll();
            check(unreadIndex >= 0 && !model->isStaged(unreadIndex) && model->isStaged(1 - unreadIndex)
                      && session->pendingCount() > pendingBefore,
                  "9: Select All stages the readable one and leaves the other");
            check(said.size() == 1 && said[0].startsWith(QStringLiteral("1 track was left as it is"))
                      && said[0].contains(QStringLiteral("by hand")),
                  "9: and says how many it left: " + said.join(QStringLiteral(" | ")).toStdString());
            controller.stageAll();
            check(said.size() == 2 && unreadIndex >= 0 && !model->isStaged(unreadIndex),
                  "9: a second Select All leaves it too");
            if (unreadIndex >= 0) {
                controller.stage(model->rowOfSourceIndex(unreadIndex));
                check(model->isMetadataStaged(unreadIndex), "9: ticked by hand, it is staged");
                said.clear();
                controller.stageAll();
                check(model->isMetadataStaged(unreadIndex) && said.isEmpty(),
                      "9: and stays through Select All, which then leaves nothing out: "
                          + said.join(QStringLiteral(" | ")).toStdString());
            }
            controller.unstageAll();
            check(session->pendingCount() == pendingBefore, "9: Select None takes off what it staged");

            // 11. #425: the other one changed on the stick since it was
            // chosen. Select All leaves both, and says so in one message: a
            // second would take the place of the first.
            if (unreadIndex >= 0) {
                const QString changedOne =
                    QStringLiteral("1 track changed on the stick since you chose it. Look at it, then tick it on its own.");
                model->markChangedSinceChosen(1 - unreadIndex);
                said.clear();
                controller.stageAll();
                check(!model->isStaged(1 - unreadIndex) && !model->isStaged(unreadIndex)
                          && session->pendingCount() == pendingBefore,
                      "11: Select All leaves the changed one out as well");
                const auto leftByAll = [&] {
                    return model
                        ->data(model->index(model->rowOfSourceIndex(1 - unreadIndex)),
                               gui::RestoreProposalListModel::LeftBySelectAllRole)
                        .toBool();
                };
                check(leftByAll(), "11: and its row says so");
                check(said.size() == 1 && said[0].contains(QStringLiteral("could not be read"))
                          && said[0].endsWith(QLatin1Char(' ') + changedOne),
                      "11: and says both in one message: " + said.join(QStringLiteral(" | ")).toStdString());
                controller.stage(model->rowOfSourceIndex(1 - unreadIndex));
                check(model->isMetadataStaged(1 - unreadIndex) && !model->changedSinceChosen(1 - unreadIndex),
                      "11: ticked on its own, it is chosen again");
                check(!leftByAll(), "11: and its row says so no more");
                controller.unstageAll();
                check(!model->changedSinceChosen(1 - unreadIndex), "11: and unticked it is a track like any other");
                model->markChangedSinceChosen(0);
                model->markChangedSinceChosen(1);
                // Told as an undo and a discard tell it: neither takes a
                // mark, as the change was on the stick before the save.
                emit session->changeApplied(QStringLiteral("undo:last-save"));
                emit session->pendingChanged();
                check(model->changedSinceChosen(0) && model->changedSinceChosen(1), "11: an undo leaves the marks");
                emit session->changesDiscarded();
                check(model->changedSinceChosen(0) && model->changedSinceChosen(1), "11: a discard leaves the marks");
                said.clear();
                controller.stageAll();
                check(said == QStringList{QStringLiteral("2 tracks changed on the stick since you chose them. Look at them, "
                                                         "then tick each on its own.")},
                      "11: marked, it is named once: " + said.join(QStringLiteral(" | ")).toStdString());
                model->clearChangedSinceChosen();
            }
            QObject::disconnect(feedback);
        }
    }

    // 10. #463: tracks with a rating of their own, one with none, one with
    //     an unread cue list, one with another beat grid too.
    {
        const auto tracks = tracksOf(root);
        check(tracks.size() >= 5, "10: five tracks");
        const int pendingBefore = session->pendingCount();
        enum Is { Rated, Fills, Unread, GridToo };
        const auto offered = [&](std::size_t i, Is is) {
            domain::MetadataRestoreProposal p;
            p.stickTrack = tracks.at(i);
            p.storedId = "463-" + std::to_string(i);
            p.storedFrom = "FIX149";
            p.storedFromLibraryId = "library-149";
            p.cuesToleranceMs = 50.0;
            if (is == Unread) {
                domain::CuePoint cue;
                cue.kind = domain::CuePoint::Kind::Hot;
                cue.hotCueNumber = 8;
                cue.positionMs = 7'000.0;
                p.cues = {cue};
                p.cuesOffered = true;
                std::erase_if(p.stickTrack.catalogRows, [](const auto &row) { return row.format != local::AnalysisLibraryRekordbox; });
                for (auto &row : p.stickTrack.catalogRows) {
                    row.cues.clear();
                    row.cuesDamaged = true;
                    p.cuesOnlyTo.insert(domain::MetadataRestoreProposal::rowKey(row));
                }
                return p;
            }
            p.ratingOffered = true;
            p.rating = 4;
            p.stickTrack.rating = is == Fills ? std::optional<int>() : 2;
            p.ratingConflict = is != Fills;
            for (auto &row : p.stickTrack.catalogRows) {
                row.annotation.rating = p.stickTrack.rating;
            }
            if (is == GridToo) {
                p.analysis.kind = Kind::Replaces;
            }
            return p;
        };
        const auto selectAll = [&](std::vector<domain::MetadataRestoreProposal> proposals) {
            gui::MetadataRestoreTaskResult result;
            result.libraryPath = libraryPath;
            result.stickTrackCount = result.storedTrackCount = static_cast<int>(proposals.size());
            result.proposals = std::move(proposals);
            controller.applyScanResult(std::move(result));
            QStringList said;
            const auto feedback = QObject::connect(&controller, &MetadataRestoreController::actionFeedback, &app,
                                                   [&](const QString &message, bool) { said << message; });
            controller.stageAll();
            QObject::disconnect(feedback);
            return said.join(QStringLiteral(" | "));
        };
        const auto isStaged = [&](const char *id) {
            for (int i = 0; i < model->totalCount(); ++i) {
                if (model->proposals()[static_cast<std::size_t>(i)].storedId == id) {
                    return model->isMetadataStaged(i);
                }
            }
            check(false, std::string("10: listed: ") + id);
            return false;
        };
        const auto says = [&](const QString &said, const char *want, const std::string &what) {
            check(said == QString::fromUtf8(want), "10: " + what + ": " + said.toStdString());
        };

        says(selectAll({offered(0, Rated), offered(1, Fills)}),
             "1 track was left as it is: restoring it would replace cues, their names, a rating or a comment the stick "
             "has now. Tick it by hand to restore it.",
             "one left");
        check(!isStaged("463-0") && isStaged("463-1"), "10: a gap is filled, the stick's own rating stays");
        for (int i = 0; i < model->totalCount(); ++i) {
            if (model->proposals()[static_cast<std::size_t>(i)].storedId == "463-0") {
                controller.stage(model->rowOfSourceIndex(i));
            }
        }
        check(isStaged("463-0"), "10: ticked by hand, it is staged");
        QStringList again;
        const auto feedback = QObject::connect(&controller, &MetadataRestoreController::actionFeedback, &app,
                                               [&](const QString &message, bool) { again << message; });
        controller.stageAll();
        QObject::disconnect(feedback);
        check(isStaged("463-0") && again.isEmpty(), "10: and stays so, with nothing left out");
        controller.unstageAll();

        says(selectAll({offered(0, Rated), offered(1, Rated)}),
             "2 tracks were left as they are: restoring them would replace cues, their names, ratings or comments the "
             "stick has now. Tick them by hand to restore them.",
             "two left");
        check(session->pendingCount() == pendingBefore, "10: and nothing is staged");
        says(selectAll({offered(0, Rated), offered(1, GridToo), offered(3, Unread)}),
             "3 tracks were left as they are: 2 because restoring would replace cues, their names, a rating or a comment "
             "the stick has now, and 1 because the backup's cues would replace a cue list that could not be read. Tick them by hand to "
             "restore them. Still for you to choose: the beat grid of 1 track.",
             "every reason in one message");
        says(selectAll({offered(1, Fills), offered(2, Fills)}), "", "nothing left, nothing said");
        controller.unstageAll();
        check(session->pendingCount() == pendingBefore, "10: Select None takes off what it staged");
    }

    registry->discardAll();
    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "metadata_restore_controller_test: all cases passed" << std::endl;
    return 0;
}
