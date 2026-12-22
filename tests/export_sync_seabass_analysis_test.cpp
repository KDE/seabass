// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
// SPDX-License-Identifier: GPL-3.0-or-later

// Sync after rekordbox Export over Seabass's own analysis (#236). Tracks
// imported with Seabass's analysis, a hot cue on Engine on a beat of
// Seabass's grid, a record of the stick, and then a rekordbox Export that
// replaces the analysis of three of them (the .DAT's grid moved) and
// changes every rating. The page counts the three and names the one whose
// grids differ too much; Engine's cues are offered a move with rekordbox's
// grid, ticked when it is under Analyse again's threshold. A ticked move
// lands the cue on rekordbox's beat with a Cue Origins line written first,
// an unticked one is remembered and leaves the cue; Undo Last Save puts
// m.db and the record back. Cues changed after the page read them, a
// record that cannot be written, and an analysis ledger that cannot be
// read each leave the cues where they are.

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
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "application/sync_analysis_policy.hpp"
#include "domain/engine_update_planning.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/rekordbox_export_sync_list_model.hpp"
#include "gui/track_import_controller.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"

#include "engine_change_fixture.hpp"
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

// Every beat of the PQTZ `shiftMs` later: rekordbox's analysis, as an
// export writes one, in place of Seabass's.
void shiftGrid(AnlzFile &dat, int shiftMs)
{
    for (auto &section : dat.sections) {
        if (section.fourcc == fourcc("PQTZ")) {
            const std::uint32_t lenHeader = readBE(section.rawBytes, 4);
            const std::uint32_t count = readBE(section.rawBytes, 20);
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::size_t at = lenHeader + i * 8 + 4;
                writeBE(section.rawBytes, at, readBE(section.rawBytes, at) + static_cast<std::uint32_t>(shiftMs));
            }
        }
    }
}

void waitUntilIdle(RekordboxExportSyncController &controller)
{
    QSignalSpy busy(&controller, &RekordboxExportSyncController::busyChanged);
    for (int i = 0; i < 3000 && controller.busy(); ++i) {
        busy.wait(100);
    }
    require(!controller.busy(), "the page is done");
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: export_sync_seabass_analysis_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "export_sync_seabass_home");
    testing::sandboxSettings(testing::scratchRoot() / "export_sync_seabass_config");
    QCoreApplication app(argc, argv);
    using application::SyncAnalysisPolicy;
    SyncAnalysisPolicy::reset();
    SyncAnalysisPolicy::set(true, false);
    SyncAnalysisPolicy::setExperimentalEnabled(true);

    const fs::path computer = testing::scratchRoot() / "export_sync_seabass_computer";
    fs::remove_all(computer);
    const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "export_sync_seabass_stick");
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
    const auto keyOf = [](const std::string &name) {
        return application::normalizedPathKey("Contents/UnknownArtist/export_sync_seabass_computer/" + name);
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
    const auto hotCueOf = [&](const std::string &name) {
        for (const auto &cue : engineRow(name).cues) {
            if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
                return cue.positionMs;
            }
        }
        return -1.0;
    };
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

    // The import: four tracks with Seabass's analysis.
    const std::vector<std::string> names{"s one.wav", "s two.wav", "s three.wav", "s four.wav"};
    QVariantList files;
    // Each its own length: one sound twice is one track to the import.
    int seconds = 40;
    for (const auto &name : names) {
        writeBeatWav(computer / name, seconds++, 120.0);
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
    // A hot cue on beat 8 of Seabass's grid on Engine.
    std::map<std::string, double> seabassBeat8;
    std::map<std::string, std::string> seabassEngineGrid;
    for (const auto &name : names) {
        const domain::Track row = engineRow(name);
        const auto beats = infrastructure::engine::readTrackAnalysis(stick.engineUtf8(), row.sourceId).beats;
        require(beats.size() > 20, name + " has Seabass's grid on Engine");
        seabassBeat8[name] = beats[8].timeMs;
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = beats[8].timeMs;
        cue.color = "#00FF00";
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8()).writeHotCues(row.sourceId, {cue});
        seabassEngineGrid[name] = engineGrid(name);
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
    controller.stageSelected();
    require(controller.errorMessage().isEmpty(), "the record is staged");
    require(saveNow().value("error").toString().isEmpty(), "the record is saved");
    require(testing::readBaseline(stick).has_value(), "the stick has a record");
    // The page reads the stick again after a save: done before the export,
    // or the next analyze() would be that read's.
    waitUntilIdle(controller);

    // The export: rekordbox's analysis over Seabass's on three tracks, and
    // a new rating on all four.
    const std::map<std::string, int> exportShiftMs{{"s one.wav", 6}, {"s three.wav", 200}, {"s four.wav", 30}};
    for (const auto &[name, shift] : exportShiftMs) {
        AnlzFile dat = AnlzFile::readRaw(pathToUtf8(datOf(name)));
        shiftGrid(dat, shift);
        dat.writeRaw(pathToUtf8(datOf(name)));
    }
    for (const auto &name : names) {
        infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
        require(rows.setTrackRating(static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId)), 4), "a rating");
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
        controller.setSectionIncluded(QStringLiteral("restoresToRekordbox"), false);
        controller.setSectionIncluded(QStringLiteral("tracksToAdd"), false);
        controller.setSectionIncluded(QStringLiteral("tracksToRemove"), false);
        controller.setSectionIncluded(QStringLiteral("playlists"), false);
        controller.setSectionIncluded(QStringLiteral("membership"), false);
    };

    // (a) The page counts the three, names the one whose grids differ too
    // much, and offers the move of the two others.
    analyze();
    // Seabass's own grid on Engine is no grid of the player's: no question
    // for any of the four. s two's analysis file still holds Seabass's
    // grid (rounded to whole ms there), so nothing of it is copied either;
    // the three replaced ones take rekordbox's without being asked.
    const auto gridQuestionOf = [&](const std::string &name) {
        for (const Row &row : controller.rows()->rows()) {
            if (row.header.key == domain::analysisItemKey(domain::AnalysisEdit::Part::Grid, keyOf(name))) {
                return true;
            }
        }
        return false;
    };
    for (const auto &name : names) {
        require(!gridQuestionOf(name), "no beat grid question for " + name);
    }
    const std::string intro = controller.introText().toStdString();
    std::cout << "  intro: \"" << intro << "\"\n";
    require(intro.find("3 tracks Seabass analysed have had their analysis replaced by a rekordbox Export since.")
                != std::string::npos,
            "the page counts the three tracks whose analysis the export replaced");
    require(intro.find("Seabass's beat grid and rekordbox's differ too much on \"s three\" to tell which beat a cue "
                       "point was on, so Engine's cue points stay where they are.")
                != std::string::npos,
            "the page names the track whose grids differ too much");
    require(moveRowOf("s two.wav") == nullptr && moveRowOf("s three.wav") == nullptr,
            "no move for a track still Seabass's, or one whose grids differ too much");
    const Row *one = moveRowOf("s one.wav");
    const Row *four = moveRowOf("s four.wav");
    require(one && four, "a move offered for s one and s four");
    std::cout << "  s one: \"" << one->detail.toStdString() << "\", ticked " << one->included << "\n";
    std::cout << "  s four: \"" << four->detail.toStdString() << "\", ticked " << four->included << "\n";
    require(one->detail == QStringLiteral("with rekordbox's beat grid, 1 cue point moves, by 6 ms") && one->included,
            "s one's move is under the threshold: ticked");
    require(four->detail == QStringLiteral("with rekordbox's beat grid, 1 cue point moves, by 30 ms") && !four->included,
            "s four's move is over the threshold: not ticked");

    // (b) and (c): s one's move ticked, s four's not.
    onlyOurRatings();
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
    controller.stageSelected();
    require(controller.errorMessage().isEmpty(), "staged: " + controller.errorMessage().toStdString());
    require(saveNow().value("error").toString().isEmpty(), "the sync is saved");
    local::setCueOriginsAfterWriteHookForTesting({});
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
    require(std::abs(hotCueOf("s four.wav") - seabassBeat8["s four.wav"]) < 1.0, "s four's cue stays");
    require(engineGrid("s four.wav") != seabassEngineGrid["s four.wav"], "s four has rekordbox's grid on Engine");
    require(originsOf("s four.wav").empty(), "s four has no record");
    require(engineGrid("s two.wav") == seabassEngineGrid["s two.wav"], "s two keeps Seabass's own grid on Engine");
    require(engineGrid("s three.wav") != seabassEngineGrid["s three.wav"]
                && std::abs(hotCueOf("s three.wav") - seabassBeat8["s three.wav"]) < 1.0,
            "s three has rekordbox's grid on Engine, its cue where it was");
    {
        const auto record = testing::readBaseline(stick);
        require(record && record->declined.count(domain::cueGridMoveItemKey(keyOf("s four.wav"))) == 1,
                "s four's move left unticked is remembered");
    }

    // (f) Undo Last Save: m.db and the record as before.
    undoNow();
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
    controller.stageSelected();
    require(controller.errorMessage().isEmpty(), "staged again");
    {
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = seabassBeat8["s one.wav"] + 40.0;
        cue.color = "#00FF00";
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8())
            .writeHotCues(engineRow("s one.wav").sourceId, {cue});
    }
    require(saveNow().value("error").toString().isEmpty(), "the sync is saved");
    invalidate();
    require(logText().find("its cue points on Engine changed since they were checked, so its cue points were not "
                           "moved and rekordbox's analysis was not written")
                != std::string::npos,
            "the log says why s one was left alone");
    require(std::abs(hotCueOf("s one.wav") - seabassBeat8["s one.wav"] - 40.0) < 1.0, "s one's cue as the DJ moved it");
    require(engineGrid("s one.wav") == seabassEngineGrid["s one.wav"], "s one keeps Seabass's grid on Engine");
    require(originsOf("s one.wav").empty(), "s one has no record");
    undoNow();
    invalidate();
    {
        domain::CuePoint cue;
        cue.kind = domain::CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = seabassBeat8["s one.wav"];
        cue.color = "#00FF00";
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8())
            .writeHotCues(engineRow("s one.wav").sourceId, {cue});
    }

    // A record that cannot be written (a folder in its place): no cue
    // moves without it, and the grid stays with the cues.
    analyze();
    require(moveRowOf("s one.wav") && moveRowOf("s one.wav")->included, "s one's move offered once more");
    onlyOurRatings();
    controller.stageSelected();
    const fs::path recordFile = local::cueOriginsFile(stick.root, keyOf("s one.wav"));
    fs::create_directories(recordFile);
    require(saveNow().value("error").toString().isEmpty(), "the sync is saved");
    fs::remove_all(recordFile);
    invalidate();
    require(logText().find("where its cue points were first could not be recorded") != std::string::npos,
            "the log says the record could not be written");
    require(std::abs(hotCueOf("s one.wav") - seabassBeat8["s one.wav"]) < 1.0, "s one's cue stays");
    require(engineGrid("s one.wav") == seabassEngineGrid["s one.wav"], "s one keeps Seabass's grid on Engine");
    undoNow();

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
            "a grid moved on Engine is a question again, analysis file Seabass's or not");
    require(!gridQuestionOf("s one.wav") && !gridQuestionOf("s three.wav"), "Seabass's own grids still are not");
    require(controller.introText().toStdString().find(
                "2 tracks Seabass analysed have had their analysis replaced by a rekordbox Export since.")
                != std::string::npos,
            "s four is not counted with its Engine grid moved");
    require(moveRowOf("s four.wav") == nullptr && moveRowOf("s one.wav") != nullptr,
            "no move offered over a grid moved on Engine");

    // (a) An analysis ledger that cannot be read: nothing counted, nothing
    // offered.
    {
        const fs::path ledger = stick.root / "Seabass" / "analysis.tsv.gz";
        require(fs::exists(ledger), "the stick has an analysis ledger");
        std::ofstream(ledger, std::ios::binary | std::ios::trunc) << "not a ledger";
    }
    analyze();
    require(controller.introText().toStdString().find("Seabass analysed") == std::string::npos,
            "nothing counted with the ledger unreadable");
    require(moveRowIndex("s one.wav") < 0 && moveRowIndex("s four.wav") < 0, "nothing offered with the ledger unreadable");

    std::cout << "export_sync_seabass_analysis_test OK\n";
    std::fflush(nullptr);
    std::_Exit(0);
}
