// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Sync after rekordbox Export over Seabass's own analysis (#236). Tracks
// imported with Seabass's analysis, a hot cue on Engine on a beat of
// Seabass's grid, a record of the stick, and then a rekordbox Export that
// replaces the analysis of all but one (the .DAT's grid moved) and changes
// every rating. rekordbox's grid goes over Seabass's on Engine unasked only
// where the same save settles the track's cues: a ticked move takes them
// along, none would move, or there are none. In every other case the grid
// is a question and Engine's stays. A ticked move lands the cue on
// rekordbox's beat with a Cue Origins line written first; Undo Last Save
// puts m.db and the record back.
//
// Run twice: with the tracks as the import left them, and ("analyse-again")
// analysed again after it, which puts their grids into the beat grid ledger
// too, where they look like grids copied from rekordbox. The page has to say
// the same of both.

#include <QCoreApplication>
#include <QSignalSpy>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/sync_analysis_policy.hpp"
#include "domain/engine_update_planning.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "gui/track_import_controller.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

#include "engine_change_fixture.hpp"
#include "leave_out_unticked.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "rekordbox_baseline_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
namespace local = infrastructure::local;
using infrastructure::rekordbox::AnlzFile;
using Row = RekordboxExportSyncListModel::Row;

namespace
{

fs::path &stickLog()
{
    static fs::path log;
    return log;
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        std::ifstream in(stickLog());
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);) {
            if (line.find("beat grids") != std::string::npos || line.find("rror") != std::string::npos) {
                lines.push_back(line);
            }
        }
        for (std::size_t i = lines.size() > 12 ? lines.size() - 12 : 0; i < lines.size(); ++i) {
            std::cerr << "  log: " << lines[i].substr(0, 700) << std::endl;
        }
        std::fflush(nullptr);
        std::_Exit(1);
    }
}

void writeMonoWav(const fs::path &file, const std::vector<std::int16_t> &samples)
{
    fs::create_directories(file.parent_path());
    const std::uint32_t frames = static_cast<std::uint32_t>(samples.size());
    std::ofstream out(file, std::ios::binary);
    const auto u32 = [&](std::uint32_t v) { out.write(reinterpret_cast<const char *>(&v), 4); };
    const auto u16 = [&](std::uint16_t v) { out.write(reinterpret_cast<const char *>(&v), 2); };
    out << "RIFF";
    u32(36 + frames * 2);
    out << "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(44100);
    u32(88200);
    u16(2);
    u16(16);
    out << "data";
    u32(frames * 2);
    out.write(reinterpret_cast<const char *>(samples.data()), frames * 2);
}

// A kick on every beat at `bpm`, the first at `firstAt` seconds.
void writeBeatWav(const fs::path &file, int seconds, double bpm, double firstAt = 0.25)
{
    const std::uint32_t frames = static_cast<std::uint32_t>(seconds) * 44100;
    std::vector<std::int16_t> samples(frames, 0);
    const double beat = 60.0 / bpm * 44100.0;
    for (double at = firstAt * 44100.0; at < frames; at += beat) {
        for (std::uint32_t i = 0; i < 6615 && static_cast<std::uint32_t>(at) + i < frames; ++i) {
            const double t = i / 44100.0;
            samples[static_cast<std::uint32_t>(at) + i] =
                static_cast<std::int16_t>(24000.0 * std::exp(-t * 30.0) * std::sin(2.0 * 3.14159265358979 * 60.0 * t));
        }
    }
    writeMonoWav(file, samples);
}

using seabass::tests::waitFor;

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::uint32_t fourcc(const char (&text)[5])
{
    return (std::uint32_t(std::uint8_t(text[0])) << 24) | (std::uint32_t(std::uint8_t(text[1])) << 16)
           | (std::uint32_t(std::uint8_t(text[2])) << 8) | std::uint32_t(std::uint8_t(text[3]));
}

std::uint32_t readBE(const std::string &bytes, std::size_t at)
{
    return (std::uint32_t(std::uint8_t(bytes[at])) << 24) | (std::uint32_t(std::uint8_t(bytes[at + 1])) << 16)
           | (std::uint32_t(std::uint8_t(bytes[at + 2])) << 8) | std::uint32_t(std::uint8_t(bytes[at + 3]));
}

void writeBE(std::string &bytes, std::size_t at, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        bytes[at + static_cast<std::size_t>(i)] = static_cast<char>((v >> (24 - 8 * i)) & 0xff);
    }
}

// Every beat of the PQTZ, from beat `from` on, `shiftMs` later: rekordbox's
// analysis, as an export writes one, in place of Seabass's.
void shiftGrid(AnlzFile &dat, int shiftMs, std::uint32_t from = 0)
{
    for (auto &section : dat.sections) {
        if (section.fourcc == fourcc("PQTZ")) {
            const std::uint32_t lenHeader = readBE(section.rawBytes, 4);
            const std::uint32_t count = readBE(section.rawBytes, 20);
            for (std::uint32_t i = from; i < count; ++i) {
                const std::size_t at = lenHeader + i * 8 + 4;
                writeBE(section.rawBytes, at, readBE(section.rawBytes, at) + static_cast<std::uint32_t>(shiftMs));
            }
        }
    }
}

void sqlExec(const fs::path &file, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    require(sqlite3_open(pathToUtf8(file).c_str(), &handle) == SQLITE_OK, "m.db opens");
    char *error = nullptr;
    const int done = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &error);
    require(done == SQLITE_OK, sql + ": " + (error ? error : ""));
    sqlite3_close(handle);
}

void waitUntilIdle(RekordboxExportSyncController &controller)
{
    require(seabass::tests::waitUntil([&] { return !controller.busy(); }), "the page is done");
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: export_sync_seabass_analysis_test <tests/fixtures/anonymized_library> [analyse-again|copied]\n";
        return 2;
    }
    const bool analyseAgain = argc > 2 && std::string(argv[2]) == "analyse-again";
    // #414: Engine's grids are ones Seabass copied from rekordbox before.
    const bool copied = argc > 2 && std::string(argv[2]) == "copied";
    const std::string scratch = analyseAgain ? "export_sync_seabass_again"
        : copied                             ? "export_sync_seabass_copied"
                                             : "export_sync_seabass";
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / (scratch + "_home"));
    testing::sandboxSettings(testing::scratchRoot() / (scratch + "_config"));
    QCoreApplication app(argc, argv);
    // Tests what a selection stages: the list opens ticked, and stageSelected()
    // stages it.
    seabass::gui::RekordboxExportSyncController::setStageByHandForTesting(true);
    using application::SyncAnalysisPolicy;
    SyncAnalysisPolicy::reset();
    SyncAnalysisPolicy::set(true, false);
    SyncAnalysisPolicy::setExperimentalEnabled(true);

    const fs::path computer = testing::scratchRoot() / (scratch + "_computer");
    fs::remove_all(computer);
    const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, scratch + "_stick");
    testing::levelImportCounter(stick);
    const QString pioneer = stick.pioneerPath();
    const QString engine = stick.enginePath();
    stickLog() = stick.root / "Seabass" / "seabass.log";
    const std::string pdbFile = pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb");

    TrackImportController importer;
    importer.setExperimentalEnabled(true);
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(pioneer));
    require(session != nullptr, "the stick has an edit session");
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    const auto invalidate = [&]() { LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root)); };
    const auto saveNow = [&]() {
        finished.clear();
        session->save();
        require(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }), "save ends");
        return session->lastSummary();
    };
    const auto undoNow = [&]() {
        finished.clear();
        session->undoLastSave();
        require(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }), "undo ends");
    };
    const auto keyOf = [&](const std::string &name) {
        return application::normalizedPathKey("Contents/UnknownArtist/" + scratch + "_computer/" + name);
    };
    const auto rowOf = [](auto &&reader, const std::string &name) {
        for (const auto &track : reader.readAll()) {
            if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == name) {
                return track;
            }
        }
        require(false, name + " is in the library");
        return domain::Track{};
    };
    const auto pdbRow = [&](const std::string &name) {
        return rowOf(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)), name);
    };
    const auto engineRow = [&](const std::string &name) {
        return rowOf(infrastructure::engine::LibdjinteropEngineReader(stick.engineUtf8()), name);
    };
    const auto datOf = [&](const std::string &name) {
        const std::string dat = pdbRow(name).analysisFile;
        return stick.root / pathFromUtf8(dat.substr(1));
    };
    const auto engineGrid = [&](const std::string &name) {
        return infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8())
            .gridFingerprintOf(engineRow(name).sourceId);
    };
    const auto padOf = [](const domain::Track &row, int number) {
        for (const auto &cue : row.cues) {
            if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == number) {
                return cue.positionMs;
            }
        }
        return -1.0;
    };
    const auto hotCueOf = [&](const std::string &name) { return padOf(engineRow(name), 1); };
    const auto originsOf = [&](const std::string &name) {
        const fs::path file = local::cueOriginsFile(stick.root, keyOf(name));
        std::vector<domain::CueOrigin> lines;
        if (!fs::is_regular_file(file)) {
            return lines;
        }
        for (const auto &block : local::parseCueOriginsFile(bytesOf(file)).blocks) {
            if (block.key == keyOf(name) && block.record) {
                lines = block.record->cues;
            }
        }
        return lines;
    };
    const auto logText = [&]() { return bytesOf(stickLog()); };

    // The import, with Seabass's analysis.
    const std::vector<std::string> names{
        "s one.wav",    // 6 ms later in the export: the cue moves, ticked
        "s two.wav",    // not in the export: Seabass's analysis still
        "s three.wav",  // 200 ms: too different to match the beats
        "s four.wav",   // 30 ms: a move, not ticked by itself
        "s five.wav",   // its cues changed on both sides: a cue conflict
        "s six.wav",    // its cues changed in rekordbox: a cue row
        "s seven.wav",  // comes only through a rating conflict
        "s eight.wav",  // its beat grid was asked about and answered before
        "s nine.wav",   // no cue on Engine
        "s ten.wav",    // a rating and a comment
        "s eleven.wav",    // a cue made on Engine since: it goes back to rekordbox
        "s twelve.wav",    // 200 ms, and its cue 8 ms off the beat: asked
        "s thirteen.wav",  // its cue between two beats, on neither: not asked (#430)
        "s fourteen.wav",  // the grid moves only far behind its cues, one on a beat, one on none
        "s fifteen.wav",   // one cue on a beat, one on none
        "s sixteen.wav",   // its grid locked on the player
        "s seventeen.wav",  // one cue, changed on both sides: a cue conflict and no cue row
        // The next five have their cue in rekordbox too, near enough for the
        // two to be one cue: no cue row.
        "s eighteen.wav",      // where the move takes Engine's
        "s nineteen.wav",      // level with Engine's, 4 ms from Seabass's beat
        "s twenty.wav",        // 40 ms off, in neither place
        "s twenty one.wav",    // a loop, both ends where the move takes Engine's
        "s twenty two.wav",    // a loop, its end elsewhere
        // Both have an Engine cue on no beat, and rekordbox brings a cue on one
        // of the old grid's: the cue row's cue is looked at too (#430).
        "s cue row far.wav",   // 200 ms
        "s cue row near.wav",  // 30 ms
        // The next two get a cue row too, and Engine's own cues do not say
        // what it brings (#430).
        "s later cue.wav",  // the grid moves only far behind Engine's cue, not behind rekordbox's
        "s bare cue.wav",   // no cue on Engine
        "m one.mp3",    // an MP3, its cue on a beat
        "m two.mp3",    // an MP3, its cue on no beat, but where Engine counts one: not asked
    };
    QVariantList files;
    // Each its own length: one sound twice is one track to the import.
    int seconds = 40;
    for (const auto &name : names) {
        if (name.ends_with(".wav")) {
            writeBeatWav(computer / name, seconds++, 120.0);
        } else {
            // Engine counts these two's time from another place than
            // rekordbox: 51 ms and 47 ms.
            fs::create_directories(computer);
            fs::copy_file(fixture.parent_path() / "beat-click"
                              / (name == "m one.mp3" ? "beats-D-lame-44100.mp3" : "beats-D-lame-48000.mp3"),
                          computer / name);
        }
        files << pathToQString(computer / name);
    }
    require(importer.importFiles(pioneer, engine, files, QStringLiteral("Seabass"), true), "the import starts");
    require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }), "import ends");
    require(saveNow().value("error").toString().isEmpty(), "the import is saved");
    {
        std::string error;
        const auto ledger = local::readAnalysisLedger(stick.root, &error);
        for (const auto &name : names) {
            const auto entry = ledger.find(keyOf(name));
            require(entry != ledger.end() && !entry->second.rekordboxGrid.empty() && !entry->second.engineGrid.empty(),
                    "the import recorded both grids of " + name);
        }
    }
    invalidate();
    if (analyseAgain) {
        for (const auto &name : names) {
            require(importer.analyseTrackAgain(pioneer, engine, QString::fromStdString(engineRow(name).filePath)),
                    "Analyse again of " + name + " starts: " + importer.errorMessage().toStdString());
            require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }),
                    "Analyse again ends");
            require(importer.lastReanalysis().value("analysed").toInt() == 1, name + " was analysed again");
        }
        require(saveNow().value("error").toString().isEmpty(), "Analyse again is saved");
        invalidate();
    }
    {
        std::string error;
        const auto copied = local::readBeatGridLedger(stick.root, &error);
        for (const auto &name : names) {
            const auto entry = copied.find(keyOf(name));
            require((entry != copied.end() && entry->second == engineGrid(name)) == analyseAgain,
                    name + (analyseAgain ? "'s grid is in the beat grid ledger too" : "'s grid is not in the beat grid ledger"));
        }
    }
    // A hot cue on beat 8 of Seabass's grid on Engine.
    std::map<std::string, double> seabassBeat8;
    std::map<std::string, std::string> seabassEngineGrid;
    for (const auto &name : names) {
        const domain::Track row = engineRow(name);
        const auto beats = infrastructure::engine::readTrackAnalysis(stick.engineUtf8(), row.sourceId).beats;
        require(beats.size() > 12, name + " has Seabass's grid on Engine");
        infrastructure::engine::LibdjinteropEngineCueWriter writer(stick.engineUtf8());
        const double shift = writer.cueTimelineShiftMs(row.sourceId);
        require(name.ends_with(".mp3") ? shift > 40.0 && shift < 60.0 : shift == 0.0,
                name + ": Engine's timeline against rekordbox's: " + std::to_string(shift));
        // The beat on rekordbox's timeline, where cues are read and written.
        seabassBeat8[name] = beats[8].timeMs + (name == "m two.mp3" ? 0.0 : shift)
            + (name == "s twelve.wav" ? 8.0 : name == "s nineteen.wav" ? 4.0 : 0.0)
            + (name == "s thirteen.wav" || name.starts_with("s cue row ") ? 120.0 : 0.0);
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = seabassBeat8[name];
        cue.color = "#00FF00";
        if (name.starts_with("s twenty ")) {
            cue.isLoop = true;
            cue.loopEndMs = beats[12].timeMs;
        }
        std::vector<domain::CuePoint> cues{cue};
        if (name == "s fourteen.wav" || name == "s fifteen.wav") {
            cue.hotCueNumber = 2;
            cue.positionMs = beats[10].timeMs + 120.0;
            cues.push_back(cue);
        }
        if (name != "s nine.wav" && name != "s bare cue.wav") {
            writer.writeHotCues(row.sourceId, cues);
        }
        if (name == "s sixteen.wav") {
            sqlExec(pathFromUtf8(stick.db), "UPDATE Track SET isBeatGridLocked = 1 WHERE id = " + row.sourceId);
        }
        seabassEngineGrid[name] = engineGrid(name);
    }
    if (copied) {
        // No analysis of Seabass's on record, and each grid on Engine down as
        // copied from rekordbox, but s nine's and s sixteen's: those are the
        // player's.
        std::string error;
        require(local::writeAnalysisLedger(stick.root, {}, [](const std::string &) {}, &error), "no analysis: " + error);
        local::BeatGridLedger ledger;
        for (const auto &name : names) {
            if (name != "s nine.wav" && name != "s sixteen.wav") {
                ledger[keyOf(name)] = seabassEngineGrid[name];
            }
        }
        require(local::writeBeatGridLedger(stick.root, ledger, &error), "the copied grids: " + error);
        // s two's cue is rekordbox's too, at one place in both.
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = seabassBeat8["s two.wav"];
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer))
            .writeHotCues(pdbRow("s two.wav").sourceId, {cue});
    }
    invalidate();

    // The stick's record: everything offered now left as it is.
    RekordboxExportSyncController controller;
    const auto analyze = [&]() {
        invalidate();
        controller.analyze(QStringLiteral("TEST"), pioneer, engine);
        waitUntilIdle(controller);
        require(controller.errorMessage().isEmpty(), "the page reads: " + controller.errorMessage().toStdString());
    };
    const auto untickAll = [&]() {
        for (const char *section : {"playlists", "tracksToAdd", "tracksToRemove", "membership", "metadataToEngine",
                                    "cuesToEngine", "restoresToRekordbox"}) {
            controller.setSectionIncluded(QString::fromLatin1(section), false);
        }
    };
    analyze();
    untickAll();
    seabass::testing::stageLeavingOut(controller);
    require(controller.errorMessage().isEmpty(), "the record is staged");
    require(saveNow().value("error").toString().isEmpty(), "the record is saved");
    require(testing::readBaseline(stick).has_value(), "the stick has a record");
    // The page reads the stick again after a save: done before the export,
    // or the next analyze() would be that read's.
    waitUntilIdle(controller);

    // s eight's beat grid was asked about before and left as Engine's.
    {
        auto record = *testing::readBaseline(stick);
        record.declined[domain::analysisItemKey(domain::AnalysisEdit::Part::Grid, keyOf("s eight.wav"))] = "as it was then";
        testing::plantBaseline(stick, record);
    }
    // The export: rekordbox's analysis over Seabass's on all but s two, and
    // a new rating on every one.
    std::map<std::string, int> exportShiftMs;
    for (const auto &name : names) {
        if (name != "s two.wav") {
            exportShiftMs[name] = name == "s three.wav" || name == "s twelve.wav" || name == "s cue row far.wav"
                    || name == "s bare cue.wav" ? 200
                : name == "s four.wav" || name == "s cue row near.wav"                     ? 30
                                                                                           : 6;
        }
    }
    if (copied) {
        // s two's grid and its cue moved in rekordbox, too far to pass for one place.
        exportShiftMs["s two.wav"] = 3200;
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = seabassBeat8["s two.wav"] + 3200.0;
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer))
            .writeHotCues(pdbRow("s two.wav").sourceId, {cue});
    }
    // Cues made in rekordbox since the record (s five and s six), and one
    // made on Engine (s five), and a rating given on Engine (s seven).
    const auto hot = [](int number, double at) {
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = number;
        cue.positionMs = at;
        return cue;
    };
    for (const std::string name : {"s five.wav", "s six.wav", "s seventeen.wav"}) {
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer))
            .writeHotCues(pdbRow(name).sourceId, {hot(name == "s six.wav" ? 2 : 1, seabassBeat8[name] + 3006.0)});
    }
    for (const std::string name : {"s cue row far.wav", "s cue row near.wav"}) {
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer))
            .writeHotCues(pdbRow(name).sourceId, {hot(2, seabassBeat8[name] - 120.0 + 2000.0)});
    }
    // On beat 44 and beat 12 of Seabass's grid: both off rekordbox's.
    for (const auto &[name, beatsOn] : std::map<std::string, int>{{"s later cue.wav", 36}, {"s bare cue.wav", 4}}) {
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer))
            .writeHotCues(pdbRow(name).sourceId, {hot(2, seabassBeat8[name] + beatsOn * 500.0)});
    }
    {
        infrastructure::engine::LibdjinteropEngineCueWriter writer(stick.engineUtf8());
        writer.writeHotCues(engineRow("s five.wav").sourceId,
                            {hot(1, seabassBeat8["s five.wav"]), hot(2, seabassBeat8["s five.wav"] + 2000.0)});
        writer.writeRating(engineRow("s seven.wav").sourceId, 2);
        const auto inRekordbox = [&](const std::string &name, double at, double loopEnd) {
            domain::CuePoint cue = hot(1, at);
            cue.isLoop = loopEnd > 0.0;
            cue.loopEndMs = loopEnd;
            infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer)).writeHotCues(pdbRow(name).sourceId, {cue});
        };
        inRekordbox("s eighteen.wav", seabassBeat8["s eighteen.wav"] + 6.0, 0.0);
        inRekordbox("s nineteen.wav", seabassBeat8["s nineteen.wav"], 0.0);
        inRekordbox("s twenty.wav", seabassBeat8["s twenty.wav"] + 40.0, 0.0);
        inRekordbox("s twenty one.wav", seabassBeat8["s twenty one.wav"] + 6.0, seabassBeat8["s twenty one.wav"] + 2006.0);
        inRekordbox("s twenty two.wav", seabassBeat8["s twenty two.wav"] + 6.0, seabassBeat8["s twenty two.wav"] + 2050.0);
        // On another beat of Seabass's grid from here on.
        seabassBeat8["s seventeen.wav"] += 2000.0;
        writer.writeHotCues(engineRow("s seventeen.wav").sourceId, {hot(1, seabassBeat8["s seventeen.wav"])});
        writer.writeHotCues(engineRow("s eleven.wav").sourceId,
                            {hot(1, seabassBeat8["s eleven.wav"]), hot(3, seabassBeat8["s eleven.wav"] + 4000.0)});
    }
    for (const auto &[name, shift] : exportShiftMs) {
        AnlzFile dat = AnlzFile::readRaw(pathToUtf8(datOf(name)));
        shiftGrid(dat, shift, name == "s fourteen.wav" || name == "s later cue.wav" ? 40 : 0);
        dat.writeRaw(pathToUtf8(datOf(name)));
    }
    for (const auto &name : names) {
        infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
        require(rows.setTrackRating(static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId)), 4), "a rating");
        std::string refusal;
        require(name != "s ten.wav"
                    || rows.setTrackComment(static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId)), "peak time", &refusal),
                "a comment: " + refusal);
        require(rows.commit(), "export.pdb takes the rating");
    }
    // A read the save started in the background must not put the catalog
    // from before the export back in the cache.
    LibraryCatalogCache::instance().waitUntilPrefetchIdle();
    LibraryCatalogCache::instance().waitUntilRefreshesIdle();
    invalidate();
    const auto rekordboxBeat8 = [&](const std::string &name) {
        return infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), pdbRow(name).sourceId)[8].timeMs;
    };
    require(std::abs(rekordboxBeat8("s one.wav") - seabassBeat8["s one.wav"] - 6.0) < 1.0, "s one's grid is 6 ms later");

    const auto moveRowOf = [&](const std::string &name) -> const Row * {
        for (const Row &row : controller.rows()->rows()) {
            if (row.kind == QLatin1String("cueMove") && row.header.key == domain::cueGridMoveItemKey(keyOf(name))) {
                return &row;
            }
        }
        return nullptr;
    };
    const auto moveRowIndex = [&](const std::string &name) {
        const auto &rows = controller.rows()->rows();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].kind == QLatin1String("cueMove") && rows[i].header.key == domain::cueGridMoveItemKey(keyOf(name))) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    const auto onlyOurRatings = [&]() {
        // Engine's cues that go back to rekordbox stay ticked, as offered.
        controller.setSectionIncluded(QStringLiteral("tracksToAdd"), false);
        controller.setSectionIncluded(QStringLiteral("tracksToRemove"), false);
        controller.setSectionIncluded(QStringLiteral("playlists"), false);
        controller.setSectionIncluded(QStringLiteral("membership"), false);
    };
    const auto rowIndex = [&](const QString &kind, const std::string &name) {
        const auto &rows = controller.rows()->rows();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].kind == kind && rows[i].header.key.ends_with(keyOf(name))) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    // The conflict over the track's cues, rating or grid, by its key.
    const auto conflictIndex = [&](const std::string &about, const std::string &name) {
        const auto &rows = controller.rows()->rows();
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (rows[i].section == RekordboxExportSyncListModel::Section::Conflicts
                && rows[i].header.key.find(about) != std::string::npos && rows[i].header.key.find(keyOf(name)) != std::string::npos) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };

    // (a) The page counts the replaced ones. rekordbox's grid goes over
    // Seabass's unasked only where the cues are settled by the same save.
    analyze();
    const auto gridQuestionOf = [&](const std::string &name) {
        return conflictIndex("analysis:grid:", name) >= 0;
    };
    const auto whyAsked = [&](const std::string &name) {
        const int at = conflictIndex("analysis:grid:", name);
        return at < 0 ? std::string() : controller.rows()->rows()[static_cast<std::size_t>(at)].header.reasonText;
    };
    for (const Row &row : controller.rows()->rows()) {
        for (const auto &name : names) {
            if (row.header.key.find(keyOf(name)) != std::string::npos) {
                std::cout << "  row: " << row.kind.toStdString() << " " << row.header.key << " ticked " << row.included << "\n";
            }
        }
    }
    if (copied) {
        const std::set<std::string> asked{"s three.wav", "s five.wav",   "s six.wav",      "s seven.wav",   "s eight.wav",
                                          "s nine.wav",  "s eleven.wav", "s sixteen.wav",
                                          "s seventeen.wav", "s nineteen.wav", "s twenty.wav", "s twenty two.wav",
                                          "s twelve.wav", "s cue row far.wav", "s cue row near.wav", "s later cue.wav"};
        const std::set<std::string> moving{"s one.wav", "s four.wav", "s ten.wav", "s fifteen.wav", "s eighteen.wav",
                                           "s twenty one.wav", "m one.mp3"};
        const auto theQuestions = [&](const std::string &when) {
            for (const auto &name : names) {
                require(gridQuestionOf(name) == (asked.count(name) > 0),
                        when + name + (asked.count(name) ? "'s grid is a question" : "'s grid is no question"));
                require((moveRowOf(name) != nullptr) == (moving.count(name) > 0),
                        when + name + (moving.count(name) ? "'s cues are offered a move" : "'s cues are offered no move"));
            }
        };
        theQuestions("");
        std::cout << "  asked: " << whyAsked("s three.wav") << "\n  row: " << moveRowOf("s one.wav")->header.reasonText << "\n";
        for (const std::string &name : asked) {
            require((whyAsked(name).find("Seabass copied this track's beat grid from rekordbox before") != std::string::npos)
                            == (name != "s nine.wav" && name != "s sixteen.wav")
                        && whyAsked(name).find("Seabass analysed") == std::string::npos,
                    name + "'s question says whose grid Engine has: " + whyAsked(name));
        }
        require(moveRowOf("s one.wav")->included && !moveRowOf("s four.wav")->included, "the near move is ticked, the far one not");
        require(moveRowOf("s one.wav")->header.reasonText.find("Seabass copied this track's beat grid") == 0,
                "the row says that the grid is a copied one");
        require(rowIndex(QStringLiteral("cues"), "s two.wav") >= 0, "s two has a cue row");
        std::map<std::string, std::pair<std::string, double>> was;
        for (const auto &name : names) {
            was[name] = {engineGrid(name), hotCueOf(name)};
        }
        const auto asItWas = [&](const std::string &name, const std::string &when) {
            require(engineGrid(name) == was[name].first && std::abs(hotCueOf(name) - was[name].second) < 0.5,
                    name + "'s grid and cue on Engine are as they were " + when);
        };
        const auto moved = [&](const std::string &name) {
            require(engineGrid(name) != was[name].first && std::abs(hotCueOf(name) - rekordboxBeat8(name)) < 1.0,
                    name + " has rekordbox's grid, its cue on the same beat");
        };
        const auto syncNow = [&]() {
            seabass::testing::stageLeavingOut(controller);
            require(controller.errorMessage().isEmpty(), "staged: " + controller.errorMessage().toStdString());
        };
        const auto savedNow = [&]() {
            require(saveNow().value("error").toString().isEmpty(), "the sync is saved");
            waitUntilIdle(controller);
            invalidate();
        };

        // One answer for every question: rekordbox's.
        onlyOurRatings();
        controller.resolveAllConflicts(true);
        syncNow();
        savedNow();
        for (const std::string &name : asked) {
            require(engineGrid(name) != was[name].first, name + " has rekordbox's grid by the one answer");
        }
        require(std::abs(hotCueOf("s three.wav") - was["s three.wav"].second) < 0.5, "s three's cue stays, as the question said");
        for (const std::string name : {"s one.wav", "s ten.wav", "s fifteen.wav", "s eighteen.wav", "s twenty one.wav", "m one.mp3"}) {
            moved(name);
        }
        moved("s two.wav");
        require(engineGrid("s fourteen.wav") != was["s fourteen.wav"].first, "s fourteen's grid goes in, no cue in its way");
        asItWas("s four.wav", "with its move unticked");
        undoNow();
        require(finished.first().first().toMap().value("error").toString().isEmpty(), "the undo goes through");
        waitUntilIdle(controller);
        invalidate();
        for (const auto &name : names) {
            asItWas(name, "before the sync");
        }

        // s two's cue row is left alone at the save (a folder where its record
        // goes): its grid stays out too.
        analyze();
        onlyOurRatings();
        controller.resolveAllConflicts(false);
        syncNow();
        const fs::path record = local::cueOriginsFile(stick.root, keyOf("s two.wav"));
        fs::create_directories(record);
        savedNow();
        fs::remove_all(record);
        require(logText().find("where its cue points were first could not be recorded") != std::string::npos
                    || logText().find("its cue origins could not be recorded") != std::string::npos,
                "s two's cue row was left alone");
        moved("s one.wav");
        asItWas("s two.wav", "when its cue row was left alone");
        undoNow();
        waitUntilIdle(controller);
        invalidate();

        // One answer, Engine's; s two's cue row unticked: its grid would leave
        // Engine's cue behind. s eighteen's cue moved after the page was read.
        analyze();
        theQuestions("again: ");
        onlyOurRatings();
        controller.resolveAllConflicts(false);
        controller.setIncluded(rowIndex(QStringLiteral("cues"), "s two.wav"), false);
        syncNow();
        domain::CuePoint cue = hot(1, was["s eighteen.wav"].second + 40.0);
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8())
            .writeHotCues(engineRow("s eighteen.wav").sourceId, {cue});
        was["s eighteen.wav"].second += 40.0;
        savedNow();
        for (const std::string &name : asked) {
            require(engineGrid(name) == was[name].first, name + " keeps Engine's grid by the one answer");
        }
        moved("s one.wav");
        asItWas("s two.wav", "without its cue row");
        asItWas("s eighteen.wav", "when its cue changed after the page was read");

        // #448: s four's far move was offered unticked beside its rating
        // row, which brings the track into the save, and that save went past
        // it: the rating landed, the move was left alone by nobody's choice.
        // That is no "no": when rekordbox's rating of s four changes again
        // and a row brings the track back, the move is asked again,
        // unticked, and the grid is no question of its own.
        asItWas("s four.wav", "with its move left alone");
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            require(rows.setTrackRating(static_cast<std::uint32_t>(std::stoul(pdbRow("s four.wav").sourceId)), 5)
                        && rows.commit(),
                    "s four's rating changes in rekordbox");
        }
        analyze();
        require(rowIndex(QStringLiteral("rating"), "s four.wav") >= 0, "a rating row brings s four back");
        {
            const Row *farMove = moveRowOf("s four.wav");
            std::cout << "  after a save past it: s four's move " << (farMove ? "offered" : "gone") << ", grid question "
                      << gridQuestionOf("s four.wav") << "\n";
            require(farMove != nullptr, "s four's far move is asked again after a save went past it");
            require(!farMove->included, "and is unticked, as before");
            require(!gridQuestionOf("s four.wav"), "its grid is no question of its own");
        }
        std::cout << "export_sync_seabass_analysis_test copied OK\n";
        std::fflush(nullptr);
        std::_Exit(0);
    }
    const std::string intro = controller.introText().toStdString();
    std::cout << "  intro: \"" << intro << "\"\n";
    require(intro.find("27 tracks Seabass analysed have had their analysis replaced by a rekordbox Export since.")
                != std::string::npos,
            "the page counts the tracks whose analysis the export replaced");
    require(intro.find("the rows and conflicts below ask what to do") != std::string::npos, "and says what to do about it");
    const std::set<std::string> asked{"s three.wav", "s five.wav",   "s six.wav",      "s seven.wav",   "s eight.wav",
                                      "s eleven.wav", "s sixteen.wav", "s seventeen.wav",
                                      "s nineteen.wav", "s twenty.wav", "s twenty two.wav",
                                      "s twelve.wav", "s cue row far.wav", "s cue row near.wav", "s later cue.wav"};
    const std::set<std::string> moving{"s one.wav", "s four.wav", "s ten.wav", "s fifteen.wav", "s eighteen.wav",
                                       "s twenty one.wav", "m one.mp3"};
    for (const auto &name : names) {
        require(gridQuestionOf(name) == (asked.count(name) > 0),
                name + (asked.count(name) ? "'s grid is a question" : "'s grid is no question"));
        require((moveRowOf(name) != nullptr) == (moving.count(name) > 0),
                name + (moving.count(name) ? "'s cues are offered a move" : "'s cues are offered no move"));
    }
    std::cout << "  asked: " << whyAsked("s three.wav") << "\n  asked: " << whyAsked("s five.wav") << "\n";
    require(whyAsked("s three.wav").find("differ too much to tell which beat a cue point was on") != std::string::npos,
            "s three's question says the grids cannot be matched");
    require(whyAsked("s twelve.wav").find("differ too much") != std::string::npos, "and so does s twelve's");
    require(whyAsked("s sixteen.wav").find("locked on Engine") != std::string::npos, "s sixteen's question names the lock");
    require(whyAsked("s nineteen.wav").find("at the same place as Engine now") != std::string::npos,
            "s nineteen's question says rekordbox has the cue where Engine has it: " + whyAsked("s nineteen.wav"));
    for (const std::string name : {"s twenty.wav", "s twenty two.wav"}) {
        require(whyAsked(name).find("at another place") != std::string::npos, name + "'s says rekordbox has it elsewhere");
    }
    for (const std::string name : {"s nineteen.wav", "s twenty.wav", "s twenty two.wav", "s eighteen.wav"}) {
        require(rowIndex(QStringLiteral("cues"), name) < 0 && conflictIndex("cue", name) < 0, name + " has no cue row");
    }
    require(whyAsked("s later cue.wav").find("This sync also changes this track's cue points") != std::string::npos,
            "s later cue's question names the cue points the sync brings: " + whyAsked("s later cue.wav"));
    for (const std::string &name : asked) {
        require(whyAsked(name).find("Seabass analysed this track") != std::string::npos
                    && whyAsked(name).find(name == "s later cue.wav"
                                               ? "cannot tell whether they would all be on the beat"
                                               : "Engine's cue points stay where they are and may be off the beat")
                           != std::string::npos
                    && whyAsked(name).find("--") == std::string::npos && whyAsked(name).find("\u2014") == std::string::npos,
                name + "'s question says what rekordbox's grid would do to the cues");
    }
    const Row *four = moveRowOf("s four.wav");
    for (const auto &name : moving) {
        const Row *row = moveRowOf(name);
        const QString ms = name == "s four.wav" ? QStringLiteral("30") : QStringLiteral("6");
        require(row->detail == QStringLiteral("with rekordbox's beat grid, 1 cue point moves, by %1 ms").arg(ms)
                    + (name == "s fifteen.wav" ? QStringLiteral("; 1 stays where it is") : QString()),
                name + ": " + row->detail.toStdString());
        require(row->included == (name != "s four.wav"), name + "'s move is ticked under the threshold only");
    }
    require(four->header.reasonText.find("unticked, neither is written") != std::string::npos, "the row says what unticking does");
    // One row that writes the track is enough for the move.
    {
        const int rating = rowIndex(QStringLiteral("rating"), "s ten.wav");
        const int comment = rowIndex(QStringLiteral("comment"), "s ten.wav");
        require(rating >= 0 && comment >= 0, "s ten has a rating and a comment");
        controller.setIncluded(comment, false);
        require(moveRowOf("s ten.wav")->included, "the comment unticked: the rating still brings the grid, and the move");
        controller.setIncluded(rating, false);
        require(!moveRowOf("s ten.wav")->included, "both unticked: nothing brings the grid, no move");
        controller.setIncluded(moveRowIndex("s ten.wav"), true);
        const auto &rows = controller.rows()->rows();
        require(rows[static_cast<std::size_t>(rating)].included || rows[static_cast<std::size_t>(comment)].included,
                "ticking the move brings a row that writes the track");
        controller.setIncluded(rating, true);
        controller.setIncluded(comment, false);
        require(moveRowOf("s ten.wav")->included, "and it is ticked again");
    }
    // The cue conflict answered Engine's, the cue row unticked, the rating
    // conflict answered rekordbox's: none of them moves the cues.
    require(conflictIndex("cue", "s five.wav") >= 0 && conflictIndex("rating", "s seven.wav") >= 0
                && rowIndex(QStringLiteral("cues"), "s six.wav") >= 0,
            "s five and s seven are in conflict, s six has a cue row");
    require(conflictIndex("cue", "s seventeen.wav") >= 0 && rowIndex(QStringLiteral("cues"), "s seventeen.wav") < 0,
            "s seventeen has a cue conflict and no cue row");
    controller.resolveConflict(conflictIndex("cue", "s five.wav"), false);
    controller.resolveConflict(conflictIndex("rating", "s seven.wav"), true);
    controller.setIncluded(rowIndex(QStringLiteral("cues"), "s six.wav"), false);
    for (const std::string name : {"s cue row far.wav", "s cue row near.wav", "s later cue.wav"}) {
        const int row = rowIndex(QStringLiteral("cues"), name);
        require(row >= 0 && controller.rows()->rows()[static_cast<std::size_t>(row)].included,
                name + " has a ticked cue row");
        controller.setIncluded(row, false);
    }

    // (b) and (c): the save, every other tick as the page set it.
    onlyOurRatings();
    // But s four's far move: the person ticks it and takes the tick away
    // again. That is no "no" either (#570): it stays offered.
    controller.setIncluded(moveRowIndex("s four.wav"), true);
    controller.setIncluded(moveRowIndex("s four.wav"), false);
    require(!moveRowOf("s four.wav")->included && moveRowOf("s four.wav")->touched, "s four's move unticked by the person");
    // What Undo must give back: each track's grid and cue on Engine. (Not
    // m.db byte for byte: every Engine save, Undo too, sets Engine's
    // rekordbox import counter to export.pdb's sequence, which the export
    // above moved, so the player does not offer to import rekordbox.)
    std::map<std::string, std::pair<std::string, double>> engineBefore;
    for (const auto &name : names) {
        engineBefore[name] = {engineGrid(name), hotCueOf(name)};
    }
    bool recordWritten = false;
    double cueWhenRecorded = 0.0;
    local::setCueOriginsAfterWriteHookForTesting([&](const std::string &file) {
        if (!recordWritten && pathFromUtf8(file) == local::cueOriginsFile(stick.root, keyOf("s one.wav"))) {
            recordWritten = true;
            cueWhenRecorded = hotCueOf("s one.wav");
        }
    });
    seabass::testing::stageLeavingOut(controller);
    require(controller.errorMessage().isEmpty(), "staged: " + controller.errorMessage().toStdString());
    const QVariantMap saved = saveNow();
    // The page reads the stick again after every save and undo: done before
    // Engine is changed behind its back, or the next analyze() joins that read.
    waitUntilIdle(controller);
    require(saved.value("error").toString().isEmpty(), "the sync is saved: " + saved.value("error").toString().toStdString());
    local::setCueOriginsAfterWriteHookForTesting({});
    std::cout << "  notes: " << saved.value("notes").toString().toStdString() << "\n";
    require(saved.value("notes").toString().contains(
                QStringLiteral("With the beat grid, 6 cue points of Engine's moved on 6 tracks.")),
            "the summary says how many cues moved");
    invalidate();
    require(recordWritten && std::abs(cueWhenRecorded - seabassBeat8["s one.wav"]) < 1.0,
            "the record was written while the cue was still on Seabass's beat");
    require(std::abs(hotCueOf("s one.wav") - rekordboxBeat8("s one.wav")) < 1.0, "s one's cue is on rekordbox's beat 8");
    require(engineGrid("s one.wav") != seabassEngineGrid["s one.wav"], "s one has rekordbox's grid on Engine");
    {
        const auto lines = originsOf("s one.wav");
        require(lines.size() == 1 && lines[0].library == "engine" && lines[0].movedBy == "export-sync"
                    && std::abs(lines[0].origin.positionMs - seabassBeat8["s one.wav"]) < 1.0,
                "s one's record says where its cue was first, moved by Sync after rekordbox Export");
    }
    for (const std::string name : {"s ten.wav", "s fifteen.wav", "s eighteen.wav", "s twenty one.wav", "m one.mp3"}) {
        require(std::abs(hotCueOf(name) - rekordboxBeat8(name)) < 1.0,
                name + "'s cue is on rekordbox's beat 8: " + std::to_string(hotCueOf(name)) + " and "
                    + std::to_string(rekordboxBeat8(name)));
        require(engineGrid(name) != seabassEngineGrid[name], name + " has rekordbox's grid on Engine");
    }
    for (const std::string name : {"s nine.wav", "s thirteen.wav", "s fourteen.wav", "m two.mp3"}) {
        require(engineGrid(name) != seabassEngineGrid[name], name + " has rekordbox's grid on Engine, no cue in its way");
    }
    require(std::abs(hotCueOf("s fourteen.wav") - seabassBeat8["s fourteen.wav"]) < 1.0, "s fourteen's cue has no reason to move");
    // The cue made on Engine is at one place in both libraries.
    require(std::abs(padOf(engineRow("s eleven.wav"), 3) - seabassBeat8["s eleven.wav"] - 4000.0) < 1.0
                && std::abs(padOf(pdbRow("s eleven.wav"), 3) - seabassBeat8["s eleven.wav"] - 4000.0) < 1.0,
            "s eleven's new cue is where the DJ set it, on Engine and in rekordbox: "
                + std::to_string(padOf(engineRow("s eleven.wav"), 3)) + " and " + std::to_string(padOf(pdbRow("s eleven.wav"), 3)));
    for (const std::string name :
         {"s two.wav", "s three.wav", "s four.wav", "s five.wav", "s six.wav", "s seven.wav", "s eight.wav",
          "s eleven.wav", "s sixteen.wav", "s seventeen.wav", "s nineteen.wav",
          "s twenty.wav", "s twenty two.wav", "s twelve.wav", "s cue row far.wav", "s cue row near.wav",
          "s later cue.wav"}) {
        require(engineGrid(name) == seabassEngineGrid[name], name + " keeps Seabass's grid on Engine");
        require(std::abs(hotCueOf(name) - seabassBeat8[name]) < 1.0, name + "'s cue stays, on that grid's beat");
        require(originsOf(name).empty(), name + " has no record");
    }
    // Engine had no cue to ask about: the cue row lands, and the save looks at
    // what it brought before the grid.
    require(std::abs(padOf(engineRow("s bare cue.wav"), 2) - seabassBeat8["s bare cue.wav"] - 2000.0) < 1.0,
            "s bare cue has rekordbox's cue on Engine");
    require(engineGrid("s bare cue.wav") == seabassEngineGrid["s bare cue.wav"], "s bare cue keeps Seabass's grid");
    require(logText().find("its cue points would be off the beat with rekordbox's beat grid, so rekordbox's analysis "
                           "was not written")
                != std::string::npos,
            "the log says why");
    {
        const auto record = testing::readBaseline(stick);
        require(record && record->declined.count(domain::cueGridMoveItemKey(keyOf("s four.wav"))) == 0,
                "s four's move the person unticked is not recorded as declined");
    }

    // The move the person unticked is offered the next time.
    waitUntilIdle(controller);
    const std::string pdbAsSaved = [&] {
        std::ifstream in(pdbFile, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }();
    const auto pdbTimeAsSaved = fs::last_write_time(pdbFile);
    for (const std::string name : {"s four.wav", "s one.wav"}) {
        infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
        require(rows.setTrackRating(static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId)), 3), "another rating");
        require(rows.commit(), "export.pdb takes it");
    }
    analyze();
    require(!gridQuestionOf("s four.wav") && moveRowOf("s four.wav") != nullptr
                && !moveRowOf("s four.wav")->included,
            "s four's move is offered again, unticked, after the person unticked it");
    require(!gridQuestionOf("s one.wav") && moveRowOf("s one.wav") == nullptr, "s one is settled");

    // (f) Undo Last Save: m.db and the record as before. It refuses over
    // the ratings written since the save (#413), so those go first.
    {
        std::ofstream out(pdbFile, std::ios::binary | std::ios::trunc);
        out << pdbAsSaved;
        require(static_cast<bool>(out.flush()), "export.pdb as the save left it");
    }
    fs::last_write_time(pdbFile, pdbTimeAsSaved);
    undoNow();
    require(finished.first().first().toMap().value("error").toString().isEmpty(), "the undo goes through");
    waitUntilIdle(controller);
    invalidate();
    for (const auto &name : names) {
        require(engineGrid(name) == engineBefore[name].first
                    && std::abs(hotCueOf(name) - engineBefore[name].second) < 0.5,
                name + "'s grid and cue on Engine as before the sync");
    }
    require(!fs::exists(local::cueOriginsFile(stick.root, keyOf("s one.wav"))), "the record made by the sync is gone");
    require(std::abs(hotCueOf("s one.wav") - seabassBeat8["s one.wav"]) < 1.0, "s one's cue back on Seabass's beat");

    // (e) Engine's cue moved after the page read it: the track is left
    // alone, its cue and grid as they are.
    analyze();
    require(moveRowOf("s one.wav") && moveRowOf("s one.wav")->included, "s one's move offered again, ticked");
    onlyOurRatings();
    seabass::testing::stageLeavingOut(controller);
    require(controller.errorMessage().isEmpty(), "staged again");
    {
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = seabassBeat8["s one.wav"] + 40.0;
        cue.color = "#00FF00";
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8())
            .writeHotCues(engineRow("s one.wav").sourceId, {cue});
        // And s eighteen's in rekordbox, where the move would have put
        // Engine's.
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer))
            .writeHotCues(pdbRow("s eighteen.wav").sourceId, {hot(1, seabassBeat8["s eighteen.wav"] + 40.0)});
    }
    require(saveNow().value("error").toString().isEmpty(), "the sync is saved");
    waitUntilIdle(controller);
    invalidate();
    require(logText().find("its cue points on Engine changed since they were checked, so its cue points were not "
                           "moved and rekordbox's analysis was not written")
                != std::string::npos,
            "the log says why s one was left alone");
    require(std::abs(hotCueOf("s one.wav") - seabassBeat8["s one.wav"] - 40.0) < 1.0, "s one's cue as the DJ moved it");
    require(engineGrid("s one.wav") == seabassEngineGrid["s one.wav"], "s one keeps Seabass's grid on Engine");
    require(originsOf("s one.wav").empty(), "s one has no record");
    require(logText().find("its cue points in rekordbox changed since they were checked, so its cue points were not "
                           "moved and rekordbox's analysis was not written")
                != std::string::npos,
            "the log says why s eighteen was left alone");
    require(std::abs(hotCueOf("s eighteen.wav") - seabassBeat8["s eighteen.wav"]) < 1.0, "s eighteen's cue on Engine stays");
    require(engineGrid("s eighteen.wav") == seabassEngineGrid["s eighteen.wav"], "s eighteen keeps Seabass's grid on Engine");
    require(originsOf("s eighteen.wav").empty(), "s eighteen has no record");
    undoNow();
    waitUntilIdle(controller);
    invalidate();
    {
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = seabassBeat8["s one.wav"];
        cue.color = "#00FF00";
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8())
            .writeHotCues(engineRow("s one.wav").sourceId, {cue});
        infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(stick.pioneer))
            .writeHotCues(pdbRow("s eighteen.wav").sourceId, {hot(1, seabassBeat8["s eighteen.wav"] + 6.0)});
    }

    // A record that cannot be written (a folder in its place): no cue
    // moves without it, and the grid stays with the cues.
    analyze();
    require(moveRowOf("s one.wav") && moveRowOf("s one.wav")->included, "s one's move offered once more");
    onlyOurRatings();
    seabass::testing::stageLeavingOut(controller);
    const fs::path recordFile = local::cueOriginsFile(stick.root, keyOf("s one.wav"));
    fs::create_directories(recordFile);
    require(saveNow().value("error").toString().isEmpty(), "the sync is saved");
    waitUntilIdle(controller);
    fs::remove_all(recordFile);
    invalidate();
    require(logText().find("where its cue points were first could not be recorded") != std::string::npos,
            "the log says the record could not be written");
    require(std::abs(hotCueOf("s one.wav") - seabassBeat8["s one.wav"]) < 1.0, "s one's cue stays");
    require(engineGrid("s one.wav") == seabassEngineGrid["s one.wav"], "s one keeps Seabass's grid on Engine");
    undoNow();
    waitUntilIdle(controller);

    // An Engine grid that is not exactly the one Seabass recorded (moved
    // 2 ms on the player, say) is the DJ's: s two's and s four's are asked
    // about again, and s four is neither counted nor offered a move.
    for (const std::string name : {"s two.wav", "s four.wav"}) {
        const std::string id = engineRow(name).sourceId;
        std::vector<domain::Beat> nudged = infrastructure::engine::readTrackAnalysis(stick.engineUtf8(), id).beats;
        for (domain::Beat &beat : nudged) {
            beat.timeMs += 2.0;
        }
        application::BeatGridWriteOptions write;
        write.overwriteEngineEdits = true;
        const auto written = infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8())
                                 .writeBeatGrid(id, nudged, write);
        require(written.outcome == application::BeatGridWriteResult::Outcome::Written, name + "'s grid moved on Engine");
        require(engineGrid(name) != seabassEngineGrid[name], name + "'s Engine grid is no longer Seabass's");
    }
    analyze();
    require(gridQuestionOf("s two.wav") && gridQuestionOf("s four.wav"),
            "a grid moved on Engine is a question, analysis file Seabass's or not");
    require(!gridQuestionOf("s one.wav"), "Seabass's own grid still is not");
    require(controller.introText().toStdString().find(
                "26 tracks Seabass analysed have had their analysis replaced by a rekordbox Export since.")
                != std::string::npos,
            "s four is not counted with its Engine grid moved");
    require(moveRowOf("s four.wav") == nullptr && moveRowOf("s one.wav") != nullptr,
            "no move offered over a grid moved on Engine");

    // Copying beat grids switched off: nothing counted, offered or asked.
    SyncAnalysisPolicy::set(false, true);
    analyze();
    require(controller.introText().toStdString().find("Seabass analysed") == std::string::npos && !moveRowOf("s one.wav")
                && !gridQuestionOf("s one.wav"),
            "nothing of beat grids with copying them off");
    SyncAnalysisPolicy::set(true, false);

    // A kept record that cannot be read may be the one that says the
    // analysis file's grid is an older one of Seabass's: asked, not written.
    {
        const fs::path damaged = infrastructure::paths::stickKeptRekordboxAnalysisDir(stick.root) / "aa.seabass.tsv";
        fs::create_directories(damaged.parent_path());
        std::ofstream(damaged, std::ios::binary) << "not a record";
        analyze();
        require(gridQuestionOf("s one.wav") && gridQuestionOf("s nine.wav") && !moveRowOf("s one.wav"),
                "with a kept record damaged, the grid is a question");
        // Not answered, it is not written either.
        onlyOurRatings();
        seabass::testing::stageLeavingOut(controller);
        require(saveNow().value("error").toString().isEmpty(), "the sync is saved");
        waitUntilIdle(controller);
        invalidate();
        require(engineGrid("s one.wav") == seabassEngineGrid["s one.wav"]
                    && engineGrid("s nine.wav") == seabassEngineGrid["s nine.wav"],
                "with a kept record damaged, no grid is written unasked");
        undoNow();
        waitUntilIdle(controller);
        fs::remove(damaged);
    }

    // Half a record of the track, Engine's grid alone: it cannot say that the
    // analysis file's is another's.
    {
        std::string error;
        const auto whole = local::readAnalysisLedger(stick.root, &error);
        auto half = whole;
        half.at(keyOf("s one.wav")).rekordboxGrid.clear();
        require(local::writeAnalysisLedger(stick.root, half, [](const std::string &) {}, &error), "half a record: " + error);
        analyze();
        require(gridQuestionOf("s one.wav") && !moveRowOf("s one.wav"), "with half a record, the grid is a question");
        require(whyAsked("s one.wav").find("is incomplete") != std::string::npos, "and says that the record is incomplete");
        require(local::writeAnalysisLedger(stick.root, whole, [](const std::string &) {}, &error), "the whole again: " + error);
    }

    // rekordbox's cues are in a file that is gone: where they are cannot be
    // told, so nothing is offered to move.
    {
        const fs::path dat = datOf("s one.wav");
        fs::path ext = dat;
        ext.replace_extension(".EXT");
        fs::path aside = dat;
        aside.replace_extension(".kept");
        require(fs::exists(ext), "s one has a second analysis file");
        fs::rename(ext, aside);
        analyze();
        require(gridQuestionOf("s one.wav") && !moveRowOf("s one.wav"), "without rekordbox's cues, the grid is a question");
        require(whyAsked("s one.wav").find("could not read rekordbox's cue points whole") != std::string::npos,
                "and says why: " + whyAsked("s one.wav"));
        fs::rename(aside, ext);
    }

    // The rider without a permission writes no grid over another, whatever a
    // ledger says of it.
    {
        const domain::Track row = engineRow("s one.wav");
        SyncAnalysisChange::Track track;
        track.rekordbox = pdbRow("s one.wav");
        track.engineTrackId = row.sourceId;
        track.engineFilePath = row.filePath;
        const auto staging = SyncAnalysisStaging::fromPreferences(pioneer);
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engine);
        const SaveLoopResult result = runSaveLoop({std::make_shared<SyncAnalysisChange>(
                                                      QStringLiteral("sync"), pioneer, engine, staging.stickRoot, track,
                                                      staging.options, staging.probe, 1, true)},
                                                  ctx);
        require(result.error.isEmpty() && engineGrid("s one.wav") == seabassEngineGrid["s one.wav"],
                "a rider nobody gave a permission leaves the grid");
    }

    // A row the player has not finished: rekordbox's waveform goes in only
    // with its grid, and the question says that the cues stay.
    {
        const std::string id = engineRow("s one.wav").sourceId;
        SyncAnalysisPolicy::set(true, true);
        sqlExec(pathFromUtf8(stick.db), "UPDATE Track SET isAnalyzed = 0 WHERE id = " + id);
        analyze();
        const int at = conflictIndex("analysis:waveform:", "s one.wav");
        require(at >= 0, "the player's waveform is a question");
        const std::string why = controller.rows()->rows()[static_cast<std::size_t>(at)].header.reasonText;
        require(why.find("beat grid, tempo and key too") != std::string::npos
                    && why.find("Engine's cue points stay where they are and may be off the beat") != std::string::npos,
                "it says what comes with the waveform, and that the cues stay: " + why);
        sqlExec(pathFromUtf8(stick.db), "UPDATE Track SET isAnalyzed = 1 WHERE id = " + id);
        SyncAnalysisPolicy::set(true, false);
    }

    // Sync Cue Points' own rider writes what that page offered: the
    // analysis file's grid, Seabass's rounded, over the one on Engine.
    {
        const domain::Track rekordbox = pdbRow("s nine.wav");
        const domain::Track row = engineRow("s nine.wav");
        SyncAnalysisChange::Track track;
        track.rekordbox = rekordbox;
        track.engineTrackId = row.sourceId;
        track.engineFilePath = row.filePath;
        track.gridPermission = SyncAnalysisChange::Track::GridPermission::Chosen;
        AnlzFile dat = AnlzFile::readRaw(pathToUtf8(datOf("s nine.wav")));
        shiftGrid(dat, -6);  // Seabass's again, as before the export
        dat.writeRaw(pathToUtf8(datOf("s nine.wav")));
        const auto staging = SyncAnalysisStaging::fromPreferences(pioneer);
        const std::string before = engineGrid("s nine.wav");
        require(before == seabassEngineGrid["s nine.wav"], "s nine has Seabass's grid on Engine");
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, engine);
        const SaveLoopResult result = runSaveLoop({std::make_shared<SyncAnalysisChange>(
                                                      QStringLiteral("sync"), pioneer, engine, staging.stickRoot, track,
                                                      staging.options, staging.probe, 1, true)},
                                                  ctx);
        std::cout << "  sync cue points: " << result.notes.join(QStringLiteral(" ")).toStdString() << "\n";
        require(result.error.isEmpty() && result.appliedIds.size() == 1, "Sync Cue Points' rider lands");
    }

    // (a) An analysis ledger that cannot be read: nothing counted, nothing
    // offered.
    std::string ledgerBytes;
    {
        const fs::path ledger = stick.root / "Seabass" / "analysis.tsv.gz";
        require(fs::exists(ledger), "the stick has an analysis ledger");
        ledgerBytes = bytesOf(ledger);
        std::ofstream(ledger, std::ios::binary | std::ios::trunc) << "not a ledger";
    }
    analyze();
    require(controller.introText().toStdString().find("Seabass analysed") == std::string::npos,
            "nothing counted with the ledger unreadable");
    require(moveRowIndex("s one.wav") < 0 && moveRowIndex("s four.wav") < 0, "nothing offered with the ledger unreadable");
    require(gridQuestionOf("s one.wav") && whyAsked("s one.wav").find("could not read its own record") != std::string::npos,
            "s one's grid is a question with the ledger unreadable, and says why");

    std::ofstream(stick.root / "Seabass" / "analysis.tsv.gz", std::ios::binary | std::ios::trunc) << ledgerBytes;

    // #430: beat data that is there and cannot be read is not "no grid", in
    // a row the player has not finished either. First broken after the page
    // read it with no grid and staged its completion, then before the page
    // was read: left as it is both times.
    {
        SyncAnalysisPolicy::set(true, true);
        const std::string id = engineRow("s two.wav").sourceId;
        const auto rate = [&](int stars) {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            require(rows.setTrackRating(static_cast<std::uint32_t>(std::stoul(pdbRow("s two.wav").sourceId)), stars)
                        && rows.commit(),
                    "a rating for s two");
            invalidate();
        };
        const auto syncRating = [&](bool breakAfterStaging) {
            const auto unfinishRow = [&](const std::string &beatData) {
                sqlExec(pathFromUtf8(stick.db),
                        "UPDATE PerformanceData SET beatData = " + beatData
                            + ", overviewWaveFormData = NULL, trackData = NULL WHERE trackId = " + id);
                sqlExec(pathFromUtf8(stick.db), "UPDATE Track SET isAnalyzed = 0 WHERE id = " + id);
            };
            const std::string unreadable = "x'0000100001020304'";
            unfinishRow(breakAfterStaging ? "NULL" : unreadable);
            analyze();
            const bool said = controller.introText().contains(
                QStringLiteral("The beat grid and waveform of \"s two\" could not be compared"));
            require(said != breakAfterStaging, "the page says it when it could not compare: "
                                                   + controller.introText().toStdString());
            onlyOurRatings();
            controller.resolveAllConflicts(false);
            seabass::testing::stageLeavingOut(controller);
            require(controller.errorMessage().isEmpty(), "staged: " + controller.errorMessage().toStdString());
            if (breakAfterStaging) {
                unfinishRow(unreadable);
            }
            require(saveNow().value("error").toString().isEmpty(), "the sync is saved");
            waitUntilIdle(controller);
            invalidate();
            require(engineGrid("s two.wav").empty(), "the beat data that cannot be read is still there");
        };
        rate(2);
        syncRating(true);
        rate(1);
        syncRating(false);
        SyncAnalysisPolicy::set(true, false);
    }

    std::cout << "export_sync_seabass_analysis_test OK\n";
    std::fflush(nullptr);
    std::_Exit(0);
}
