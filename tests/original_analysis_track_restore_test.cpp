// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The kept original read back for the zoomed waveform's "Original" side
// (gui/original_analysis_view.hpp), on a copy of the anonymised fixture
// stick with the real edit session, no real audio (synthetic WAVs) and no
// real stick. Set up as original_analysis_restore_test sets up its tracks:
// imported by Seabass, then made to stand for tracks rekordbox (and the
// player) analysed.
//
// "t one" and "t four" (playlist "Kept") have rekordbox's and the
// player's analysis kept by Analyse again, and t one a hot cue on a beat
// of rekordbox's grid that Analyse again moved; "t two" (playlist
// "Alone") rekordbox's alone by Analyse again, the player's kept beside it
// being Beat Grids & Waveforms' (its record says so); "t three" (in
// "Kept") is Seabass's alone, nothing kept; "t five" (playlist "Two
// files") has OneLibrary's row naming an analysis file of its own (B,
// beside DeviceLibrary's A, its grid 7 ms from A's), so two sets are kept,
// written back in the other order.
//
// 1. The kept original read back gives the waveform columns and the grid
//    the library's own readers gave before Analyse again replaced them:
//    rekordbox's from the kept .DAT/.EXT/.2EX, Engine's from the kept
//    beatData/trackData; nothing for a track with nothing kept.
// 1b. Engine's original is not shown for an entry kept for another file,
//    library or row (the writer's identity checks), saying why; one
//    Restore Engine's Analysis would leave (changed on the player since,
//    or analysed again) is shown with that note, which is that restore's
//    own preview's reason; where that cannot be read, nothing is claimed;
//    one no rekordbox record names is noted as not put back by the
//    track's restore.
// 1c. OriginalAnalysisView reads it off the GUI thread, hands over the
//    columns and lays the grid out moved by the shift asked for; released,
//    nothing.
// 1d. The library's grid is called Seabass's by the restore's own rule
//    (the record, else the analysis ledger or any record).
// 1e. Engine's grid from kept columns without trackData takes beatData's
//    rate; a beat number beyond an int gives no grid.
// 1f. Two sets kept: the view shows the set of the file the shown row
//    names, whichever order they are kept in.

#include <QCoreApplication>
#include <QSignalSpy>

#include <djinterop/engine/v3/beat_data_blob.hpp>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <vector>

#include "application/path_key.hpp"
#include "gui/beat_grid_display.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/original_analysis_view.hpp"
#include "gui/track_import_controller.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"

#include "engine_change_fixture.hpp"

// After sqlcipher_dyn.hpp, whose names its macros would shadow.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
namespace local = infrastructure::local;
using infrastructure::rekordbox::AnlzFile;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        std::exit(1);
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

template <typename Object, typename Signal>
bool waitFor(Object *object, Signal signal, const std::function<bool()> &done)
{
    QSignalSpy spy(object, signal);
    for (int i = 0; i < 24 && !done(); ++i) {
        spy.wait(5000);
    }
    return done();
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// One byte of every waveform section's body changed, as rekordbox's own
// analysis differs from Seabass's.
void touchWaveforms(AnlzFile &file)
{
    const auto fourcc = [](const char *text) {
        return (std::uint32_t(std::uint8_t(text[0])) << 24) | (std::uint32_t(std::uint8_t(text[1])) << 16)
               | (std::uint32_t(std::uint8_t(text[2])) << 8) | std::uint32_t(std::uint8_t(text[3]));
    };
    for (auto &section : file.sections) {
        if (infrastructure::rekordbox::isReplacedAnalysisSection(section.fourcc) && section.fourcc != fourcc("PQTZ")
            && section.fourcc != fourcc("PQT2") && section.rawBytes.size() > 40) {
            section.rawBytes[section.rawBytes.size() - 1] ^= 0x5a;
        }
    }
}

// Every beat of the PQTZ `shiftMs` later.
void shiftGrid(AnlzFile &dat, int shiftMs)
{
    const auto readBE = [](const std::string &bytes, std::size_t at) {
        return (std::uint32_t(std::uint8_t(bytes[at])) << 24) | (std::uint32_t(std::uint8_t(bytes[at + 1])) << 16)
               | (std::uint32_t(std::uint8_t(bytes[at + 2])) << 8) | std::uint32_t(std::uint8_t(bytes[at + 3]));
    };
    const auto writeBE = [](std::string &bytes, std::size_t at, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            bytes[at + static_cast<std::size_t>(i)] = static_cast<char>((v >> (24 - 8 * i)) & 0xff);
        }
    };
    for (auto &section : dat.sections) {
        if (section.fourcc == 0x5051545a) {  // PQTZ
            const std::uint32_t lenHeader = readBE(section.rawBytes, 4);
            const std::uint32_t count = readBE(section.rawBytes, 20);
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::size_t at = lenHeader + i * 8 + 4;
                writeBE(section.rawBytes, at, readBE(section.rawBytes, at) + static_cast<std::uint32_t>(shiftMs));
            }
        }
    }
}

// exportLibrary.db opened as the cue writer opens it, for a test to point
// a row at another analysis file (the stick is a scratch copy).
struct OneLibrarySql
{
    infrastructure::onelibrary::SqlCipherLibrary lib;
    infrastructure::onelibrary::SqlCipherDb db;
    explicit OneLibrarySql(const fs::path &pioneer)
        : db(lib, infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)), false)
    {
        db.exec("PRAGMA key = '" + infrastructure::onelibrary::deriveOneLibraryKey() + "';");
    }
};

double hotCueOf(const domain::Track &track)
{
    for (const auto &cue : track.cues) {
        if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 1 && !cue.isLoop) {
            return cue.positionMs;
        }
    }
    return -1.0;
}

bool sameBeats(const std::vector<domain::Beat> &a, const std::vector<domain::Beat> &b, double upToMs)
{
    std::size_t compared = 0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
        if (a[i].timeMs > upToMs || b[i].timeMs > upToMs) {
            break;
        }
        if (std::abs(a[i].timeMs - b[i].timeMs) > 1e-6 || a[i].beatInBar != b[i].beatInBar) {
            std::cerr << "  beat " << i << ": " << a[i].timeMs << " against " << b[i].timeMs << std::endl;
            return false;
        }
        ++compared;
    }
    return compared > 10;
}

bool sameColumns(const domain::DetailWaveform &a, const domain::DetailWaveform &b)
{
    if (a.columns.size() != b.columns.size() || a.columns.empty() || a.msPerColumn != b.msPerColumn || a.look != b.look) {
        return false;
    }
    for (std::size_t i = 0; i < a.columns.size(); ++i) {
        if (a.columns[i].low != b.columns[i].low || a.columns[i].mid != b.columns[i].mid
            || a.columns[i].high != b.columns[i].high) {
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: original_analysis_track_restore_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "original_analysis_track_restore_home");
    testing::sandboxSettings(testing::scratchRoot() / "original_analysis_track_restore_config");
    QCoreApplication app(argc, argv);
    const fs::path computer = testing::scratchRoot() / "original_analysis_track_restore_computer";
    fs::remove_all(computer);
    const testing::EngineChangeStick stick =
        testing::makeEngineChangeStick(fixture, "original_analysis_track_restore_stick");
    testing::levelImportCounter(stick);
    const QString pioneer = stick.pioneerPath();
    const QString engine = stick.enginePath();
    const fs::path onStick = stick.root / "Contents" / "UnknownArtist" / "UnknownAlbum";
    const std::string pdbFile = pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb");

    TrackImportController importer;
    importer.setExperimentalEnabled(true);
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(pioneer));
    require(session != nullptr, "the stick has an edit session");
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    const auto saveNow = [&]() {
        finished.clear();
        session->save();
        require(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }), "save ends");
        return session->lastSummary();
    };
    const auto analyseAgain = [&](const QString &playlist) {
        require(importer.analyseAgain(pioneer, engine, playlist), "Analyse again starts");
        require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }),
                "Analyse again ends");
        require(importer.errorMessage().isEmpty(), "Analyse again: " + importer.errorMessage().toStdString());
        return importer.lastReanalysis();
    };
    const auto keyOf = [](const std::string &name) {
        return application::normalizedPathKey("Contents/UnknownArtist/UnknownAlbum/" + name);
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
    const auto anlzOf = [&](const std::string &name, const char *extension) {
        const std::string dat = pdbRow(name).analysisFile;
        return stick.root / pathFromUtf8(dat.substr(1, dat.size() - 4) + extension);
    };
    const auto keptFile = [&](const std::string &name) { return local::keptRekordboxAnalysisFile(stick.root, keyOf(name)); };
    const auto keptEngineFile = [&](const std::string &name) {
        return local::keptEngineAnalysisFile(stick.root, keyOf(name));
    };
    const auto ledger = [&]() {
        std::string error;
        const auto read = local::readAnalysisLedger(stick.root, &error);
        require(error.empty(), "the analysis ledger reads: " + error);
        return read;
    };
    const auto gridLedger = [&]() {
        std::string error;
        const auto read = local::readBeatGridLedger(stick.root, &error);
        require(error.empty(), "the beat grid ledger reads: " + error);
        return read;
    };
    const auto datGrid = [&](const std::string &name) {
        return infrastructure::rekordbox::pqtzGridFingerprint(AnlzFile::readRaw(pathToUtf8(anlzOf(name, "DAT"))));
    };
    const auto engineGrid = [&](const std::string &name) {
        return infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8()).gridFingerprintOf(engineRow(name).sourceId);
    };
    const auto invalidate = [&]() { LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root)); };
    const auto fileOf = [&](const std::string &name) { return pathToQString(onStick / name); };
    const auto oneLibraryRow = [&](const std::string &name) {
        return rowOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), name);
    };
    // Each rekordbox library's tempo and key id of the track: export.pdb's,
    // then exportLibrary.db's (the stick is a scratch copy).
    const auto tempoAndKeys = [&](const std::string &name) {
        const auto id = static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId));
        const auto pdb = infrastructure::rekordbox::PdbRowWriter(pdbFile).trackTempoAndKeyId(id).value();
        std::vector<std::int64_t> out{pdb.tempo, pdb.keyId};
        for (const auto &row : infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                                   .tempoAndKeyIdsForPath(pathToUtf8(onStick / name))) {
            out.push_back(row.bpmx100.value_or(-1));
            out.push_back(row.keyId.value_or(-1));
        }
        return out;
    };
    const auto writeBytes = [](const fs::path &file, const std::string &bytes) {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << bytes;
    };
    const auto viewOf = [&](const std::string &name) {
        return readKeptOriginalView("rekordbox", pathToUtf8(stick.pioneer), pdbRow(name).sourceId,
                                    pathToUtf8(onStick / name));
    };

    // The import: three tracks into "Kept", one into "Alone".
    const std::map<std::string, int> lengths{
        {"t one.wav", 40}, {"t two.wav", 41}, {"t three.wav", 42}, {"t four.wav", 43}, {"t five.wav", 44}};
    for (const auto &[name, seconds] : lengths) {
        writeBeatWav(computer / name, seconds, 120.0);
    }
    require(importer.importFiles(pioneer, engine,
                                 QVariantList{pathToQString(computer / "t one.wav"), pathToQString(computer / "t three.wav"),
                                              pathToQString(computer / "t four.wav")},
                                 QStringLiteral("Kept"), true),
            "the import into Kept starts");
    require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }), "import ends");
    require(saveNow().value("error").toString().isEmpty(), "the import into Kept is saved");
    require(importer.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "t two.wav")},
                                 QStringLiteral("Alone"), true),
            "the import into Alone starts");
    require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }), "import ends");
    require(saveNow().value("error").toString().isEmpty(), "the import into Alone is saved");
    require(importer.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "t five.wav")},
                                 QStringLiteral("Two files"), true),
            "the import into Two files starts");
    require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }), "import ends");
    require(saveNow().value("error").toString().isEmpty(), "the import into Two files is saved");

    // t one, t two and t four made rekordbox's and the player's: their
    // audio 30 ms later at the same size, their waveforms and tempo
    // rekordbox's, Seabass's records of them taken out.
    for (const std::string name : {"t one.wav", "t two.wav", "t four.wav", "t five.wav"}) {
        writeBeatWav(onStick / name, lengths.at(name), 120.0, 0.28);
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            if (fs::exists(anlzOf(name, extension))) {
                AnlzFile file = AnlzFile::readRaw(pathToUtf8(anlzOf(name, extension)));
                touchWaveforms(file);
                file.writeRaw(pathToUtf8(anlzOf(name, extension)));
            }
        }
        infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
        rows.setTrackTempoAndKey(static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId)), 119.5, "");
        require(rows.commit(), "export.pdb takes rekordbox's tempo");
        infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
            .setTempoAndKeyForPath(pathToUtf8(onStick / name), 119.5, "");
        local::AnalysisLedger without = ledger();
        without.erase(keyOf(name));
        std::string error;
        require(local::writeAnalysisLedger(stick.root, without, [](const std::string &) {}, &error), error);
        local::BeatGridLedger lines = gridLedger();
        lines.erase(keyOf(name));
        require(local::writeBeatGridLedger(stick.root, lines, &error), error);
    }
    invalidate();

    // t one: a hot cue on beat 8 of rekordbox's grid, in every library.
    const auto rekordboxGrid = infrastructure::rekordbox::readTrackAnalysis(pathToUtf8(stick.pioneer),
                                                                            pdbRow("t one.wav").sourceId).beats;
    require(rekordboxGrid.size() > 20, "t one has rekordbox's grid");
    const double onBeat = std::round(rekordboxGrid[8].timeMs);
    require(session->stage(std::make_unique<AddCueChange>(QStringLiteral("rekordbox"), pioneer,
                                                          QString::fromStdString(pdbRow("t one.wav").sourceId), onBeat,
                                                          QStringLiteral("hot"), 1, QStringLiteral("#00FF00"),
                                                          QStringLiteral("drop"), false, 0.0, QStringLiteral("t one"))),
            "the rekordbox cue is staged");
    require(session->stage(std::make_unique<AddCueChange>(QStringLiteral("engine"), engine,
                                                          QString::fromStdString(engineRow("t one.wav").sourceId), onBeat,
                                                          QStringLiteral("hot"), 1, QStringLiteral("#00FF00"),
                                                          QStringLiteral("drop"), false, 0.0, QStringLiteral("t one"))),
            "the Engine cue is staged");
    require(saveNow().value("error").toString().isEmpty(), "the cues are saved");
    invalidate();
    require(std::abs(hotCueOf(pdbRow("t one.wav")) - onBeat) < 1.0 && std::abs(hotCueOf(engineRow("t one.wav")) - onBeat) < 1.0,
            "the cue is on rekordbox's beat");

    // t five: OneLibrary's row names B, a copy of A with its grid 7 ms later.
    const std::string fiveA = pdbRow("t five.wav").analysisFile;
    const std::string fiveB = "/PIONEER/USBANLZ/P0TW/00000002/ANLZ0000.DAT";
    {
        const fs::path to = stick.root / pathFromUtf8(fiveB.substr(1));
        fs::create_directories(to.parent_path());
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            if (fs::exists(anlzOf("t five.wav", extension))) {
                fs::copy_file(anlzOf("t five.wav", extension), to.parent_path() / ("ANLZ0000." + std::string(extension)),
                              fs::copy_options::overwrite_existing);
            }
        }
        AnlzFile dat = AnlzFile::readRaw(pathToUtf8(to));
        shiftGrid(dat, 7);
        dat.writeRaw(pathToUtf8(to));
        const std::int64_t content =
            infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                .tempoAndKeyIdsForPath(pathToUtf8(onStick / "t five.wav")).at(0).contentId;
        OneLibrarySql sql(stick.pioneer);
        sql.db.exec("UPDATE content SET analysisDataFilePath = '" + fiveB + "' WHERE content_id = " + std::to_string(content));
    }
    invalidate();
    require(oneLibraryRow("t five.wav").analysisFile == fiveB && fiveA != fiveB, "t five's two rows name two files");
    const auto gridOfFile = [&](const std::string &dat) {
        return infrastructure::rekordbox::pqtzGridFingerprint(AnlzFile::readRaw(pathToUtf8(stick.root / pathFromUtf8(dat.substr(1)))));
    };
    const std::string fiveAGrid = gridOfFile(fiveA);
    const std::string fiveBGrid = gridOfFile(fiveB);
    require(fiveAGrid != fiveBGrid, "A and B hold grids of their own");
    const std::vector<domain::Beat> fiveBeats =
        infrastructure::rekordbox::readTrackAnalysis(pathToUtf8(stick.pioneer), pdbRow("t five.wav").sourceId).beats;

    // What the library's own readers give now, before Analyse again.
    const std::string oneId = pdbRow("t one.wav").sourceId;
    const std::string oneEngineId = engineRow("t one.wav").sourceId;
    const domain::DetailWaveform liveDetail = infrastructure::rekordbox::readDetailWaveform(pathToUtf8(stick.pioneer), oneId);
    const std::vector<domain::Beat> liveBeats = infrastructure::rekordbox::readTrackAnalysis(pathToUtf8(stick.pioneer), oneId).beats;
    const std::vector<domain::Beat> liveEngineBeats = infrastructure::engine::readBeatGrid(stick.engineUtf8(), oneEngineId);
    require(!liveDetail.columns.empty() && liveBeats.size() > 20 && liveEngineBeats.size() > 20,
            "t one has rekordbox's waveform and both grids");
    const std::vector<std::int64_t> oneTempoKeys = tempoAndKeys("t one.wav");
    require(oneTempoKeys.size() == 4 && oneTempoKeys[0] == 11950 && oneTempoKeys[2] == 11950,
            "t one has rekordbox's tempo in both libraries");
    std::map<std::string, std::string> originalGrid;
    std::map<std::string, std::string> originalEngineGrid;
    for (const std::string name : {"t one.wav", "t two.wav", "t four.wav"}) {
        originalGrid[name] = datGrid(name);
        originalEngineGrid[name] = engineGrid(name);
    }

    // Analyse again, both playlists.
    require(analyseAgain(QStringLiteral("Kept")).value("analysed").toInt() == 3, "Kept analysed again");
    // t one's cue moves with the grid.
    importer.setMoveCuesForAll(true);
    require(analyseAgain(QStringLiteral("Alone")).value("analysed").toInt() == 1, "Alone analysed again");
    require(analyseAgain(QStringLiteral("Two files")).value("analysed").toInt() == 1, "Two files analysed again");
    require(saveNow().value("error").toString().isEmpty(), "Analyse again is saved");
    invalidate();
    require(fs::exists(keptFile("t one.wav")) && fs::exists(keptEngineFile("t one.wav")) && fs::exists(keptFile("t two.wav"))
                && fs::exists(keptEngineFile("t two.wav")) && !fs::exists(keptFile("t three.wav")),
            "t one and t two have both kept, t three nothing");
    // t two's player's analysis made one Beat Grids & Waveforms had kept
    // before Analyse again: its record says Analyse again kept none
    // ("-"), as it says for such a track. An Engine entry is there all the
    // same, so only the record tells the two apart.
    {
        local::StickKeptRekordboxAnalysisStore store(stick.root);
        auto record = store.findRecord(keyOf("t two.wav"));
        require(record.status == local::KeptRekordboxRecordLookup::Status::Found && !record.record.engineKept.empty(),
                "t two's record names the player's analysis");
        record.record.engineKept.clear();
        store.keepRecord(record.record);
    }
    require(datGrid("t one.wav") != originalGrid["t one.wav"] && engineGrid("t one.wav") != originalEngineGrid["t one.wav"],
            "Analyse again replaced t one's grids");
    invalidate();
    const double seabassCue = hotCueOf(pdbRow("t one.wav"));
    require(std::abs(seabassCue - onBeat) > 10.0, "Analyse again moved t one's cue with the grid");
    // t five's two sets written back in the other order: which set is the
    // shown row's is never a question of order.
    {
        local::StickKeptRekordboxAnalysisStore store(stick.root);
        auto kept = store.find(keyOf("t five.wav"));
        const auto record = store.findRecord(keyOf("t five.wav"));
        require(kept.status == local::KeptRekordboxAnalysisLookup::Status::Found && kept.entry.files.size() == 2
                    && kept.entry.files[0].datPath == fiveA && record.status == local::KeptRekordboxRecordLookup::Status::Found,
                "t five has both files kept, A first");
        std::reverse(kept.entry.files.begin(), kept.entry.files.end());
        store.keep(kept.entry, record.record);
    }

    // 1. The kept original read back.
    {
        const KeptOriginalView view =
            readKeptOriginalView("rekordbox", pathToUtf8(stick.pioneer), oneId, pathToUtf8(onStick / "t one.wav"));
        require(view.available && view.library == "rekordbox", "1: rekordbox's original of t one is there");
        require(sameColumns(view.detail, liveDetail), "1: the kept waveform is the one rekordbox's files gave");
        require(sameBeats(view.beats, liveBeats, 1e12) && view.beats.size() == liveBeats.size(),
                "1: the kept grid is the one rekordbox's files gave");
        const auto nowBeats = infrastructure::rekordbox::readTrackAnalysis(pathToUtf8(stick.pioneer), oneId).beats;
        require(!sameBeats(view.beats, nowBeats, 1e12), "1: and not the library's grid now");
        require(view.nowIsSeabass, "1: the record says the grid now is Seabass's");

        const KeptOriginalView engineView =
            readKeptOriginalView("engine", stick.engineUtf8(), oneEngineId, pathToUtf8(onStick / "t one.wav"));
        require(engineView.available && engineView.library == "engine", "1: Engine's original of t one is there");
        // Up to the track's end: the kept record has no Track.length, so
        // the last beat can differ (beatGridOfColumns()).
        require(sameBeats(engineView.beats, liveEngineBeats, 39000.0), "1: the kept grid is the one Engine's row gave");
        require(engineView.beatRateRecorded, "1: at the rate the row recorded");
        require(!engineView.nowIsSeabass, "1: Engine's now is not called Seabass's");
        require(!readKeptOriginalView("engine", stick.engineUtf8(), "999999", pathToUtf8(onStick / "t one.wav")).available,
                "1: not for another row");
        require(!readKeptOriginalView("rekordbox", pathToUtf8(stick.pioneer), pdbRow("t three.wav").sourceId,
                                      pathToUtf8(onStick / "t three.wav"))
                     .available,
                "1: nothing for a track with nothing kept");
        std::cout << "case 1 (the kept original reads back as the library's readers gave it) OK\n";
    }

    // 1b. Engine's original kept for a row of another file.
    {
        const fs::path file = keptEngineFile("t one.wav");
        const std::string before = bytesOf(file);
        local::StickKeptEngineAnalysisStore store(stick.root);
        auto found = store.find(keyOf("t one.wav"));
        require(found.status == application::KeptEngineAnalysisLookup::Status::Found, "1b: Engine's entry of t one");
        const auto engineView = [&]() {
            return readKeptOriginalView("engine", stick.engineUtf8(), oneEngineId, pathToUtf8(onStick / "t one.wav"));
        };
        const auto keptAs = [&](const std::function<void(application::KeptEngineAnalysis &)> &change) {
            auto entry = found.entry;
            change(entry);
            store.keep(entry);
        };
        keptAs([](auto &entry) { entry.trackFile = "Music/someone else.wav"; });
        KeptOriginalView stale = engineView();
        require(!stale.available && stale.why == "kept for a row of another file", "1b: not shown, saying why: " + stale.why);
        keptAs([](auto &entry) { entry.libraryUuid = "00000000-0000-0000-0000-000000000000"; });
        stale = engineView();
        require(!stale.available && stale.why == "kept from another Engine library", "1b: another library: " + stale.why);
        keptAs([](auto &entry) { entry.trackId += 1000; });
        stale = engineView();
        require(!stale.available && stale.why == "kept for another row of this file", "1b: another row: " + stale.why);
        // Seabass's own writes not known any more: the grid Analyse again
        // left (its analysis part is the original's) is then one changed on
        // the player, and Restore Engine's Analysis would leave it. Shown,
        // saying it cannot go back.
        keptAs([](auto &entry) {
            entry.seabassState.clear();
            entry.seabassAnalysis.clear();
            entry.seabassColumnStates.clear();
            entry.seabassColumnAnalyses.clear();
            entry.seabassFiles.clear();
        });
        stale = engineView();
        const std::string changedOnPlayer = "its beat grid, key or tempo was changed on the player since Seabass wrote it";
        require(stale.available && stale.note == "cannot go back: " + changedOnPlayer, "1b: shown with the note: " + stale.note);
        // The same rule as Restore Engine's Analysis itself, in the same
        // words: its preview leaves the row, saying the same.
        const auto preview = [&]() {
            infrastructure::engine::LibdjinteropEngineCueWriter writer(stick.engineUtf8());
            local::StickKeptEngineAnalysisStore keptStore(stick.root);
            writer.setKeptAnalysisStore(&keptStore);
            application::EngineAnalysisRestoreOptions options;
            options.previewOnly = true;
            return writer.restoreEngineAnalysis(oneEngineId, keyOf("t one.wav"), options);
        };
        auto previewed = preview();
        require(previewed.outcome == application::EngineAnalysisRestoreResult::Outcome::ChangedSince
                    && previewed.reason == changedOnPlayer,
                "1b: the restore's preview leaves it, saying the same: " + previewed.reason);
        // The player's own new analysis (the analysis part neither the
        // original's nor Seabass's): the other reason, in both.
        keptAs([](auto &entry) {
            entry.seabassState.clear();
            entry.seabassAnalysis.clear();
            entry.seabassColumnStates.clear();
            entry.seabassColumnAnalyses.clear();
            entry.seabassFiles.clear();
            entry.original.trackData = application::EngineSqlValue::null();
        });
        stale = engineView();
        const std::string analysedAgain = "the player analysed it again since Seabass wrote it";
        require(stale.available && stale.note == "cannot go back: " + analysedAgain, "1b: analysed again: " + stale.note);
        previewed = preview();
        require(previewed.outcome == application::EngineAnalysisRestoreResult::Outcome::ChangedSince
                    && previewed.reason == analysedAgain,
                "1b: and the preview says the same: " + previewed.reason);
        writeBytes(file, before);
        const KeptOriginalView again = engineView();
        require(again.available && again.note.empty(), "1b: shown again as it was, nothing noted: " + again.note);
        previewed = preview();
        require(previewed.outcome == application::EngineAnalysisRestoreResult::Outcome::Restored,
                "1b: and the restore's preview would put it back: " + previewed.reason);
        // Where whether it can go back cannot be read (here: a library
        // uuid that cannot name its overview folder), nothing is claimed.
        {
            const fs::path db = stick.engine / "Database2" / "m.db";
            const auto setUuid = [&](const std::string &uuid) {
                sqlite3 *handle = nullptr;
                require(sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK, "1b: m.db opens");
                const std::string sql = "UPDATE Information SET uuid = '" + uuid + "';";
                require(sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, "1b: uuid set");
                sqlite3_close(handle);
            };
            const std::string uuidBefore = found.entry.libraryUuid;
            setUuid("not a uuid!");
            keptAs([](auto &entry) { entry.libraryUuid = "not a uuid!"; });
            stale = engineView();
            require(stale.available && stale.note == "not known whether it can go back", "1b: not known: " + stale.note);
            setUuid(uuidBefore);
            writeBytes(file, before);
        }
        // t two's Engine original is not Analyse again's (its record names
        // none): the track's restore leaves it.
        const KeptOriginalView two = readKeptOriginalView("engine", stick.engineUtf8(), engineRow("t two.wav").sourceId,
                                                          pathToUtf8(onStick / "t two.wav"));
        require(two.available && two.note == "not put back by Restore original analysis", "1b: t two: " + two.note);
        std::cout << "case 1b (Engine's original kept for another file, library or row is not shown; one that cannot "
                     "go back says so) OK\n";
    }

    // 1c. OriginalAnalysisView, off the GUI thread.
    {
        OriginalAnalysisView view;
        QSignalSpy changed(&view, &OriginalAnalysisView::changed);
        view.request(QStringLiteral("rekordbox"), pioneer, QString::fromStdString(oneId), fileOf("t one.wav"));
        require(waitFor(&view, &OriginalAnalysisView::changed, [&] { return view.available(); }), "1c: read");
        require(view.library() == QLatin1String("rekordbox") && view.nowIsSeabass() && view.why().isEmpty(),
                "1c: rekordbox's, the library's grid Seabass's");
        require(view.detail().value("columns").toByteArray().size() == static_cast<qsizetype>(liveDetail.columns.size() * 3)
                    && view.detail().value("msPerColumn").toDouble() == liveDetail.msPerColumn,
                "1c: the columns, three bytes each");
        std::vector<domain::Beat> shifted = liveBeats;
        for (auto &beat : shifted) {
            beat.timeMs += 52.0;
        }
        const QVariantList ticks = view.beatTicksAt(40000.0, 4000.0, 52.0);
        require(!ticks.isEmpty() && ticks == beatTicksForDisplay(shifted, true, 40000.0, 4000.0),
                "1c: the original grid laid out, moved by the shift asked for");
        view.release();
        require(!view.available() && view.beatTicksAt(40000.0, 4000.0, 0.0).isEmpty(), "1c: released, nothing");
        std::cout << "case 1c (OriginalAnalysisView reads the original off the GUI thread) OK\n";
    }

    // 1d. The library's grid called Seabass's by the restore's rule: t
    //     four's record made to list none of Seabass's grids, the analysis
    //     ledger still knows its grid.
    {
        const fs::path recordFile = local::keptRekordboxRecordFile(stick.root, keyOf("t four.wav"));
        const std::string before = bytesOf(recordFile);
        local::StickKeptRekordboxAnalysisStore store(stick.root);
        auto record = store.findRecord(keyOf("t four.wav"));
        require(record.status == local::KeptRekordboxRecordLookup::Status::Found, "1d: t four's record");
        record.record.seabassGrids.clear();
        store.keepRecord(record.record);
        require(viewOf("t four.wav").nowIsSeabass, "1d: Seabass's, as the ledger knows its grid");
        writeBytes(recordFile, before);
        std::cout << "case 1d (the library's grid is Seabass's by the restore's own rule) OK\n";
    }

    // 1e. Engine's grid from the kept columns: with no trackData the rate
    //     beatData holds; a beat number beyond an int, none.
    {
        auto found = local::StickKeptEngineAnalysisStore(stick.root).find(keyOf("t one.wav"));
        require(found.status == application::KeptEngineAnalysisLookup::Status::Found, "1e: Engine's entry of t one");
        application::EngineAnalysisColumns columns = found.entry.original;
        const auto whole = infrastructure::engine::beatGridOfColumns(columns);
        columns.trackData = application::EngineSqlValue::null();
        const auto withoutRecord = infrastructure::engine::beatGridOfColumns(columns);
        require(withoutRecord.rateRecorded && sameBeats(withoutRecord.beats, whole.beats, 39000.0),
                "1e: beatData's own rate, the same grid");
        auto blob = djinterop::engine::v3::beat_data_blob::from_blob(
            std::vector<std::byte>(reinterpret_cast<const std::byte *>(columns.beatData.bytes.data()),
                                   reinterpret_cast<const std::byte *>(columns.beatData.bytes.data())
                                       + columns.beatData.bytes.size()));
        require(blob.adjusted_beat_grid.size() >= 2, "1e: markers");
        {
            const auto same = blob.to_blob();
            application::EngineAnalysisColumns again = columns;
            again.beatData = application::EngineSqlValue::ofBlob(
                std::string(reinterpret_cast<const char *>(same.data()), same.size()));
            const auto regrid = infrastructure::engine::beatGridOfColumns(again);
            require(sameBeats(regrid.beats, withoutRecord.beats, 39000.0), "1e: the blob encoded again gives the same grid");
        }
        // Past an int by exactly 2^32: wrapped, it would read as the beat it
        // was.
        blob.adjusted_beat_grid.back().beat_number += std::int64_t{1} << 32;
        const auto bytes = blob.to_blob();
        columns.beatData = application::EngineSqlValue::ofBlob(
            std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
        require(infrastructure::engine::beatGridOfColumns(columns).beats.empty(), "1e: a beat number beyond an int: none");
        std::cout << "case 1e (Engine's kept grid: beatData's rate, and no grid of a beat number beyond an int) OK\n";
    }

    // 1f. Two sets kept in the other order: the shown row's file's.
    {
        const KeptOriginalView view = viewOf("t five.wav");
        require(view.available && sameBeats(view.beats, fiveBeats, 1e12) && view.beats.size() == fiveBeats.size(),
                "1f: the grid of A, the file export.pdb's row names, though B is kept first");
        std::cout << "case 1f (the view shows the kept set of the shown row's file) OK\n";
    }

    return 0;
}
