// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Whole workflows (#245) on MP3s with a non-zero lead-in, in all three
// libraries of tests/fixtures/cue-offsets:
//   restore      Analyse again and Restore original analysis leave the hand
//                made cues, names, colours, loops and memory cues alone.
//   restore-accent  Restore while the libraries have the MP3's name with its
//                accent as one letter and the stick stores the two apart, as
//                after Undo Last Save of an accent put right (#617): Engine's
//                cues are found and go back to their samples all the same.
//   again-accent  The same with the name that way before Analyse again (#622):
//                the song is found and analysed, and a file of another size
//                under that name is not taken for it.
//   beside-beat  Analyse again takes a cue point a little off its beat along
//                only where staying would leave it further from a beat.
//   interrupted  Analyse again stopped at a given write can be undone, and
//                every cue that moved has its first place on record.
//   sync         Sync Cue Points with Engine winning a conflict changes that
//                one cue and nothing else.
//   plain-sync   A sync without a question onto rekordbox and OneLibrary
//                keeps a pad's lack of colour.
//   ticks        Sync Cue Points: what is ticked is what Save writes, an
//                answered conflict too, and a list read again keeps it (#548).
//   grids        Sync Cue Points leaves rekordbox's beat grid out where
//                Engine's cues would stay off its beats, and says so (#414).
//   grids-again  the same at the next sync, for a cue the first one copied
//                to rekordbox; the player's own main cue holds nothing back.
//   edits        A track's rating and comment typed in Browse and its Analyse
//                again land in one save, whichever was staged first (#425).

#undef NDEBUG
#include <cassert>

#include <QCoreApplication>
#include <QProcess>
#include <QSignalSpy>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

#include <djinterop/engine/v3/engine_library.hpp>
#include <djinterop/engine/v3/quick_cues_blob.hpp>

#include "domain/cue_origins.hpp"
#include "domain/engine_cue_translation.hpp"
#include "dressed_cues.hpp"
#include "engine_change_fixture.hpp"
#include "gui/beat_grids_controller.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/original_analysis_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/sync_controller.hpp"
#include "gui/track_import_controller.hpp"
#include "application/path_key.hpp"
#include "application/sync_analysis_policy.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/rekordbox_analysis_source.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
namespace domain = seabass::domain;
namespace infrastructure = seabass::infrastructure;
namespace local = seabass::infrastructure::local;
namespace testing = seabass::testing;
using domain::CuePoint;
using domain::Track;
using seabass::gui::BeatGridsController;
using seabass::pathFromUtf8;
using seabass::pathToGenericUtf8;
using seabass::pathToUtf8;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::OriginalAnalysisController;
using seabass::gui::pathToQString;
using seabass::gui::ReanalyseTrackChange;
using seabass::gui::SyncController;
using seabass::gui::TrackImportController;

namespace
{

// The tracks analysed again, and the audio each gets after rekordbox
// analysed it: the tagless encode gets one with an Info frame, so its cues
// move later, and the other way round, so they move earlier.
const std::vector<std::string> Files{"beats-A-notag-44100.mp3", "beats-B-noencoder-44100.mp3"};
const char *const NewEncode[] = {"beats-D-lame-44100.mp3", "beats-A-notag-44100.mp3"};
// The track the sync case edits, lead-in 51 ms.
const char *const SyncFile = "beats-D-lame-44100.mp3";

struct Stick
{
    fs::path root;
    fs::path pioneer() const { return root / "PIONEER"; }
    fs::path engine() const { return root / "Engine Library"; }
    std::string database() const { return pathToUtf8(engine() / "Database2" / "m.db"); }
    QString pioneerPath() const { return pathToQString(pioneer()); }
    QString enginePath() const { return pathToQString(engine()); }
    fs::path audio(const std::string &file) const { return root / "Contents" / "UnknownArtist" / "UnknownAlbum" / pathFromUtf8(file); }
};

void sqlExec(const fs::path &file, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    [[maybe_unused]] const int opened = sqlite3_open(pathToUtf8(file).c_str(), &handle);
    assert(opened == SQLITE_OK);
    [[maybe_unused]] const int done = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr);
    assert(done == SQLITE_OK);
    sqlite3_close(handle);
}

void invalidate(const Stick &stick)
{
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
}

Track rowIn(const std::vector<Track> &rows, const std::string &file)
{
    for (const Track &row : rows) {
        if (pathToUtf8(pathFromUtf8(row.filePath).filename()) == file) {
            return row;
        }
    }
    std::cerr << "no row of " << file << "\n";
    assert(false);
    return {};
}

// The track's three rows: DeviceLibrary, OneLibrary, Engine (its cues on
// rekordbox's timeline, or on Engine's own).
std::vector<Track> rowsOf(const Stick &stick, const std::string &file, bool engineOwnTimeline = false)
{
    infrastructure::rekordbox::KaitaiRekordboxReader device(pathToUtf8(stick.pioneer()));
    infrastructure::onelibrary::OneLibraryReader one(pathToUtf8(stick.pioneer()), infrastructure::ReadFor::Writing);
    infrastructure::engine::LibdjinteropEngineReader engine(pathToUtf8(stick.engine()));
    engine.setCorrectMp3CueTiming(!engineOwnTimeline);
    return {rowIn(device.readAll(), file), rowIn(one.readAll(), file), rowIn(engine.readAll(), file)};
}

const char *const Libraries[] = {"DeviceLibrary", "OneLibrary", "Engine"};

// Every cue of a row, names, colours, loops and places, one line each.
std::string cuesOf(const Track &row)
{
    std::string out;
    for (const CuePoint &cue : row.cues) {
        out += (cue.kind == CuePoint::Kind::Hot ? "pad " + std::to_string(cue.hotCueNumber) : std::string("memory")) + " at "
            + std::to_string(std::llround(cue.positionMs))
            + (cue.isLoop ? " to " + std::to_string(std::llround(cue.loopEndMs)) : "") + " '" + cue.comment + "' "
            + cue.color + " code " + std::to_string(cue.paletteCode) + "\n";
    }
    return out;
}

std::string userFieldsOf(const Track &row)
{
    std::string out = row.title + "|" + row.artist + "|" + row.album + "|" + row.comment + "|"
        + (row.rating ? std::to_string(*row.rating) : "-") + "|";
    for (const auto &playlist : row.playlists) {
        out += playlist.name + ",";
    }
    return out;
}

// The same cues, each place within a millisecond and everything said of it
// unchanged, moved by `moveMs`.
void sameCues(const Track &was, const Track &now, double moveMs, const std::string &at)
{
    const bool sameCount = was.cues.size() == now.cues.size();
    bool same = sameCount;
    for (std::size_t i = 0; same && i < was.cues.size(); ++i) {
        const CuePoint &a = was.cues[i];
        const CuePoint &b = now.cues[i];
        same = a.kind == b.kind && a.hotCueNumber == b.hotCueNumber && a.isLoop == b.isLoop && a.comment == b.comment
            && a.color == b.color && a.paletteCode == b.paletteCode && std::abs(b.positionMs - a.positionMs - moveMs) < 1.5
            && (!a.isLoop || std::abs(b.loopEndMs - a.loopEndMs - moveMs) < 1.5);
    }
    if (!same) {
        std::cerr << at << ": expected these moved by " << moveMs << " ms\n" << cuesOf(was) << "but found\n" << cuesOf(now);
    }
    assert(same);
}

// Every library holds all that dress() made: three pads and two memory cues,
// which Engine holds as its one main cue.
void assertDressed(const std::vector<Track> &rows, const std::string &at)
{
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto memory = std::count_if(rows[i].cues.begin(), rows[i].cues.end(),
                                          [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Memory; });
        const auto hot = static_cast<std::ptrdiff_t>(rows[i].cues.size()) - memory;
        if (hot != 3 || memory != (i == 2 ? 1 : 2)) {
            std::cerr << at << ", " << Libraries[i] << ": not the dressed cues\n" << cuesOf(rows[i]);
            assert(false);
        }
    }
}

// What a DJ makes in rekordbox, on rekordbox's beats or `lateMs` after them,
// in all three libraries.
void dress(const Stick &stick, const std::string &file, const std::vector<testing::DressedCue> &extra = {}, double lateMs = 0.0)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick.pioneer()));
    const Track row = rowIn(reader.readAll(), file);
    const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()), row.sourceId);
    assert(grid.size() > 40);
    const auto beat = [&](std::size_t i) { return static_cast<std::uint32_t>(std::lround(grid[i].timeMs + lateMs)); };
    std::vector<testing::DressedCue> cues{{1, beat(8), 0, testing::DjName, 507, 0, 22, 0x00FF00},
                                                {2, beat(12), 0, "1.1Bars", 0, 0, 0, 0x000000},
                                                {4, beat(16), beat(20), testing::LoopName, 108, 0, 36, 0x24FF8C},
                                                {0, beat(24), 0, testing::MemoryName, 260, 3, 0, 0},
                                                {0, beat(32), 0, "Outro", 260, 1, 0, 0}};
    cues.insert(cues.end(), extra.begin(), extra.end());
    const auto anlz = [&](const char *extension) {
        return pathToUtf8(stick.root / pathFromUtf8(row.analysisFile.substr(1, row.analysisFile.size() - 4) + extension));
    };
    testing::dressAnalysisFiles(anlz("EXT"), anlz("DAT"), cues);
    invalidate(stick);

    const std::vector<CuePoint> made = rowIn(reader.readAll(), file).cues;
    assert(made.size() == cues.size());
    infrastructure::onelibrary::OneLibraryCueWriter one(pathToUtf8(stick.pioneer()));
    const auto ids = one.contentIdsForFile(pathToUtf8(stick.audio(file)));
    assert(!ids.empty());
    one.writeCuesForContents(ids, made);
    infrastructure::engine::LibdjinteropEngineReader engine(pathToUtf8(stick.engine()));
    infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
        .writeHotCues(rowIn(engine.readAll(), file).sourceId, made);
    invalidate(stick);
}

Stick freshStick(const fs::path &fixture, const std::string &name, const std::vector<std::string> &dressed,
                const std::vector<testing::DressedCue> &extra = {})
{
    const Stick stick{testing::scratchRoot() / name};
    fs::remove_all(stick.root);
    fs::create_directories(stick.root.parent_path());
    fs::copy(fixture / "stick", stick.root, fs::copy_options::recursive);
    for (const std::string &file : dressed) {
        if (file != SyncFile) {
            // Cut or padded to the size the rows record, or Analyse again
            // takes it for another file. The difference is one frame at most.
            const auto recorded = fs::file_size(stick.audio(file));
            const Stick source{fixture / "stick"};
            const std::size_t which = file == Files[0] ? 0 : 1;
            fs::copy_file(source.audio(NewEncode[which]), stick.audio(file), fs::copy_options::overwrite_existing);
            fs::resize_file(stick.audio(file), recorded);
        }
        dress(stick, file, extra);
    }
    return stick;
}

// Until `done`; a wait that runs out says what did not end.
template<typename Done>
void waitFor(const char *what, Done done)
{
    const bool ended = seabass::tests::waitUntil([&] { return done(); });
    if (!ended) {
        std::cerr << "did not end: " << what << std::endl;
    }
    assert(ended);
}

LibraryEditSession *sessionOf(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
    assert(session);
    return session;
}

void save(LibraryEditSession *session)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    waitFor("the save", [&] { return !finished.isEmpty(); });
    const std::string error = session->lastSummary().value("error").toString().toStdString();
    if (!error.empty()) {
        std::cerr << "save: " << error << "\n";
    }
    assert(error.empty());
}

// Analyse again of every dressed track, staged, its cues to move with the grid.
// `already` changes are staged before them.
void stageAnalyseAgain(const Stick &stick, TrackImportController &importer, int already = 0)
{
    importer.setExperimentalEnabled(true);
    for (const std::string &file : Files) {
        const bool started =
            importer.analyseTrackAgain(stick.pioneerPath(), stick.enginePath(), pathToQString(stick.audio(file)));
        assert(started);
        (void)started;
        waitFor("the analysis", [&] { return !importer.busy(); });
        assert(importer.errorMessage().isEmpty());
        for (const QVariant &left : importer.lastReanalysis().value("leftAloneTracks").toList()) {
            std::cerr << "left alone: " << left.toMap().value("why").toString().toStdString() << "\n";
        }
        assert(importer.lastReanalysis().value("damagedTracks").toList().isEmpty());
        assert(importer.lastReanalysis().value("analysed").toInt() == 1);
        assert(importer.lastReanalysis().value("cuesToMove").toInt() > 0);
        importer.setMoveCuesForAll(true);
    }
    assert(sessionOf(stick)->pendingCount() == static_cast<int>(Files.size()) + already);
}

std::string bytesOf(const fs::path &file)
{
    return testing::fileBytes(file);
}

// By name with forward slashes on every platform, as a rekordbox row names them.
std::map<std::string, std::string> filesUnder(const fs::path &root, const std::vector<std::string> &folders)
{
    std::map<std::string, std::string> files;
    for (const std::string &folder : folders) {
        for (const auto &entry : fs::recursive_directory_iterator(root / folder)) {
            if (entry.is_regular_file()) {
                files[pathToGenericUtf8(fs::relative(entry.path(), root))] = bytesOf(entry.path());
            }
        }
    }
    return files;
}

void restoreCase(const fs::path &fixture)
{
    const Stick stick = freshStick(fixture, "analysis_workflows_restore", Files);
    std::map<std::string, std::vector<Track>> before;
    std::map<std::string, std::string> analysis;
    for (const std::string &file : Files) {
        before[file] = rowsOf(stick, file);
        assertDressed(before[file], file + " before");
        const std::string dat = before[file][0].analysisFile;
        for (const char *extension : {"DAT", "EXT"}) {
            const std::string name = dat.substr(1, dat.size() - 4) + extension;
            analysis[name] = bytesOf(stick.root / pathFromUtf8(name));
        }
    }

    TrackImportController importer;
    OriginalAnalysisController restorer;
    stageAnalyseAgain(stick, importer);
    save(sessionOf(stick));
    for (const std::string &file : Files) {
        const std::vector<Track> after = rowsOf(stick, file);
        assertDressed(after, file + " after Analyse again");
        // One move for every cue of the track, the same in every library: a
        // lead-in left out of any one of them would show here.
        const double moved = after[0].cues[0].positionMs - before[file][0].cues[0].positionMs;
        std::cout << "  " << file << ": Analyse again moved the cues by " << moved << " ms\n";
        assert(std::abs(moved) > 2.0);
        for (std::size_t i = 0; i < after.size(); ++i) {
            sameCues(before[file][i], after[i], moved, file + " after Analyse again, " + Libraries[i]);
            assert(userFieldsOf(after[i]) == userFieldsOf(before[file][i]));
        }
    }

    for (const std::string &file : Files) {
        const bool started = restorer.restoreOriginalAnalysisOfTrack(stick.pioneerPath(), stick.enginePath(),
                                                                     pathToQString(stick.audio(file)));
        assert(started);
        (void)started;
        waitFor("the restore", [&] { return !restorer.busy(); });
        assert(restorer.errorMessage().isEmpty());
        assert(restorer.lastRestore().value("staged").toInt() == 1);
        const bool back = restorer.setMoveCuesBackForAll(true);
        assert(back);
        (void)back;
    }
    assert(sessionOf(stick)->pendingCount() == static_cast<int>(Files.size()));
    save(sessionOf(stick));
    for (const std::string &file : Files) {
        const std::vector<Track> after = rowsOf(stick, file);
        assertDressed(after, file + " restored");
        for (std::size_t i = 0; i < after.size(); ++i) {
            sameCues(before[file][i], after[i], 0.0, file + " restored, " + Libraries[i]);
            assert(userFieldsOf(after[i]) == userFieldsOf(before[file][i]));
        }
    }
    for (const auto &[name, bytes] : analysis) {
        if (bytesOf(stick.root / pathFromUtf8(name)) != bytes) {
            std::cerr << name << " is not as it was before Analyse again\n";
            assert(false);
        }
    }
    std::cout << "restore OK\n";
}

// export.pdb takes an accent in a path only with an import, so the song is
// imported, and then made rekordbox's and the player's: its lines in Seabass's
// ledgers go, and its audio becomes the encode with an Info frame.
void restoreAccentCase(const fs::path &fixture, bool againToo)
{
    const std::string scope = againToo ? "again-accent" : "restore-accent";
    const std::string file = "caf\xc3\xa9 lead.mp3";
    const std::string stored = "cafe\xcc\x81 lead.mp3";
    const Stick stick = freshStick(fixture, againToo ? "analysis_workflows_again_accent" : "analysis_workflows_restore_accent", {});
    const auto size = fs::file_size(stick.audio(NewEncode[0]));
    // The folder it comes from names the one on the stick.
    const fs::path source = testing::scratchRoot() / "analysis_workflows_computer" / "UnknownAlbum" / pathFromUtf8(file);
    fs::create_directories(source.parent_path());
    fs::copy_file(stick.audio(Files[0]), source, fs::copy_options::overwrite_existing);
    assert(fs::file_size(source) != size && "no copy of a file the stick has");
    fs::resize_file(source, size);

    TrackImportController importer;
    importer.setExperimentalEnabled(true);
    const bool importing = importer.importFiles(stick.pioneerPath(), stick.enginePath(), {pathToQString(source)},
                                                QStringLiteral("Accent"), true);
    assert(importing);
    (void)importing;
    waitFor("the import", [&] { return !importer.busy(); });
    if (!importer.errorMessage().isEmpty() || sessionOf(stick)->pendingCount() == 0) {
        std::cerr << "nothing imported: " << importer.errorMessage().toStdString() << "\n";
        assert(false);
    }
    save(sessionOf(stick));
    assert(fs::exists(stick.audio(file)));
    {
        const std::string key = seabass::application::normalizedPathKey("Contents/UnknownArtist/UnknownAlbum/" + file);
        std::string error;
        local::AnalysisLedger analyses = local::readAnalysisLedger(stick.root, &error);
        [[maybe_unused]] const auto analysesGone = analyses.erase(key);
        assert(error.empty() && analysesGone == 1);
        [[maybe_unused]] const bool analysesWritten =
            local::writeAnalysisLedger(stick.root, analyses, [](const std::string &) {}, &error);
        assert(analysesWritten);
        local::BeatGridLedger grids = local::readBeatGridLedger(stick.root, &error);
        grids.erase(key);
        [[maybe_unused]] const bool gridsWritten = local::writeBeatGridLedger(stick.root, grids, &error);
        assert(gridsWritten);
    }
    fs::copy_file(stick.audio(NewEncode[0]), stick.audio(file), fs::copy_options::overwrite_existing);
    invalidate(stick);
    dress(stick, file);
    const std::vector<Track> before = rowsOf(stick, file);
    assertDressed(before, file + " before");
    assert(before[2].cueTimelineShiftMs > 20.0 && "a lead-in that shows");
    const Track engineBefore = rowsOf(stick, file, true)[2];

    if (againToo) {
        // Not that song: another size than its rows have.
        fs::rename(stick.audio(file), stick.audio(stored));
        fs::resize_file(stick.audio(stored), size - 1);
        invalidate(stick);
        const bool looking =
            importer.analyseTrackAgain(stick.pioneerPath(), stick.enginePath(), pathToQString(stick.audio(file)));
        assert(looking);
        (void)looking;
        waitFor("the look at another file", [&] { return !importer.busy(); });
        const QVariantList left = importer.lastReanalysis().value("leftAloneTracks").toList();
        const QString why = left.isEmpty() ? QString() : left.first().toMap().value("why").toString();
        std::cout << "  another size: " << why.toStdString() << "\n";
        assert(importer.lastReanalysis().value("analysed").toInt() == 0 && why.contains(QStringLiteral("another size")));
        fs::copy_file(stick.audio(NewEncode[0]), stick.audio(stored), fs::copy_options::overwrite_existing);
        invalidate(stick);
    }

    const bool analysing =
        importer.analyseTrackAgain(stick.pioneerPath(), stick.enginePath(), pathToQString(stick.audio(file)));
    assert(analysing);
    (void)analysing;
    waitFor("the analysis", [&] { return !importer.busy(); });
    assert(importer.errorMessage().isEmpty() && importer.lastReanalysis().value("analysed").toInt() == 1);
    importer.setMoveCuesForAll(true);
    save(sessionOf(stick));
    // Engine's on its own timeline where no lead-in is found under the name.
    const std::vector<Track> after = rowsOf(stick, file, againToo);
    const double moved = after[0].cues[0].positionMs - before[0].cues[0].positionMs;
    std::cout << "  Analyse again moved the cues by " << moved << " ms\n";
    assert(std::abs(moved) > 2.0);
    for (std::size_t i = 0; i < after.size(); ++i) {
        sameCues(againToo && i == 2 ? engineBefore : before[i], after[i], moved,
                 file + " after Analyse again, " + Libraries[i]);
    }

    if (!againToo) {
        fs::rename(stick.audio(file), stick.audio(stored));
    }
    invalidate(stick);
    OriginalAnalysisController restorer;
    const bool restoring = restorer.restoreOriginalAnalysisOfTrack(stick.pioneerPath(), stick.enginePath(),
                                                                   pathToQString(stick.audio(file)));
    assert(restoring);
    (void)restoring;
    waitFor("the restore", [&] { return !restorer.busy(); });
    assert(restorer.errorMessage().isEmpty() && restorer.lastRestore().value("staged").toInt() == 1);
    const bool back = restorer.setMoveCuesBackForAll(true);
    assert(back);
    (void)back;
    save(sessionOf(stick));
    invalidate(stick);
    const QString notes = sessionOf(stick)->lastSummary().value("notes").toString();
    std::cout << "  " << notes.toStdString() << "\n";
    assert(!notes.contains(QStringLiteral("had changed since")) && "nobody changed the cues");
    // Engine's on its own timeline: no lead-in is found under the old name here.
    const std::vector<Track> restored = rowsOf(stick, file, true);
    assertDressed(restored, file + " restored");
    for (std::size_t i = 0; i < 2; ++i) {
        sameCues(before[i], restored[i], 0.0, file + " restored, " + Libraries[i]);
    }
    sameCues(engineBefore, restored[2], 0.0, file + " restored, Engine");
    // To the sample, the way there and back counted.
    for (std::size_t i = 0; i < engineBefore.cues.size(); ++i) {
        assert(std::abs(restored[2].cues[i].positionMs - engineBefore.cues[i].positionMs) < 0.05);
    }
    assert(fs::exists(stick.audio(stored)) && fs::file_size(stick.audio(stored)) == size);
    std::cout << scope << " OK\n";
}

// The new grid is 26 ms later for the first file and 26 ms earlier for the
// second. A cue point 14 ms after its old beat is then 12 ms before the
// first file's new one and stays; 10 ms after, it would be 16 ms before it
// and follows.
void besideBeatCase(const fs::path &fixture)
{
    const Stick stick{testing::scratchRoot() / "analysis_workflows_beside_beat"};
    fs::remove_all(stick.root);
    fs::create_directories(stick.root.parent_path());
    fs::copy(fixture / "stick", stick.root, fs::copy_options::recursive);
    for (std::size_t which = 0; which < Files.size(); ++which) {
        const std::string &file = Files[which];
        const auto recorded = fs::file_size(stick.audio(file));
        fs::copy_file(Stick{fixture / "stick"}.audio(NewEncode[which]), stick.audio(file),
                      fs::copy_options::overwrite_existing);
        fs::resize_file(stick.audio(file), recorded);
        infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick.pioneer()));
        const Track row = rowIn(reader.readAll(), file);
        const auto grid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()), row.sourceId);
        const auto after = [&](std::size_t i, double ms) {
            return static_cast<std::uint32_t>(std::lround(grid.at(i).timeMs + ms));
        };
        dress(stick, file,
              {{3, after(40, 10), 0, "Follows", 0, 0, 0, 0x000000},
               {5, after(44, 14), 0, "Beside", 0, 0, 0, 0x000000},
               {6, after(48, 0), after(52, 14), "Loop beside", 108, 0, 36, 0x24FF8C}});
    }
    std::map<std::string, std::vector<Track>> before;
    for (const std::string &file : Files) {
        before[file] = rowsOf(stick, file);
    }

    TrackImportController importer;
    stageAnalyseAgain(stick, importer);
    save(sessionOf(stick));

    const auto pad = [](const Track &row, int number) {
        const auto at = std::find_if(row.cues.begin(), row.cues.end(), [&](const CuePoint &cue) {
            return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == number;
        });
        assert(at != row.cues.end());
        return *at;
    };
    for (std::size_t which = 0; which < Files.size(); ++which) {
        const std::string &file = Files[which];
        const std::vector<Track> after = rowsOf(stick, file);
        const double shift = pad(after[0], 1).positionMs - pad(before[file][0], 1).positionMs;
        assert(which == 0 ? std::abs(shift - 26.0) < 2.0 : std::abs(shift + 26.0) < 2.0);
        for (std::size_t i = 0; i < after.size(); ++i) {
            const auto movedBy = [&](int number, double ms, double endMs = 0.0) {
                const CuePoint was = pad(before[file][i], number);
                const CuePoint now = pad(after[i], number);
                const bool right = std::abs(now.positionMs - was.positionMs - ms) < 1.0
                    && (!was.isLoop || std::abs(now.loopEndMs - was.loopEndMs - endMs) < 1.0);
                if (!right) {
                    std::cerr << file << ", " << Libraries[i] << ", pad " << number << ": " << was.positionMs << " to "
                              << now.positionMs << ", end " << was.loopEndMs << " to " << now.loopEndMs << "\n";
                    assert(false);
                }
            };
            movedBy(3, shift);
            movedBy(5, which == 0 ? 0.0 : shift);
            movedBy(6, shift, which == 0 ? 0.0 : shift);
        }
    }
    std::cout << "beside-beat OK\n";
}

// The rating and the comment of one track, before its Analyse again in the
// save's order and after it.
void editsCase(const fs::path &fixture)
{
    const Stick stick = freshStick(fixture, "analysis_workflows_edits", Files);
    std::map<std::string, std::vector<Track>> before;
    for (const std::string &file : Files) {
        before[file] = rowsOf(stick, file);
        assertDressed(before[file], file + " before");
    }
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->openSession(registry->libraryIdForPath(stick.pioneerPath()),
                                                        QStringLiteral("STICK"), stick.pioneerPath(), stick.enginePath());
    assert(session == sessionOf(stick));
    // Another rating than any of its rows has.
    const auto newRating = [&](const std::string &file) {
        int stars = 1;
        while (std::any_of(before[file].begin(), before[file].end(),
                           [&](const Track &row) { return row.rating == std::optional<int>(stars); })) {
            ++stars;
        }
        assert(stars <= 5);
        return stars;
    };
    const std::string text = "typed in the track details, and longer than any comment the export gave the row";
    const auto stageEdits = [&](const std::string &file) {
        const std::string path = before[file][0].filePath;
        const auto found = seabass::gui::lookUpTrack(stick.pioneerPath(), stick.enginePath(), path);
        assert(found.error.empty() && "the track can be edited");
        assert(seabass::gui::commentLimitRefusal(text, found.limit).empty() && "and its comment is taken");
        using seabass::gui::TrackField;
        using seabass::gui::TrackFieldValue;
        for (const TrackFieldValue &value : {TrackFieldValue{TrackField::Rating, newRating(file), {}},
                                             TrackFieldValue{TrackField::Comment, std::nullopt, text}}) {
            const bool staged = session->stage(std::make_unique<seabass::gui::TrackFieldEditChange>(
                stick.pioneerPath(), stick.enginePath(), path, file, value, found.rows));
            assert(staged);
            (void)staged;
        }
    };
    TrackImportController importer;
    stageEdits(Files[0]);
    stageAnalyseAgain(stick, importer, 2);
    stageEdits(Files[1]);
    assert(session->pendingCount() == static_cast<int>(Files.size()) + 4);
    save(session);
    assert(session->pendingCount() == 0 && "nothing is staged again");
    if (!session->lastChangedSinceStagedIds().isEmpty()) {
        std::cerr << session->lastSummary().value("notes").toString().toStdString() << "\n";
        assert(false && "no change took another one's write for the player's");
    }
    invalidate(stick);

    for (const std::string &file : Files) {
        const std::vector<Track> after = rowsOf(stick, file);
        assertDressed(after, file + " after the save");
        const double moved = after[0].cues[0].positionMs - before[file][0].cues[0].positionMs;
        assert(std::abs(moved) > 2.0 && "analysed again");
        for (std::size_t i = 0; i < after.size(); ++i) {
            Track expected = before[file][i];
            expected.rating = newRating(file);
            expected.comment = text;
            sameCues(expected, after[i], moved, file + " after the save, " + Libraries[i]);
            if (userFieldsOf(after[i]) != userFieldsOf(expected)) {
                std::cerr << file << ", " << Libraries[i] << ": " << userFieldsOf(after[i]) << "\nnot "
                          << userFieldsOf(expected) << "\n";
                assert(false);
            }
        }
    }
    std::cout << "edits OK\n";
}

// The child of the interrupted case: saves the Analyse again, and dies right
// after the second track's DeviceLibrary cues are written.
int dieHalfway(const Stick &stick)
{
    TrackImportController importer;
    stageAnalyseAgain(stick, importer);
    static int cueWrites = 0;
    ReanalyseTrackChange::setStepHookForTesting([](const std::string &step) {
        if (step.rfind("rekordbox-cues:", 0) == 0 && ++cueWrites == 2) {
            std::_Exit(42);
        }
    });
    save(sessionOf(stick));
    std::cerr << "the save ended without reaching its second cue write\n";
    return 1;
}

void interruptedCase(const fs::path &fixture)
{
    const Stick stick = freshStick(fixture, "analysis_workflows_interrupted", Files);
    std::map<std::string, std::vector<Track>> before;
    for (const std::string &file : Files) {
        before[file] = rowsOf(stick, file, true);
        assertDressed(before[file], file + " before");
    }
    const std::map<std::string, std::string> files = filesUnder(stick.root, {"PIONEER"});
    const testing::DatabaseDump engine = testing::dumpDatabase(stick.database());

    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    child.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--die"), pathToQString(stick.root)});
    const bool ended = child.waitForFinished(seabass::tests::HangLimitMs);
    assert(ended && child.exitStatus() == QProcess::NormalExit && child.exitCode() == 42);
    (void)ended;
    invalidate(stick);

    int moved = 0;
    for (const std::string &file : Files) {
        const std::vector<Track> now = rowsOf(stick, file, true);
        for (std::size_t i = 0; i < now.size(); ++i) {
            if (cuesOf(now[i]) == cuesOf(before[file][i])) {
                continue;
            }
            ++moved;
            const std::string catalog = pathToUtf8(i == 2 ? stick.engine() : stick.pioneer());
            const std::string record = seabass::gui::cueOriginsFileOf(catalog, now[i]);
            assert(!record.empty() && fs::exists(pathFromUtf8(record)));
            const auto found = local::lookupCueOrigins(local::parseCueOriginsFile(bytesOf(pathFromUtf8(record))),
                                                       seabass::gui::cueOriginsKeyOf(catalog, now[i]));
            assert(found.status == local::CueOriginsLookup::Status::Found);
            Track first = now[i];
            // A OneLibrary row on DeviceLibrary's files is that row's cue
            // list, recorded once, as DeviceLibrary's.
            const Track &recordedAs = i == 1 && now[1].analysisFile == now[0].analysisFile ? now[0] : now[i];
            first.cues = domain::restoredCues(found.record,
                                              seabass::gui::cueOriginsLibraryOf(recordedAs.format, recordedAs.analysisFile),
                                              now[i].cues)
                             .cues;
            sameCues(before[file][i], first, 0.0, file + " from the record, " + Libraries[i]);
        }
    }
    std::cout << "  " << moved << " row(s) had moved cues when the save died\n";
    // The first track whole, the second in DeviceLibrary only (OneLibrary's
    // row reads its cues from the same analysis files). And not all of it.
    assert(moved >= 4 && moved < static_cast<int>(Files.size() * std::size(Libraries)));

    LibraryEditSession *session = sessionOf(stick);
    auto *registry = EditSessionRegistry::instance();
    registry->openSession(registry->libraryIdForPath(stick.pioneerPath()), QStringLiteral("STICK"), stick.pioneerPath(),
                          QString());
    assert(session->canUndo() && session->interruptedSave());
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->undoLastSave();
    waitFor("the undo", [&] { return !finished.isEmpty(); });
    // Found after a restart, nothing proves the files are Seabass's own:
    // one question, answered yes (#413).
    if (!session->lastSummary().value("undoQuestion").toString().isEmpty()) {
        finished.clear();
        session->undoLastSaveOverAsked();
        waitFor("the undo after the question", [&] { return !finished.isEmpty(); });
    }
    assert(session->lastSummary().value("error").toString().isEmpty());
    invalidate(stick);

    for (const std::string &file : Files) {
        const std::vector<Track> now = rowsOf(stick, file, true);
        for (std::size_t i = 0; i < now.size(); ++i) {
            sameCues(before[file][i], now[i], 0.0, file + " after Undo, " + Libraries[i]);
        }
    }
    for (const auto &[name, bytes] : filesUnder(stick.root, {"PIONEER"})) {
        const auto was = files.find(name);
        if (was == files.end() || was->second != bytes) {
            std::cerr << name << " is not as it was before the save\n";
            assert(false);
        }
    }
    // Undo is a save of its own, and every save leaves the player's import
    // record level with export.pdb. The fixture starts with an offer pending.
    auto engineNow = testing::dumpDatabase(stick.database());
    engineNow["Information"] = engine.at("Information");
    const auto differences = testing::differences(engine, engineNow);
    testing::printDifferences(differences);
    assert(differences.empty());
    std::cout << "interrupted OK\n";
}

// Every row of every table of exportLibrary.db but the cue table.
std::map<std::string, std::vector<std::string>> oneLibraryBesidesCues(const Stick &stick)
{
    namespace ol = infrastructure::onelibrary;
    const std::string db = ol::OneLibraryCueWriter::dbPathFor(pathToUtf8(stick.pioneer()));
    ol::SqlCipherLibrary library;
    ol::SqlCipherDb connection(library, db, /*readOnly=*/true);
    connection.exec(ol::oneLibraryKeyPragma(db));
    const auto column = [&](const std::string &sql) {
        std::vector<std::string> values;
        ol::SqlCipherStatement select(connection, sql);
        while (select.step()) {
            values.push_back(select.columnText(0));
        }
        return values;
    };
    std::map<std::string, std::vector<std::string>> tables;
    for (const std::string &table : column("SELECT name FROM sqlite_master WHERE type = 'table' AND name <> 'cue'")) {
        std::string row;
        for (const std::string &name : column("SELECT name FROM pragma_table_info('" + table + "')")) {
            row += (row.empty() ? "" : "||'|'||") + std::string("quote(\"") + name + "\")";
        }
        tables[table] = column("SELECT " + row + " FROM \"" + table + "\" ORDER BY 1");
    }
    assert(!tables.at("content").empty());
    return tables;
}

// An analysis file's sections, the two kinds of cue list left out.
std::vector<std::string> sectionsBesidesCues(const std::string &bytes)
{
    const auto word = [&](std::size_t at) {
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            value = (value << 8) | static_cast<unsigned char>(bytes.at(at + i));
        }
        return value;
    };
    std::vector<std::string> sections;
    for (std::size_t at = word(4); at + 12 <= bytes.size(); at += word(at + 8)) {
        assert(word(at + 8) >= 12);
        const std::string tag = bytes.substr(at, 4);
        if (tag != "PCOB" && tag != "PCO2") {
            sections.push_back(bytes.substr(at, word(at + 8)));
        }
    }
    assert(!sections.empty());
    return sections;
}

void syncCase(const fs::path &fixture)
{
    const Stick stick = freshStick(fixture, "analysis_workflows_sync", {SyncFile});
    const std::string file = SyncFile;
    // The DJ moves pad 1 a beat on in Engine, where it has Engine's shade of
    // the pad's palette colour (code 22), as after Engine's rekordbox import.
    double engineAt = 0.0;
    {
        const Track row = rowsOf(stick, file)[2];
        std::vector<CuePoint> cues = row.cues;
        for (CuePoint &cue : cues) {
            if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
                cue.positionMs += 500.0;
                cue.color = "#2DFF15";
                engineAt = cue.positionMs;
            }
        }
        assert(engineAt > 0.0);
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine())).writeHotCues(row.sourceId, cues);
        invalidate(stick);
    }
    const std::vector<Track> before = rowsOf(stick, file);
    assert(before[0].cues[0].hotCueNumber == 1 && before[0].cues[0].paletteCode == 22);
    const testing::DatabaseDump engine = testing::dumpDatabase(stick.database());
    const auto one = oneLibraryBesidesCues(stick);
    const std::map<std::string, std::string> files = filesUnder(stick.root, {"PIONEER", "Contents"});

    SyncController controller;
    controller.analyze(stick.pioneerPath(), stick.enginePath());
    waitFor("Sync's analysis", [&] { return !controller.busy(); });
    assert(controller.errorMessage().isEmpty());
    int index = -1;
    bool engineIsA = false;
    const auto &conflicts = controller.plansModel()->conflicts();
    for (std::size_t i = 0; i < conflicts.size(); ++i) {
        if (pathToUtf8(pathFromUtf8(conflicts[i].sourceA.filePath).filename()) == file) {
            index = static_cast<int>(i);
            engineIsA = conflicts[i].sourceA.format == "engine";
            assert(engineIsA || conflicts[i].sourceB.format == "engine");
        }
    }
    assert(index >= 0 && "pad 1 in two places is a conflict");
    controller.resolveConflict(index, engineIsA);
    assert(controller.stagedCount() == 1);
    save(sessionOf(stick));
    invalidate(stick);

    const std::vector<Track> after = rowsOf(stick, file);
    for (std::size_t i = 0; i < after.size(); ++i) {
        Track expected = before[i];
        for (CuePoint &cue : expected.cues) {
            if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
                cue.positionMs = engineAt;
            }
        }
        sameCues(expected, after[i], 0.0, file + " synced, " + Libraries[i]);
        assert(userFieldsOf(after[i]) == userFieldsOf(before[i]));
    }
    // Engine won, so no row of its database changes but Information, where the
    // save records the rekordbox library as imported.
    auto engineNow = testing::dumpDatabase(stick.database());
    engineNow["Information"] = engine.at("Information");
    const auto engineDifferences = testing::differences(engine, engineNow);
    testing::printDifferences(engineDifferences);
    assert(engineDifferences.empty());
    const auto oneNow = oneLibraryBesidesCues(stick);
    for (const auto &[table, rows] : one) {
        if (oneNow.at(table) != rows) {
            std::cerr << "OneLibrary table " << table << " changed\n";
        }
    }
    assert(oneNow == one);
    const std::string dat = before[0].analysisFile.substr(1, before[0].analysisFile.size() - 4);
    int cueFiles = 0;
    for (const auto &[name, bytes] : filesUnder(stick.root, {"PIONEER", "Contents"})) {
        if (name.find("exportLibrary.db") != std::string::npos) {
            continue;
        }
        const auto was = files.find(name);
        if (was == files.end()) {
            std::cerr << name << " is new\n";
            assert(false);
        }
        if (was->second == bytes) {
            continue;
        }
        if (name != dat + "DAT" && name != dat + "EXT") {
            std::cerr << name << " changed\n";
            assert(false);
        }
        ++cueFiles;
        assert(sectionsBesidesCues(was->second) == sectionsBesidesCues(bytes));
    }
    assert(cueFiles == 2);

    // What is left of this track is the second memory cue Engine never had.
    // With that synced too, the next scan has nothing for it: Engine's shade
    // is no difference, and rekordbox still has its own colour.
    SyncController again;
    const auto rowOfFile = [&] {
        again.analyze(stick.pioneerPath(), stick.enginePath());
        waitFor("Sync's analysis", [&] { return !again.busy(); });
        assert(again.errorMessage().isEmpty());
        const auto &plans = again.plansModel()->plans();
        for (std::size_t i = 0; i < plans.size(); ++i) {
            if (pathToUtf8(pathFromUtf8(plans[i].match.trackA.filePath).filename()) == file
                && plans[i].direction != domain::SyncPlan::Direction::None) {
                return static_cast<int>(i);
            }
        }
        for (const auto &conflict : again.plansModel()->conflicts()) {
            assert(pathToUtf8(pathFromUtf8(conflict.sourceA.filePath).filename()) != file);
        }
        return -1;
    };
    const int leftover = rowOfFile();
    assert(leftover >= 0);
    again.setIncluded(leftover, true);
    assert(again.stagedCount() == 1);
    save(sessionOf(stick));
    invalidate(stick);
    assert(rowOfFile() == -1);
    const std::vector<Track> settled = rowsOf(stick, file);
    for (std::size_t i = 0; i < 2; ++i) {
        sameCues(after[i], settled[i], 0.0, file + " settled, " + Libraries[i]);
    }
    std::cout << "sync OK\n";
}

// A sync without a question onto rekordbox and OneLibrary. Engine already
// holds the memory cues' pads, plus two cues for them: a new one on pad 7,
// and one on pad 8, where rekordbox's export left a colourless cue at 0:00.
void plainSyncCase(const fs::path &fixture)
{
    const Stick stick = freshStick(fixture, "analysis_workflows_plain", {SyncFile}, {{8, 0, 0, "", 0, 0, 0, 0x000000}});
    const std::string file = SyncFile;
    double pad7At = 0.0;
    double pad8At = 0.0;
    {
        const std::vector<Track> rows = rowsOf(stick, file);
        std::vector<CuePoint> own = rows[0].cues;
        std::erase_if(own, [](const CuePoint &cue) { return cue.positionMs < 1.0; });
        std::vector<CuePoint> cues = domain::translateCuesForEngine(own, {}).cues;
        const auto first = std::find_if(cues.begin(), cues.end(), [](const CuePoint &cue) {
            return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1;
        });
        assert(first != cues.end());
        pad7At = first->positionMs + 1000.0;
        pad8At = first->positionMs + 2000.0;
        cues.push_back(CuePoint{CuePoint::Kind::Hot, 7, pad7At, "", ""});
        cues.push_back(CuePoint{CuePoint::Kind::Hot, 8, pad8At, "", ""});
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine())).writeHotCues(rows[2].sourceId, cues);
        invalidate(stick);
    }
    const std::vector<Track> before = rowsOf(stick, file);

    SyncController controller;
    controller.analyze(stick.pioneerPath(), stick.enginePath());
    waitFor("Sync's analysis", [&] { return !controller.busy(); });
    assert(controller.errorMessage().isEmpty());
    int index = -1;
    const auto &plans = controller.plansModel()->plans();
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const domain::SyncPlan &plan = plans[i];
        if (pathToUtf8(pathFromUtf8(plan.match.trackA.filePath).filename()) == file && !plan.needsChoice
            && plan.direction != domain::SyncPlan::Direction::None) {
            index = static_cast<int>(i);
        }
    }
    assert(index >= 0 && "a pad only Engine holds is written without a question");
    controller.setIncluded(index, true);
    assert(controller.stagedCount() == 1);
    save(sessionOf(stick));
    invalidate(stick);

    const std::vector<Track> after = rowsOf(stick, file);
    const auto padOf = [](const Track &row, int pad) {
        for (const CuePoint &cue : row.cues) {
            if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
                return cue;
            }
        }
        std::cerr << "no pad " << pad << " among\n" << cuesOf(row);
        assert(false);
        return CuePoint{};
    };
    const auto rest = [](Track row) {
        std::erase_if(row.cues, [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber >= 7; });
        return row;
    };
    for (std::size_t i = 0; i < after.size(); ++i) {
        const std::string at = file + " synced without a question, " + Libraries[i];
        sameCues(rest(before[i]), rest(after[i]), 0.0, at);
        assert(userFieldsOf(after[i]) == userFieldsOf(before[i]));
        const CuePoint pad7 = padOf(after[i], 7);
        const CuePoint pad8 = padOf(after[i], 8);
        assert(std::abs(pad7.positionMs - pad7At) < 1.5 && std::abs(pad8.positionMs - pad8At) < 1.5);
        // A pad that is new takes the colour Engine gave it, pad 7's teal.
        assert(pad7.color == "#00A8A9");
        // Pad 8 had a cue without a colour, and Engine's blue is nobody's choice.
        const bool engine = i == 2;
        if (engine ? pad8.color != "#1571E2" : !(pad8.color.empty() || pad8.color == "#000000")) {
            std::cerr << at << ": pad 8 is '" << pad8.color << "'\n" << cuesOf(after[i]);
            assert(false);
        }
    }
    std::cout << "plain sync OK\n";
}

// Every beat of rekordbox's grid from beat `from` on `shiftMs` later, as an
// export after an edit in rekordbox writes it.
void shiftRekordboxGrid(const Stick &stick, const std::string &file, int shiftMs, std::uint32_t from)
{
    const fs::path dat = stick.root / pathFromUtf8(rowsOf(stick, file)[0].analysisFile.substr(1));
    auto anlz = infrastructure::rekordbox::AnlzFile::readRaw(pathToUtf8(dat));
    const auto readBE = [](const std::string &bytes, std::size_t at) {
        std::uint32_t v = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            v = (v << 8) | static_cast<std::uint8_t>(bytes[at + i]);
        }
        return v;
    };
    bool found = false;
    for (auto &section : anlz.sections) {
        if (section.fourcc != 0x5051545au) {  // PQTZ
            continue;
        }
        found = true;
        const std::uint32_t header = readBE(section.rawBytes, 4);
        const std::uint32_t count = readBE(section.rawBytes, 20);
        assert(count > from);
        for (std::uint32_t beat = from; beat < count; ++beat) {
            const std::size_t at = header + beat * 8 + 4;
            const std::uint32_t moved = readBE(section.rawBytes, at) + static_cast<std::uint32_t>(shiftMs);
            for (std::size_t i = 0; i < 4; ++i) {
                section.rawBytes[at + i] = static_cast<char>((moved >> (24 - 8 * i)) & 0xff);
            }
        }
    }
    assert(found);
    anlz.writeRaw(pathToUtf8(dat));
    invalidate(stick);
}

// #414. Six tracks whose grid on Engine is one Seabass copied before, and
// another in rekordbox since.
// Pad `pad` of the track's row in one library (Libraries) `ms` later.
void movePad(const Stick &stick, const std::string &file, std::size_t library, int pad, double ms)
{
    const Track row = rowsOf(stick, file)[library];
    std::vector<CuePoint> cues = row.cues;
    const auto moved = std::find_if(cues.begin(), cues.end(), [&](const CuePoint &cue) {
        return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad;
    });
    assert(moved != cues.end());
    moved->positionMs += ms;
    if (library == 1) {
        infrastructure::onelibrary::OneLibraryCueWriter one(pathToUtf8(stick.pioneer()));
        one.writeCuesForContents(one.contentIdsForFile(pathToUtf8(stick.audio(file))), cues);
    } else {
        assert(library == 2);
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine())).writeHotCues(row.sourceId, cues);
    }
    invalidate(stick);
}

// #548: a tick is the staging. One track with a conflict, and two whose cues
// Engine lacks: one is ticked, one never is. (One track cannot have a
// conflict and a row: whatever else is planned for its file waits for the
// answer, CrossSourceConflictDetector::takeHotCueChoices.)
void ticksCase(const fs::path &fixture)
{
    const std::string file = SyncFile;
    const std::string other = Files[0];
    const std::string never = Files[1];
    const Stick stick = freshStick(fixture, "analysis_workflows_ticks", {file, other, never});
    movePad(stick, file, 2, 1, 700.0);
    for (const std::string &bare : {other, never}) {
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
            .writeHotCues(rowsOf(stick, bare)[2].sourceId, {});
    }
    invalidate(stick);

    LibraryEditSession *session = sessionOf(stick);
    SyncController page;
    const auto nameOf = [](const Track &track) { return pathToUtf8(pathFromUtf8(track.filePath).filename()); };
    const auto analyze = [&] {
        page.analyze(stick.pioneerPath(), stick.enginePath());
        waitFor("Sync's analysis", [&] { return !page.busy(); });
        assert(page.errorMessage().isEmpty());
    };
    const auto plansOf = [&](const std::string &name) {
        std::vector<int> found;
        for (int i = 0; i < page.planCount(); ++i) {
            if (nameOf(page.plansModel()->plans()[static_cast<std::size_t>(i)].match.trackA) == name) {
                found.push_back(i);
            }
        }
        return found;
    };
    const auto conflictsOf = [&](const std::string &name) {
        std::vector<int> found;
        for (int i = 0; i < page.conflictCount(); ++i) {
            if (nameOf(page.plansModel()->conflicts()[static_cast<std::size_t>(i)].sourceA) == name) {
                found.push_back(i);
            }
        }
        return found;
    };
    const auto print = [&](const char *when) {
        std::cout << when << ":\n";
        for (int i = 0; i < page.planCount(); ++i) {
            const auto &plan = page.plansModel()->plans()[static_cast<std::size_t>(i)];
            std::cout << "  " << (page.plansModel()->isStaged(i) ? "[x] " : "[ ] ") << nameOf(plan.match.trackA) << " "
                      << plan.match.trackA.format << (plan.direction == domain::SyncPlan::Direction::ToB ? " > " : " < ")
                      << plan.match.trackB.format << "\n";
        }
        for (const auto &conflict : page.plansModel()->conflicts()) {
            std::cout << "  ??? " << nameOf(conflict.sourceA) << " " << conflict.sourceA.format << " or "
                      << conflict.sourceB.format << ", target " << conflict.target.format << ": " << conflict.reasonText << "\n";
        }
        std::cout << std::flush;
    };

    // Opened: nothing ticked, nothing to save, nothing to ask on leaving.
    analyze();
    print("opened");
    assert(page.stagedCount() == 0 && page.selectedCount() == 0 && session->pendingCount() == 0);
    assert(conflictsOf(file).size() == 1 && plansOf(file).empty());
    assert(plansOf(other).size() == 1 && plansOf(never).size() == 1);

    // Select All passes by a row marked as changed since it was chosen.
    page.plansModel()->markChangedSinceChosen(page.plansModel()->markKeysAt(plansOf(other).front()));
    page.setAllIncluded(true);
    assert(page.stagedCount() == page.planCount() - 1 && !page.plansModel()->isStaged(plansOf(other).front()));
    assert(page.plansModel()->isStaged(plansOf(never).front()));
    page.setAllIncluded(false);
    page.plansModel()->clearChangedSinceChosen();
    assert(session->pendingCount() == 0);

    // Answered, it is ticked. Read again, the answer stands, as do ticks.
    page.resolveConflict(conflictsOf(file).front(), true);
    assert(page.stagedCount() == 1 && session->pendingCount() == 1 && conflictsOf(file).empty());
    page.setIncluded(plansOf(other).front(), true);
    assert(session->pendingCount() == 2);
    analyze();
    print("read again");
    assert(conflictsOf(file).empty() && "what is answered is not asked again");
    assert(plansOf(file).size() == 1 && page.selectedCount() == 2 && page.stagedCount() == 2);
    assert(session->pendingCount() == 2 && page.selectedElsewhereCount() == 0);
    assert(page.plansModel()->isStaged(plansOf(other).front()));

    // The cues it chose between change: the question is a new one, and
    // nothing of the old answer is written.
    movePad(stick, file, 2, 1, 700.0);
    analyze();
    print("changed since");
    assert(conflictsOf(file).size() == 1 && plansOf(file).empty());
    assert(page.stagedCount() == 1 && session->pendingCount() == 1);
    assert(page.untickedText().contains(QStringLiteral("1 track changed")));

    // The same with a name only: the answer would write the old one.
    page.resolveConflict(conflictsOf(file).front(), true);
    analyze();
    assert(conflictsOf(file).empty() && session->pendingCount() == 2 && page.untickedText().isEmpty());
    std::vector<CuePoint> renamed = rowsOf(stick, file)[2].cues;
    const auto pad = std::find_if(renamed.begin(), renamed.end(), [](const CuePoint &cue) { return cue.hotCueNumber == 1; });
    assert(pad != renamed.end() && pad->comment != "Renamed");
    pad->comment = "Renamed";
    infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
        .writeHotCues(rowsOf(stick, file)[2].sourceId, renamed);
    invalidate(stick);
    analyze();
    assert(conflictsOf(file).size() == 1 && plansOf(file).empty() && "a renamed cue is asked about again");
    assert(session->pendingCount() == 1 && page.untickedText().contains(QStringLiteral("1 track changed")));

    // Unticked, the answer writes nothing and is asked again next time. An
    // answer stands with the switches for the analysis turned since the list
    // was read; a tick waits for the list to be read again.
    assert(!seabass::application::SyncAnalysisPolicy::copyBeatGrids() && !seabass::application::SyncAnalysisPolicy::copyWaveforms());
    seabass::application::SyncAnalysisPolicy::setExperimentalEnabled(true);
    page.setIncluded(plansOf(never).front(), true);
    assert(page.stagedCount() == 1 && !page.errorMessage().isEmpty());
    page.resolveConflict(conflictsOf(file).front(), true);
    seabass::application::SyncAnalysisPolicy::setExperimentalEnabled(false);
    assert(page.errorMessage().isEmpty());
    assert(session->pendingCount() == 2);
    page.setIncluded(page.planCount() - 1, false);
    assert(session->pendingCount() == 1 && conflictsOf(file).empty() && plansOf(file).size() == 1);
    analyze();
    assert(conflictsOf(file).size() == 1 && session->pendingCount() == 1);

    // A tick the search hides is saved with the rest, and said.
    page.search(QStringLiteral("no track is called this"));
    assert(page.selectedVisibleCount() == 0 && page.selectedElsewhereCount() == 1);
    page.setAllIncluded(false);
    assert(session->pendingCount() == 1 && "Select None is for what is on show");
    page.search(QString());

    // Saved: what was ticked is gone from the list, and the third track is
    // as it was.
    const std::vector<Track> others = rowsOf(stick, never);
    page.resolveConflict(conflictsOf(file).front(), true);
    print("before the save");
    assert(session->pendingCount() == 2 && page.stagedCount() == 2);
    save(session);
    assert(session->lastSummary().value("written").toInt() == 2 && session->lastSummary().value("skipped").toInt() == 0);
    waitFor("the list read again", [&] { return !page.busy(); });
    invalidate(stick);
    analyze();
    print("saved");
    assert(page.stagedCount() == 0 && session->pendingCount() == 0);
    assert(plansOf(file).empty() && conflictsOf(file).empty() && plansOf(other).empty() && conflictsOf(other).empty());
    assert(plansOf(never).size() == 1);
    // Listed and not ticked: as it was.
    for (std::size_t i = 0; i < others.size(); ++i) {
        sameCues(others[i], rowsOf(stick, never)[i], 0.0, never + " not ticked, " + Libraries[i]);
    }
    std::cout << "ticks OK\n";
}

// #548: what is ticked is what Save writes, also once the list was read
// again and a row says something else than it did.
void tickedThenChangedCase(const fs::path &fixture)
{
    const std::string file = SyncFile;
    const std::string other = Files[0];
    const Stick stick = freshStick(fixture, "analysis_workflows_ticked_then_changed", {file, other});
    const std::vector<CuePoint> full = rowsOf(stick, other)[2].cues;
    const auto writeEngine = [&](const std::string &name, const std::vector<CuePoint> &cues) {
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine())).writeHotCues(rowsOf(stick, name)[2].sourceId, cues);
        invalidate(stick);
    };
    writeEngine(file, {});
    writeEngine(other, {});
    LibraryEditSession *session = sessionOf(stick);
    SyncController page;
    const auto analyze = [&](const QString &playlist = {}) {
        page.analyze(stick.pioneerPath(), stick.enginePath(), playlist);
        waitFor("Sync's analysis", [&] { return !page.busy(); });
    };
    const auto nameOf = [](const Track &track) { return pathToUtf8(pathFromUtf8(track.filePath).filename()); };
    const auto rowOf = [&](const std::string &name) {
        int found = -1;
        for (int i = 0; i < page.planCount(); ++i) {
            if (nameOf(page.plansModel()->plans()[static_cast<std::size_t>(i)].match.trackA) == name) {
                assert(found < 0 && "one row a track");
                found = i;
            }
        }
        return found;
    };
    const auto ticked = [&](const std::string &name) {
        const int row = rowOf(name);
        return row >= 0 && page.plansModel()->isStaged(row);
    };
    analyze();
    page.setIncluded(rowOf(file), true);
    page.setIncluded(rowOf(other), true);
    assert(session->pendingCount() == 2);

    // Nothing changed: both stay, and nothing is said.
    invalidate(stick);
    analyze();
    for (const char *list : {"Seabass test A", "no such list"}) {
        analyze(QString::fromLatin1(list));
        assert(rowOf(file) < 0 && rowOf(other) < 0);
        assert(session->pendingCount() == 2 && page.untickedText().isEmpty() && "a read of another list says nothing of them");
    }
    analyze();
    assert(session->pendingCount() == 2 && ticked(file) && ticked(other) && page.untickedText().isEmpty());

    // The cues of one change, and it is a question now: its tick is gone,
    // and what is answered is the one change for it.
    writeEngine(other, full);
    movePad(stick, other, 2, 1, 700.0);
    // Read in another list than it was ticked in, one that has it.
    analyze(QStringLiteral("probe50"));
    // The stick has a question of its own beside it.
    const auto question = [&] {
        for (int i = 0; i < page.conflictCount(); ++i) {
            if (nameOf(page.plansModel()->conflicts()[static_cast<std::size_t>(i)].sourceA) == other) {
                return i;
            }
        }
        return -1;
    };
    assert(question() >= 0 && rowOf(other) < 0);
    assert(session->pendingCount() == 1 && ticked(file) && page.selectedElsewhereCount() == 0);
    assert(page.untickedText().contains(QStringLiteral("1 track changed")));
    page.resolveConflict(question(), false);
    assert(session->pendingCount() == 2 && page.stagedCount() == 2 && page.untickedText().isEmpty());

    // The analysis is to be copied too: the row says so, the change does not.
    analyze();
    assert(session->pendingCount() == 2 && ticked(file) && ticked(other) && page.untickedText().isEmpty());
    const int before = rowOf(file);
    assert(!page.plansModel()->analysis(before).any());
    seabass::application::SyncAnalysisPolicy::setExperimentalEnabled(true);
    seabass::application::SyncAnalysisPolicy::set(true, true);
    analyze();
    assert(rowOf(file) >= 0 && page.plansModel()->analysis(rowOf(file)).any() && "precondition: the row says more now");
    assert(!ticked(file) && ticked(other) && session->pendingCount() == 1 && !page.untickedText().isEmpty());
    page.setIncluded(rowOf(file), true);
    assert(session->pendingCount() == 2 && page.untickedText().isEmpty());
    analyze();
    assert(ticked(file) && session->pendingCount() == 2 && "the row says what was ticked");
    seabass::application::SyncAnalysisPolicy::set(false, false);
    seabass::application::SyncAnalysisPolicy::setExperimentalEnabled(false);

    // While a read runs a tick waits, and says why; the read takes that back.
    page.setAllIncluded(false);
    invalidate(stick);
    page.analyze(stick.pioneerPath(), stick.enginePath());
    assert(page.busy());
    page.setIncluded(rowOf(file), true);
    assert(session->pendingCount() == 0 && page.errorMessage().contains(QStringLiteral("being read")));
    waitFor("the read", [&] { return !page.busy(); });
    assert(page.errorMessage().isEmpty());
    invalidate(stick);
    page.analyze(stick.pioneerPath(), stick.enginePath());
    page.setIncluded(rowOf(file), true);
    assert(page.errorMessage().contains(QStringLiteral("being read")));
    page.cancelScan();
    waitFor("the read to stop", [&] { return !page.busy(); });
    assert(page.errorMessage().isEmpty() && rowOf(file) >= 0 && "stopped: the list stays, and nothing is being read");

    // In step meanwhile, by other hands: nothing is left to write.
    page.setIncluded(rowOf(file), true);
    assert(session->pendingCount() == 1);
    writeEngine(file, std::vector<CuePoint>(page.plansModel()->plans()[static_cast<std::size_t>(rowOf(file))].cuesToApply));
    analyze();
    assert(rowOf(file) < 0 && session->pendingCount() == 0 && !page.untickedText().isEmpty());
    session->discard();
    std::cout << "ticked, then changed OK\n";
}

void gridsCase(const fs::path &fixture)
{
    const std::string Off = "beats-A-notag-44100.mp3";         // moved under a cue only Engine has so: left out, no row
    const std::string Behind = "beats-B-noencoder-44100.mp3";  // moved, but only where its cues are rekordbox's too: goes in
    const std::string Rides = "beats-B-lavc-44100.mp3";        // moved under rekordbox's cues, which go along
    const std::string RidesOff = "beats-C-badcrc-44100.mp3";   // the same, and Engine keeps a cue of its own
    const std::string Bare = "beats-D-lame-44100.mp3";         // none but a stray one
    const std::string Changed = "beats-D-lame-48000.mp3";      // moved under rekordbox's cues, one more set after the page was read
    const std::vector<std::string> all{Off, Behind, Rides, RidesOff, Bare, Changed};
    seabass::application::SyncAnalysisPolicy::setExperimentalEnabled(true);
    seabass::application::SyncAnalysisPolicy::set(true, false);

    const Stick stick = freshStick(fixture, "analysis_workflows_grids", {});
    const auto engineGrid = [&](const std::string &file) {
        return infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
            .gridFingerprintOf(rowsOf(stick, file)[2].sourceId);
    };
    const auto writeEngineCues = [&](const std::string &file, const std::vector<CuePoint> &cues) {
        infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
            .writeHotCues(rowsOf(stick, file)[2].sourceId, cues);
        invalidate(stick);
    };
    local::BeatGridLedger ledger;
    for (const std::string &file : all) {
        std::vector<testing::DressedCue> late;
        if (file == Behind) {
            const auto beats = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()), rowsOf(stick, file)[0].sourceId);
            late = {{3, static_cast<std::uint32_t>(std::lround(beats[94].timeMs + 200.0)), 0, "Late", 0, 0, 0, 0x000000}};
        }
        // rekordbox's cues are on the beats its grid gets below, not on the
        // ones Engine has.
        dress(stick, file, late, file == Off || file == Behind ? 0.0 : 200.0);
        const std::string key = seabass::application::normalizedPathKey("Contents/UnknownArtist/UnknownAlbum/" + file);
        infrastructure::engine::BeatGridWriteOptions copy;
        copy.overwriteEngineEdits = true;
        copy.keepKey = key;
        const auto result = infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
                                .writeBeatGrid(rowsOf(stick, file)[2].sourceId,
                                               infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()),
                                                                                       rowsOf(stick, file)[0].sourceId),
                                               copy);
        if (result.outcome != infrastructure::engine::BeatGridWriteResult::Outcome::Written) {
            std::cerr << file << ": grid not copied, outcome " << static_cast<int>(result.outcome) << "\n";
            assert(false);
        }
        ledger[key] = engineGrid(file);
        if (file == Off) {
            // Its waveform is rekordbox's too, all but the overview file.
            const Track row = rowsOf(stick, file)[0];
            seabass::application::BeatGridCopyItem item;
            item.rekordboxTrackId = row.sourceId;
            item.engineTrackId = rowsOf(stick, file)[2].sourceId;
            item.stickRelativePath = key;
            const auto analysis = local::rekordboxAnalysisOf(pathToUtf8(stick.pioneer()), item, nullptr, false, true);
            seabass::application::AnalysisImportOptions waveform;
            waveform.grids = false;
            waveform.overwritePlayerWaveforms = true;
            waveform.keepKey = key;
            const auto wrote = infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
                                   .importAnalysis(item.engineTrackId, analysis, waveform);
            assert(wrote.waveform == seabass::application::AnalysisImportResult::Waveform::Written);
            const bool gone = fs::remove(stick.engine() / pathFromUtf8(wrote.overviewFileRelativePath));
            assert(gone);
        }
    }
    // Engine has the cues of these as Sync Cue Points brings them; the two
    // others lack a memory cue still, so they have a row for their cues.
    seabass::application::SyncAnalysisPolicy::set(false, false);
    {
        SyncController first;
        first.analyze(stick.pioneerPath(), stick.enginePath());
        waitFor("the first check", [&] { return !first.busy(); });
        assert(first.errorMessage().isEmpty());
        const auto &plans = first.plansModel()->plans();
        for (std::size_t i = 0; i < plans.size(); ++i) {
            const std::string name = pathToUtf8(pathFromUtf8(plans[i].match.trackA.filePath).filename());
            first.setIncluded(static_cast<int>(i), name == Off || name == Behind || name == Changed);
        }
        assert(first.stagedCount() == 3);
        save(sessionOf(stick));
        invalidate(stick);
    }
    seabass::application::SyncAnalysisPolicy::set(true, false);
    std::string error;
    const bool recorded = local::writeBeatGridLedger(stick.root, ledger, &error);
    assert(recorded);
    // In step still, but not where rekordbox has it.
    for (const std::string &file : {Off, Behind}) {
        std::vector<CuePoint> cues = rowsOf(stick, file)[2].cues;
        for (CuePoint &cue : cues) {
            cue.positionMs += cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1 ? 20.0 : 0.0;
        }
        writeEngineCues(file, cues);
    }
    for (const std::string &file : {Rides, RidesOff}) {
        std::vector<CuePoint> cues = rowsOf(stick, file)[2].cues;
        if (file == RidesOff) {
            for (CuePoint &cue : cues) {
                if (cue.kind == CuePoint::Kind::Memory) {
                    // Engine's own, on no pad: it stays.
                    cue.positionMs = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()),
                                                                             rowsOf(stick, file)[0].sourceId)[5].timeMs;
                }
            }
        }
        writeEngineCues(file, cues);
    }
    {
        const std::vector<Track> rows = rowsOf(stick, Bare);
        const auto anlz = [&](const char *extension) {
            return pathToUtf8(stick.root
                              / pathFromUtf8(rows[0].analysisFile.substr(1, rows[0].analysisFile.size() - 4) + extension));
        };
        testing::dressAnalysisFiles(anlz("EXT"), anlz("DAT"), {});
        infrastructure::onelibrary::OneLibraryCueWriter one(pathToUtf8(stick.pioneer()));
        one.writeCuesForContents(one.contentIdsForFile(pathToUtf8(stick.audio(Bare))), {});
        // A press in the first second is no cue anyone set to a beat.
        writeEngineCues(Bare, {CuePoint{CuePoint::Kind::Hot, 1, 300.0, "", ""}});
        const std::vector<Track> now = rowsOf(stick, Bare);
        assert(now[0].cues.empty() && now[1].cues.empty() && now[2].cues.size() == 1);
    }
    for (const std::string &file : all) {
        shiftRekordboxGrid(stick, file, 200, file == Behind ? 90 : 0);
    }
    std::map<std::string, std::string> gridWas;
    for (const std::string &file : all) {
        gridWas[file] = engineGrid(file);
    }

    const QString leftOut = QStringLiteral("Beat grid left out: Engine's cue points would be off its beats. "
                                           "Engine keeps its beat grid, and its cue points stay as they are");
    SyncController controller;
    const auto analyze = [&] {
        controller.analyze(stick.pioneerPath(), stick.enginePath());
        waitFor("Sync's check", [&] { return !controller.busy(); });
        if (!controller.errorMessage().isEmpty()) {
            std::cerr << controller.errorMessage().toStdString() << "\n";
        }
        assert(controller.errorMessage().isEmpty());
        std::cout << "page: " << controller.analysisUncheckedText().toStdString() << "\n";
        const auto &plans = controller.plansModel()->plans();
        for (std::size_t i = 0; i < plans.size(); ++i) {
            const int at = static_cast<int>(i);
            std::cout << "row: " << plans[i].match.trackA.filePath << " " << plans[i].match.trackA.format << ">"
                      << plans[i].match.trackB.format << " dir " << static_cast<int>(plans[i].direction) << " only "
                      << controller.plansModel()->isAnalysisOnly(at) << " '"
                      << seabass::gui::SyncPlanListModel::analysisText(controller.plansModel()->analysis(at)).toStdString()
                      << "'\n";
        }
        for (const auto &conflict : controller.plansModel()->conflicts()) {
            std::cout << "conflict: " << conflict.sourceA.filePath << "\n";
        }
    };
    // The row that writes `file`'s Engine copy; -1 for none.
    const auto rowTo = [&](const std::string &file) {
        const auto &plans = controller.plansModel()->plans();
        for (std::size_t i = 0; i < plans.size(); ++i) {
            const bool toB = plans[i].direction == domain::SyncPlan::Direction::ToB;
            const Track &target = toB ? plans[i].match.trackB : plans[i].match.trackA;
            if (target.format == "engine" && plans[i].direction != domain::SyncPlan::Direction::None
                && pathToUtf8(pathFromUtf8(target.filePath).filename()) == file) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto textOf = [&](const std::string &file) {
        const int row = rowTo(file);
        return row < 0 ? QStringLiteral("no row")
                       : seabass::gui::SyncPlanListModel::analysisText(controller.plansModel()->analysis(row));
    };
    const auto expectText = [&](const std::string &file, const QString &text) {
        if (textOf(file) != text) {
            std::cerr << file << ": '" << textOf(file).toStdString() << "', expected '" << text.toStdString() << "'\n";
            assert(false);
        }
    };
    analyze();
    const QString gridOnly = QStringLiteral("Beat grid from rekordbox");
    expectText(Off, QStringLiteral("no row"));
    expectText(Behind, gridOnly);
    expectText(Rides, gridOnly);
    expectText(RidesOff, leftOut);
    expectText(Bare, gridOnly);
    expectText(Changed, gridOnly);
    const auto titleOf = [&](const std::string &file) {
        const Track row = rowsOf(stick, file)[0];
        return QStringLiteral("\"%1\"").arg(QString::fromStdString(row.title.empty() ? row.filename : row.title));
    };
    assert(controller.analysisUncheckedText()
           == QStringLiteral("rekordbox's beat grid is left out for 1 track (%1): Engine's cue points would be off its beats. "
                             "Engine keeps its beat grid, and its cue points stay as they are.").arg(titleOf(Off)));

    controller.setAllIncluded(true);
    const double lateAt = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()),
                                                                 rowsOf(stick, Changed)[0].sourceId)[94].timeMs - 200.0;
    std::vector<CuePoint> changed = rowsOf(stick, Changed)[2].cues;
    changed.push_back(CuePoint{CuePoint::Kind::Hot, 7, lateAt, "", ""});
    writeEngineCues(Changed, changed);
    std::map<std::string, Track> cuesWere;
    for (const std::string &file : all) {
        cuesWere[file] = rowsOf(stick, file)[2];
    }
    const auto note = [&] {
        QString text;
        const QVariantMap summary = sessionOf(stick)->lastSummary();
        for (auto it = summary.begin(); it != summary.end(); ++it) {
            text += it.key() + QLatin1Char('=') + it.value().toString() + it.value().toStringList().join(QLatin1Char('|'))
                + QLatin1Char('\n');
        }
        return text;
    };
    save(sessionOf(stick));
    invalidate(stick);
    std::cout << note().toStdString();
    const auto expectGrid = [&](const std::string &file, bool rekordboxs) {
        if ((engineGrid(file) != gridWas[file]) != rekordboxs) {
            std::cerr << file << ": Engine " << (rekordboxs ? "still has its grid\n" : "has rekordbox's grid\n");
            assert(false);
        }
    };
    for (const std::string &file : all) {
        expectGrid(file, file != Off && file != RidesOff && file != Changed);
    }
    for (const std::string &file : {Off, Behind, Bare, Changed}) {
        sameCues(cuesWere[file], rowsOf(stick, file)[2], 0.0, file + ", its cues untouched");
    }
    assert(note().contains(QStringLiteral("2 beat grids, as Engine's cue points would be off their beats (")));
    for (const std::string &file : {RidesOff, Changed}) {
        assert(note().contains(titleOf(file)));
    }

    // The waveform goes without the grid, and the row and the save say so.
    seabass::application::SyncAnalysisPolicy::set(true, true);
    analyze();
    expectText(Off, QStringLiteral("Waveform from rekordbox. ") + leftOut);
    controller.setIncluded(rowTo(Off), true);
    assert(controller.stagedCount() == 1);
    save(sessionOf(stick));
    invalidate(stick);
    std::cout << note().toStdString();
    expectGrid(Off, false);
    assert(note().contains(QStringLiteral("one waveform")));
    assert(note().contains(QStringLiteral("one beat grid, as Engine's cue points would be off its beats (%1)").arg(titleOf(Off))));
    analyze();
    expectText(Off, QStringLiteral("no row"));

    // #430: beat data that cannot be read is not "no grid". A row whose
    // analysed flag is down, with no waveform of the player's, would be
    // completed; instead it is named as not compared and left alone.
    shiftRekordboxGrid(stick, Behind, 200, 0);
    const std::string behind = rowsOf(stick, Behind)[2].sourceId;
    sqlExec(pathFromUtf8(stick.database()), "UPDATE PerformanceData SET beatData = x'0000100001020304', overviewWaveFormData = NULL, "
                                               "trackData = NULL WHERE trackId = " + behind);
    sqlExec(pathFromUtf8(stick.database()), "UPDATE Track SET isAnalyzed = 0 WHERE id = " + behind);
    invalidate(stick);
    analyze();
    const QString notice = controller.analysisUncheckedText();
    if (!notice.contains(titleOf(Behind)) || !notice.contains(QStringLiteral("it could not be compared with Engine's"))
        || textOf(Behind) != QStringLiteral("no row")) {
        std::cerr << "unreadable beat data: row '" << textOf(Behind).toStdString() << "', page '" << notice.toStdString()
                  << "'\n";
        assert(false);
    }
    std::cout << "grids OK\n";
}

// #414, second round. A cue set on the player that Sync copied to rekordbox
// is still one of Engine's grid at the next sync, and the main cue the
// player's own analysis sets is no reason to leave a grid out.
void gridsAgainCase(const fs::path &fixture)
{
    const std::string Set = "beats-A-notag-44100.mp3";           // a cue on Engine alone, on Engine's beat
    const std::string Default = "beats-B-noencoder-44100.mp3";   // nothing but the player's own main cue
    const std::string DefaultRides = "beats-D-lame-44100.mp3";   // the same, and a cue of rekordbox's on its way
    const std::string Moved = "beats-B-lavc-44100.mp3";          // a main cue somebody set, 150 ms from a beat
    const std::string Beside = "beats-C-badcrc-44100.mp3";       // as Set, 30 ms beside the beat, set without quantize
    // Moved's and Beside's are off Engine's grid already, so they are no
    // reason to leave rekordbox's out (#430).
    const std::vector<std::string> all{Set, Default, DefaultRides, Moved, Beside};
    seabass::application::SyncAnalysisPolicy::setExperimentalEnabled(true);
    seabass::application::SyncAnalysisPolicy::set(true, false);

    const Stick stick = freshStick(fixture, "analysis_workflows_grids_again", {});
    const std::string engineRoot = pathToUtf8(stick.engine());
    const auto engineId = [&](const std::string &file) { return rowsOf(stick, file)[2].sourceId; };
    const auto engineGrid = [&](const std::string &file) {
        return infrastructure::engine::LibdjinteropEngineCueWriter(engineRoot).gridFingerprintOf(engineId(file));
    };
    const auto beatsOf = [&](const std::string &file) {
        return infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()), rowsOf(stick, file)[0].sourceId);
    };
    const auto cueInRekordbox = [&](const std::string &file, const std::vector<testing::DressedCue> &cues) {
        const Track row = rowsOf(stick, file)[0];
        const auto anlz = [&](const char *extension) {
            return pathToUtf8(stick.root / pathFromUtf8(row.analysisFile.substr(1, row.analysisFile.size() - 4) + extension));
        };
        testing::dressAnalysisFiles(anlz("EXT"), anlz("DAT"), cues);
        invalidate(stick);
        infrastructure::onelibrary::OneLibraryCueWriter one(pathToUtf8(stick.pioneer()));
        one.writeCuesForContents(one.contentIdsForFile(pathToUtf8(stick.audio(file))), rowsOf(stick, file)[0].cues);
        invalidate(stick);
    };
    local::BeatGridLedger ledger;
    for (const std::string &file : all) {
        const std::string key = seabass::application::normalizedPathKey("Contents/UnknownArtist/UnknownAlbum/" + file);
        infrastructure::engine::BeatGridWriteOptions copy;
        copy.overwriteEngineEdits = true;
        copy.keepKey = key;
        const auto result = infrastructure::engine::LibdjinteropEngineCueWriter(engineRoot)
                                .writeBeatGrid(engineId(file), beatsOf(file), copy);
        assert(result.outcome == infrastructure::engine::BeatGridWriteResult::Outcome::Written);
        ledger[key] = engineGrid(file);
        cueInRekordbox(file, {});
        infrastructure::engine::LibdjinteropEngineCueWriter(engineRoot)
            .writeHotCues(engineId(file), file == Set || file == Beside
                              ? std::vector<CuePoint>{CuePoint{CuePoint::Kind::Hot, 1,
                                                               beatsOf(file)[40].timeMs + (file == Beside ? 30.0 : 0.0), "", ""}}
                              : std::vector<CuePoint>{});
        if (file != Set && file != Beside) {
            // As the player's analysis leaves it, or as the DJ moved it.
            auto library = djinterop::engine::v3::engine_library::load(engineRoot);
            auto performance = library.performance_data();
            const auto id = std::stoll(engineId(file));
            auto quickCues = performance.get_quick_cues(id);
            const double at = (beatsOf(file)[4].timeMs + (file == Moved ? 150.0 : 60.0)) * 44.1;
            quickCues.default_main_cue = at;
            quickCues.adjusted_main_cue = at;
            quickCues.is_main_cue_adjusted = file == Moved;
            performance.set_quick_cues(id, quickCues);
        }
        invalidate(stick);
        const auto cues = rowsOf(stick, file)[2].cues;
        assert(cues.size() == 1 && cues[0].positionMs > 1000.0);
    }
    std::string error;
    const bool recorded = local::writeBeatGridLedger(stick.root, ledger, &error);
    assert(recorded);
    for (const std::string &file : all) {
        shiftRekordboxGrid(stick, file, file == Moved ? 200 : 100, 0);
    }
    cueInRekordbox(DefaultRides, {{1, static_cast<std::uint32_t>(std::lround(beatsOf(DefaultRides)[16].timeMs)), 0, "", 0, 0, 0,
                                   0x000000}});
    std::map<std::string, std::string> gridWas;
    std::map<std::string, std::vector<Track>> rowsWere;
    for (const std::string &file : all) {
        gridWas[file] = engineGrid(file);
        rowsWere[file] = rowsOf(stick, file);
    }

    SyncController controller;
    const auto analyze = [&] {
        controller.analyze(stick.pioneerPath(), stick.enginePath());
        waitFor("Sync's check", [&] { return !controller.busy(); });
        assert(controller.errorMessage().isEmpty());
        std::cout << "page: " << controller.analysisUncheckedText().toStdString() << "\n";
        assert(controller.plansModel()->conflicts().empty());
    };
    const auto syncAll = [&] {
        controller.setAllIncluded(true);
        save(sessionOf(stick));
        invalidate(stick);
    };
    const auto expectGrid = [&](const std::string &file, bool rekordboxs, const std::string &when) {
        if ((engineGrid(file) != gridWas[file]) != rekordboxs) {
            std::cerr << when << ", " << file << ": Engine " << (rekordboxs ? "still has its grid\n" : "has rekordbox's grid\n");
            assert(false);
        }
    };
    const auto afterFirst = [&](const std::string &when) {
        expectGrid(Default, true, when);
        expectGrid(DefaultRides, true, when);
        expectGrid(Moved, true, when);
        expectGrid(Set, false, when);
        // This save only takes its cue to rekordbox; the grid follows below.
        expectGrid(Beside, false, when);
        for (const std::string &file : {Set, Beside}) {
            assert(rowsOf(stick, file)[0].cues.size() == 1 && rowsOf(stick, file)[1].cues.size() == 1);
        }
        sameCues(rowsWere[Default][2], rowsOf(stick, Default)[2], 0.0, when + ", the main cue stays");
        assert(rowsOf(stick, DefaultRides)[2].cues.size() == 2);
    };
    const auto titled = [&](const std::string &file) {
        const Track &row = rowsWere[file][0];
        return QStringLiteral("\"%1\"").arg(QString::fromStdString(row.title.empty() ? row.filename : row.title));
    };
    analyze();
    assert(controller.analysisUncheckedText().isEmpty());
    syncAll();
    afterFirst("the first save");

    // Undo Last Save takes grids and cues back alike.
    QSignalSpy finished(sessionOf(stick), &LibraryEditSession::saveFinished);
    sessionOf(stick)->undoLastSave();
    waitFor("the save", [&] { return !finished.isEmpty(); });
    assert(sessionOf(stick)->lastSummary().value("error").toString().isEmpty());
    invalidate(stick);
    for (const std::string &file : all) {
        expectGrid(file, false, "after Undo");  // every grid as before the save
        const std::vector<Track> now = rowsOf(stick, file);
        for (std::size_t i = 0; i < now.size(); ++i) {
            sameCues(rowsWere[file][i], now[i], 0.0, "after Undo, " + file + ", " + Libraries[i]);
        }
    }
    analyze();
    syncAll();
    afterFirst("the save after Undo");

    // Both libraries have the cue now, at one place: still no reason for
    // rekordbox's grid to go in under it.
    analyze();
    assert(controller.analysisUncheckedText()
           == QStringLiteral("rekordbox's beat grid is left out for 1 track (%1): Engine's cue points would be off its "
                             "beats. Engine keeps its beat grid, and its cue points stay as they are.")
                  .arg(titled(Set)));
    if (controller.plansModel()->planCount() > 0) {
        syncAll();
    }
    expectGrid(Set, false, "the next save");
    expectGrid(Beside, true, "the next save");
    for (const std::string &file : {Set, Beside}) {
        sameCues(rowsWere[file][2], rowsOf(stick, file)[2], 0.0, "the next save, the cue on Engine");
    }
    std::cout << "grids-again OK\n";
}

// #430. Copy Beat Grids leaves out a grid that would leave Engine's cue
// points off the beat, and says which: on the page, at the save, and from
// copy-beatgrids.
const std::string CueOnEngine = "beats-A-notag-44100.mp3";      // a cue on Engine alone, on Engine's beat
const std::string CueOnBoth = "beats-B-noencoder-44100.mp3";    // a cue both have, on rekordbox's beat
const std::string MainCueOnly = "beats-D-lame-44100.mp3";       // nothing but the player's own main cue
const std::string NoEngineGrid = "beats-B-lavc-44100.mp3";      // a cue, and no grid on Engine
const std::string CueSetLater = "beats-C-badcrc-44100.mp3";     // a cue set after the page was read
const std::vector<std::string> GridCueFiles{CueOnEngine, CueOnBoth, MainCueOnly, NoEngineGrid, CueSetLater};

std::string engineIdOf(const Stick &stick, const std::string &file)
{
    return rowsOf(stick, file)[2].sourceId;
}

std::string engineGridOf(const Stick &stick, const std::string &file)
{
    return infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
        .gridFingerprintOf(engineIdOf(stick, file));
}

auto rekordboxGridOf(const Stick &stick, const std::string &file)
{
    return infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer()), rowsOf(stick, file)[0].sourceId);
}

void engineCueAt(const Stick &stick, const std::string &file, double ms)
{
    infrastructure::engine::LibdjinteropEngineCueWriter(pathToUtf8(stick.engine()))
        .writeHotCues(engineIdOf(stick, file), {CuePoint{CuePoint::Kind::Hot, 1, ms, "", ""}});
    invalidate(stick);
}

// Engine holds its own copy of rekordbox's old grid for each of GridCueFiles,
// rekordbox's grid has moved 100 ms since, and each has the cues named above.
Stick gridCuesStick(const fs::path &fixture)
{
    const Stick stick = freshStick(fixture, "analysis_workflows_grid_cues", {});
    const std::string engineRoot = pathToUtf8(stick.engine());
    const auto cueInRekordbox = [&](const std::string &file, const std::vector<testing::DressedCue> &cues) {
        const Track row = rowsOf(stick, file)[0];
        const auto anlz = [&](const char *extension) {
            return pathToUtf8(stick.root / pathFromUtf8(row.analysisFile.substr(1, row.analysisFile.size() - 4) + extension));
        };
        testing::dressAnalysisFiles(anlz("EXT"), anlz("DAT"), cues);
        invalidate(stick);
        infrastructure::onelibrary::OneLibraryCueWriter one(pathToUtf8(stick.pioneer()));
        one.writeCuesForContents(one.contentIdsForFile(pathToUtf8(stick.audio(file))), rowsOf(stick, file)[0].cues);
        invalidate(stick);
    };
    local::BeatGridLedger ledger;
    for (const std::string &file : GridCueFiles) {
        const std::string key = seabass::application::normalizedPathKey("Contents/UnknownArtist/UnknownAlbum/" + file);
        infrastructure::engine::BeatGridWriteOptions copy;
        copy.overwriteEngineEdits = true;
        copy.keepKey = key;
        const auto result = infrastructure::engine::LibdjinteropEngineCueWriter(engineRoot)
                                .writeBeatGrid(engineIdOf(stick, file), rekordboxGridOf(stick, file), copy);
        assert(result.outcome == infrastructure::engine::BeatGridWriteResult::Outcome::Written);
        ledger[key] = engineGridOf(stick, file);
        cueInRekordbox(file, {});
        infrastructure::engine::LibdjinteropEngineCueWriter(engineRoot).writeHotCues(engineIdOf(stick, file), {});
        invalidate(stick);
    }
    engineCueAt(stick, CueOnEngine, rekordboxGridOf(stick, CueOnEngine)[40].timeMs);
    engineCueAt(stick, NoEngineGrid, rekordboxGridOf(stick, NoEngineGrid)[40].timeMs);
    {
        const auto mainCueRow = std::stoll(engineIdOf(stick, MainCueOnly));
        const auto gridlessRow = std::stoll(engineIdOf(stick, NoEngineGrid));
        const double mainCueMs = rekordboxGridOf(stick, MainCueOnly)[4].timeMs + 60.0;
        auto library = djinterop::engine::v3::engine_library::load(engineRoot);
        auto performance = library.performance_data();
        auto quickCues = performance.get_quick_cues(mainCueRow);
        quickCues.default_main_cue = mainCueMs * 44.1;
        quickCues.adjusted_main_cue = quickCues.default_main_cue;
        quickCues.is_main_cue_adjusted = false;
        performance.set_quick_cues(mainCueRow, quickCues);
        auto beatData = performance.get_beat_data(gridlessRow);
        beatData.is_beatgrid_set = 0;
        beatData.default_beat_grid.clear();
        beatData.adjusted_beat_grid.clear();
        performance.set_beat_data(gridlessRow, beatData);
        invalidate(stick);
    }
    std::string error;
    const bool recorded = local::writeBeatGridLedger(stick.root, ledger, &error);
    assert(recorded);
    for (const std::string &file : GridCueFiles) {
        shiftRekordboxGrid(stick, file, 100, 0);
    }
    const double onBoth = rekordboxGridOf(stick, CueOnBoth)[40].timeMs;
    cueInRekordbox(CueOnBoth, {{1, static_cast<std::uint32_t>(std::lround(onBoth)), 0, "", 0, 0, 0, 0x000000}});
    engineCueAt(stick, CueOnBoth, std::round(onBoth));
    assert(engineGridOf(stick, NoEngineGrid).empty());
    return stick;
}

void gridCuesCase(const fs::path &fixture)
{
    const Stick stick = gridCuesStick(fixture);
    std::map<std::string, std::string> gridWas;
    std::map<std::string, Track> rowWas;
    for (const std::string &file : GridCueFiles) {
        gridWas[file] = engineGridOf(stick, file);
        rowWas[file] = rowsOf(stick, file)[2];
    }
    const auto titled = [&](const std::string &file) {
        const Track row = rowsOf(stick, file)[0];
        return QStringLiteral("\"%1\"").arg(QString::fromStdString(row.title.empty() ? row.filename : row.title));
    };
    const auto leftOut = [&](const std::string &file) {
        return QStringLiteral("Beat grid left out for %1: Engine's cue points would be off its beats. Engine keeps its "
                              "beat grid, and its cue points stay as they are.").arg(titled(file));
    };
    const auto note = [&] {
        QString text;
        const QVariantMap summary = sessionOf(stick)->lastSummary();
        for (auto it = summary.begin(); it != summary.end(); ++it) {
            text += it.key() + QLatin1Char('=') + it.value().toString() + it.value().toStringList().join(QLatin1Char('|'))
                + QLatin1Char('\n');
        }
        return text;
    };
    // The page, read and ticked, with the parts it is to copy.
    const auto ticked = [&](BeatGridsController &page, bool waveforms, const std::vector<std::string> &files) {
        page.load(stick.pioneerPath(), stick.enginePath());
        waitFor("the page", [&] { return !page.loading(); });
        assert(page.errorMessage().isEmpty());
        page.setGrids(true);
        page.setWaveforms(waveforms);
        for (const std::string &file : files) {
            page.setTicked(QString::fromStdString(rowsOf(stick, file)[0].sourceId), true);
        }
        waitFor("the check", [&] { return !page.previewBusy() && page.tickedPendingCount() == 0; });
        std::cout << "page: " << page.leftAloneText().toStdString() << "\n";
    };
    const auto expectGrid = [&](const std::string &file, bool rekordboxs) {
        if ((engineGridOf(stick, file) != gridWas[file]) != rekordboxs) {
            std::cerr << file << ": Engine " << (rekordboxs ? "still has its grid\n" : "has rekordbox's grid\n");
            assert(false);
        }
    };

    {
        BeatGridsController page;
        ticked(page, false, GridCueFiles);
        assert(page.tickedCount() == static_cast<int>(GridCueFiles.size()));
        assert(page.leftAloneText().contains(leftOut(CueOnEngine)));
        assert(page.gridsToCopy() == 4);
        assert(page.canStage());
        page.stage();
        assert(page.stagedCount() == 4);
        // Set on the player between the check and the save.
        engineCueAt(stick, CueSetLater, rekordboxGridOf(stick, CueSetLater)[40].timeMs - 100.0);
        rowWas[CueSetLater] = rowsOf(stick, CueSetLater)[2];
        save(sessionOf(stick));
        invalidate(stick);
        std::cout << note().toStdString();
        assert(note().contains(leftOut(CueSetLater)));
        for (const std::string &file : GridCueFiles) {
            expectGrid(file, file == CueOnBoth || file == MainCueOnly || file == NoEngineGrid);
            sameCues(rowWas[file], rowsOf(stick, file)[2], 0.0, file + ", its cues untouched");
        }
    }

    // The waveform goes without the grid, and the save says so.
    {
        BeatGridsController page;
        ticked(page, true, {CueOnEngine});
        assert(page.leftAloneText().contains(leftOut(CueOnEngine)));
        assert(page.gridsToCopy() == 0 && page.waveformsToCopy() == 1);
        page.stage();
        assert(page.stagedCount() == 1);
        save(sessionOf(stick));
        invalidate(stick);
        std::cout << note().toStdString();
        assert(note().contains(leftOut(CueOnEngine)));
        assert(page.lastSaveWaveforms() == 1 && page.lastSaveGrids() == 0);
        expectGrid(CueOnEngine, false);
    }
    std::cout << "grid-cues OK\n";
}

// The same stick for copy-beatgrids, left in `destination`, with the grids it
// had beside it.
void gridCuesForCli(const fs::path &fixture, const fs::path &destination)
{
    const Stick stick = gridCuesStick(fixture);
    fs::remove_all(destination);
    fs::create_directories(destination.parent_path());
    fs::copy(stick.root, destination, fs::copy_options::recursive);
    std::ofstream grids(pathFromUtf8(pathToUtf8(destination) + ".grids"));
    for (const std::string &file : GridCueFiles) {
        grids << file << ' ' << engineGridOf(stick, file) << '\n';
    }
    assert(grids.good());
}

// After copy-beatgrids: every grid is rekordbox's but the one under a cue.
void gridCuesCliCheck(const fs::path &destination)
{
    const Stick stick{destination};
    std::ifstream grids(pathFromUtf8(pathToUtf8(destination) + ".grids"));
    std::string line;
    std::size_t read = 0;
    while (std::getline(grids, line)) {
        const std::string file = line.substr(0, line.find(' '));
        const std::string was = line.substr(line.find(' ') + 1);
        const bool moved = engineGridOf(stick, file) != was;
        if (moved != (file != CueOnEngine)) {
            std::cerr << file << ": Engine " << (moved ? "has rekordbox's grid\n" : "still has its grid\n");
            assert(false);
        }
        ++read;
    }
    assert(read == GridCueFiles.size());
    std::cout << "grid-cues copy-beatgrids OK\n";
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    if (argc != 3 && argc != 4) {
        std::cerr << "usage: analysis_workflows_test <tests/fixtures/cue-offsets> restore|restore-accent|again-accent|beside-beat|interrupted|sync|plain-sync|ticks|grids|grids-again|grid-cues|edits\n"
                     "       analysis_workflows_test <tests/fixtures/cue-offsets> grid-cues-stick|grid-cues-check <directory>\n";
        return 2;
    }
    const bool die = std::string(argv[1]) == "--die";
    const std::string scope = die ? "child" : argv[2];
    // The child ends in _Exit, so what it needs goes in its parent's scratch
    // directory, beside the stick.
    const fs::path scratch = die ? pathFromUtf8(argv[2]).parent_path() : testing::scratchRoot();
    testing::sandboxSeabassHome(scratch / ("analysis_workflows_home_" + scope));
    testing::sandboxSettings(scratch / ("analysis_workflows_config_" + scope));
    if (die) {
        testing::detail::setPathEnv("TMPDIR", scratch);  // its database read copies too
        testing::detail::setPathEnv("TMP", scratch);
    }
    // No stick left behind by a failed assert: the temp directory is RAM on
    // some machines.
    std::signal(SIGABRT, [](int) { testing::detail::removeScratch(); });
    QCoreApplication app(argc, argv);
    if (die) {
        return dieHalfway(Stick{pathFromUtf8(argv[2])});
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    if (scope == "restore") {
        restoreCase(fixture);
    } else if (scope == "restore-accent") {
        restoreAccentCase(fixture, false);
    } else if (scope == "again-accent") {
        restoreAccentCase(fixture, true);
    } else if (scope == "beside-beat") {
        besideBeatCase(fixture);
    } else if (scope == "interrupted") {
        interruptedCase(fixture);
    } else if (scope == "sync") {
        syncCase(fixture);
    } else if (scope == "plain-sync") {
        plainSyncCase(fixture);
    } else if (scope == "ticks") {
        ticksCase(fixture);
        tickedThenChangedCase(fixture);
    } else if (scope == "grids") {
        gridsCase(fixture);
    } else if (scope == "grids-again") {
        gridsAgainCase(fixture);
    } else if (scope == "grid-cues") {
        gridCuesCase(fixture);
    } else if (scope == "grid-cues-stick" && argc == 4) {
        gridCuesForCli(fixture, pathFromUtf8(argv[3]));
    } else if (scope == "grid-cues-check" && argc == 4) {
        gridCuesCliCheck(pathFromUtf8(argv[3]));
    } else if (scope == "edits") {
        editsCase(fixture);
    } else {
        std::cerr << "unknown case " << scope << "\n";
        return 2;
    }
    return 0;
}
