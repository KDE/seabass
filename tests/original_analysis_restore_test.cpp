// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Analyse again keeps the analysis rekordbox and the player made, and
// Restore original analysis puts it back (gui/edit/changes/
// restore_analysis_change.hpp, gui/original_analysis_controller.hpp), on a
// copy of the anonymised fixture stick with the real edit session, no
// real audio (synthetic WAVs) and no real stick.
//
// The tracks are imported by Seabass, so their analysis is Seabass's own.
// "k one" and "k three" are then made to stand for tracks rekordbox and
// the player analysed: their waveforms changed in their analysis files,
// their tempo changed in both rekordbox libraries, their analysis ledger
// entries and beat grid ledger lines taken out (as a stick rekordbox
// exported over would have them), and their audio replaced by the same
// music 30 ms later at the same size, so that Analyse again finds a grid
// 30 ms later than the one each library has. "k one" has no .2EX (Analyse
// again makes one) and a hot cue on a beat of rekordbox's grid in every
// library; "k three" no cue. "k two" stays Seabass's alone.
//
// 1. Analyse again keeps rekordbox's analysis files as they were and the
//    rows' tempo and key, and Engine's row; nothing for "k two".
// 2. Analysing again a second time keeps the kept original as it was.
// 3. The count of the playlist's tracks with an original kept, cached for
//    the menu until the next save.
// 4. Restore with the cue switch off (the review's default for a 30 ms
//    move): the analysis files are the originals but for the cue lists,
//    which are the current ones; .2EX taken away again; tempo and key in
//    export.pdb and exportLibrary.db and Engine's grid back; the ledger
//    entry and the beat grid line gone; the kept entries gone; the cue
//    where Analyse again left it. A second restore finds nothing.
// 5. Undo Last Save of the restore: everything as before it, kept entries
//    included.
// 6. Restore with the cue switch on: the cue back on rekordbox's beat in
//    all three libraries, "k one"'s files byte for byte its originals,
//    names included (#239); 6b: the names an older build lost.
// 7. Refused: the audio file of another size; the grid changed by a third
//    party. Nothing written, the kept entries stay.
// 8. A save that goes back with a restore in it, and one with Analyse
//    again in it: the kept store and the files as before. Undo Last Save
//    of Analyse again takes away what it kept.
// 9. Free Up Space lists the kept originals with their sizes, every group
//    unticked (those of a track gone too); a tick stages the removal in
//    the stick's session and Save removes them (#388), not on another
//    stick put in at the same place (#383); the restore is no longer
//    offered for those tracks.
// 10. A five-minute track: what is kept of it, for the size it takes.
// 12. A track whose export.pdb row spells its file "//Contents/..." (#152),
//     made rekordbox's as "k three" is: Analyse again gives that row the
//     new tempo, rewrites the analysis files the row names and keeps the
//     row's tempo; the restore puts the files and the row's tempo back.
// 13. Analyse again in a save where a change before it gave the file a
//     second export.pdb row (in a scratch copy of export.pdb, so the look
//     at the stick's rows does not see it): the track is left alone,
//     nothing written, saying why in the log and the save's summary,
//     rather than the new tempo going onto a row whose analysis files
//     nobody looked at.
// 15. Restore of a track whose Engine row keeps Seabass's grid: the entry
//     stays for Engine, what was said of its audio with it.
// 14. Analyse again of a track one of whose rows names, since it was
//     staged, an analysis file that was not the track's: nothing written,
//     and the save's summary says why.
// 14b. The same for two tracks of one playlist in one save: the plural
//      form of the note.
//
// The cue origins record (#192) along the way: case 1's Analyse again
// records the hot cue's first place in rekordbox and Engine before it
// moves it, nothing for "k three" (no cue); case 4's restore with the
// switch off moves no cue and writes no record, and case 5's Undo of it
// leaves the record as it was (Undo of a save that moved cues is
// cue_offset_repair_test's origins-undo); case 6's restore with the switch
// on, first over a damaged record, goes on without it and leaves it as it
// is, then over the record brings each line's last place back to its
// first and starts no line.
// 16. Analyse again of a file whose DeviceLibrary row and a OneLibrary row
//     with analysis files of its own hold its cues (#192 review item 13).

#include <QCoreApplication>
#include <QJsonDocument>
#include <QSignalSpy>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "application/path_key.hpp"
#include "gui/process_end.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/damaged_audio_view.hpp"
#include "gui/edit/changes/restore_analysis_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/track_import_prepare.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/original_analysis_controller.hpp"
#include "gui/track_import_controller.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_beat_grid_reader.hpp"

#include "dressed_cues.hpp"
#include "engine_change_fixture.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "onelibrary_rows_apart.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
namespace local = infrastructure::local;
using infrastructure::rekordbox::AnlzFile;

namespace
{

// The stick's log, whose Analyse again and restore lines a failure shows:
// the scratch tree goes with the process.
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
            if (line.find("track-reanalysis") != std::string::npos) {
                lines.push_back(line);
            }
        }
        for (std::size_t i = lines.size() > 12 ? lines.size() - 12 : 0; i < lines.size(); ++i) {
            std::cerr << "  log: " << lines[i].substr(0, 700) << std::endl;
        }
        // At once, as the app leaves when reads still run (endProcess()):
        // std::exit would destroy the caches a count, prepare or import
        // still running on the pool writes, and a failure became a crash
        // there instead of this message (#182).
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

// Every beat of the PQTZ `shiftMs` later.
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

// One byte of every waveform section's body changed.
void touchWaveforms(AnlzFile &file)
{
    for (auto &section : file.sections) {
        if (infrastructure::rekordbox::isReplacedAnalysisSection(section.fourcc) && section.fourcc != fourcc("PQTZ")
            && section.fourcc != fourcc("PQT2") && section.rawBytes.size() > 40) {
            section.rawBytes[section.rawBytes.size() - 1] ^= 0x5a;
        }
    }
}

bool isCueList(std::uint32_t f)
{
    return infrastructure::rekordbox::isCueListSection(f);
}

}  // namespace

// A change that adds a second export.pdb row for a file, stored as
// `stored` exactly and naming no analysis file, in the save's export.pdb,
// which it makes a scratch copy (a hint of many items) so the stick's own
// export.pdb does not have the row until the save commits.
class PdbRowPlanter : public PendingChange
{
public:
    // What it did, kept past the save, which lets the change go.
    struct Planted
    {
        bool usedScratch = false;
        std::uint32_t row = 0;
    };

    PdbRowPlanter(QString pioneer, std::string stored, std::shared_ptr<Planted> planted)
        : m_pioneer(std::move(pioneer)), m_stored(std::move(stored)), m_planted(std::move(planted))
    {
    }
    // Of Analyse again's owner, so the session takes the two together.
    QString id() const override { return QStringLiteral("addcue:test-pdb-row-planter"); }
    QString description() const override { return QStringLiteral("a second row"); }
    QString unit() const override { return QStringLiteral("rows"); }
    QStringList formatsTouched() const override { return {QStringLiteral("rekordbox")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{FormatWriteSession::databaseFileFor("rekordbox", m_pioneer.toStdString()), "planter"}};
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        ctx.landHeldWrites();
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", m_pioneer.toStdString(), 100000, "planter");
        m_planted->usedScratch = session.usesScratch();
        infrastructure::rekordbox::PdbRowWriter rows(
            FormatWriteSession::databaseFileFor("rekordbox", session.writeRoot()));
        const std::string filename = m_stored.substr(m_stored.find_last_of('/') + 1);
        const std::string head = "/Contents/Planted";
        infrastructure::rekordbox::PdbRowWriter::NewTrack track;
        track.pathOnStick = head + std::string(m_stored.size() - head.size() - 1 - filename.size(), 'x') + "/" + filename;
        track.title = "planted";
        track.date = "2026-11-29";
        const std::uint32_t row = rows.addTrack(track);
        m_planted->row = row;
        std::string refusal;
        if (!rows.setTrackFilePath(row, filename, m_stored, &refusal) || !rows.commit()) {
            return ChangeOutcome::failure(QString::fromStdString("the row could not be planted: " + refusal));
        }
        session.noteItemApplied();
        return ChangeOutcome::success();
    }

private:
    QString m_pioneer;
    std::string m_stored;
    std::shared_ptr<Planted> m_planted;
};

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: original_analysis_restore_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "original_analysis_restore_home");
    testing::sandboxSettings(testing::scratchRoot() / "original_analysis_restore_config");
    QCoreApplication app(argc, argv);
    const fs::path computer = testing::scratchRoot() / "original_analysis_restore_computer";
    fs::remove_all(computer);
    const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "original_analysis_restore_stick");
    testing::levelImportCounter(stick);
    const QString pioneer = stick.pioneerPath();
    const QString engine = stick.enginePath();
    stickLog() = stick.root / "Seabass" / "seabass.log";
    const fs::path onStick = stick.root / "Contents" / "UnknownArtist" / "original_analysis_restore_computer";
    const std::string pdbFile = pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb");

    TrackImportController importer;
    importer.setExperimentalEnabled(true);
    OriginalAnalysisController restorer;
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(pioneer));
    require(session != nullptr, "the stick has an edit session");
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    const auto saveNow = [&]() {
        finished.clear();
        session->save();
        require(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }), "save ends");
        if (!session->lastSummary().value("error").toString().isEmpty()) {
            std::cerr << "  save: " << session->lastSummary().value("error").toString().toStdString() << std::endl;
        }
        return session->lastSummary();
    };
    const auto undoNow = [&]() {
        finished.clear();
        session->undoLastSave();
        require(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }), "undo ends");
    };
    const auto analyseAgain = [&](const QString &playlist, bool moveCues) {
        require(importer.analyseAgain(pioneer, engine, playlist), "Analyse again starts");
        require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }),
                "Analyse again ends");
        require(importer.errorMessage().isEmpty(), "Analyse again: " + importer.errorMessage().toStdString());
        importer.setMoveCuesForAll(moveCues);
        return importer.lastReanalysis();
    };
    const auto keptCount = [&](const QString &playlist) {
        restorer.refreshKeptCount(pioneer, engine, playlist);
        require(waitFor(&restorer, &OriginalAnalysisController::keptCountChanged,
                        [&] { return restorer.keptCountPlaylist() == playlist && restorer.keptCount() >= 0; }),
                "the count is answered");
        const int n = restorer.keptCount();
        // Asked again later, the answer must be a new one.
        restorer.refreshKeptCount(pioneer, engine, QStringLiteral("-"));
        waitFor(&restorer, &OriginalAnalysisController::keptCountChanged,
                [&] { return restorer.keptCountPlaylist() == QLatin1String("-"); });
        return n;
    };
    // A restore that has nothing of Analyse again's to give back is
    // refused, saying so, and stages nothing.
    const auto restoreRefused = [&](const QString &playlist) {
        require(restorer.restoreOriginalAnalysis(pioneer, engine, playlist), "the restore starts");
        require(waitFor(&restorer, &OriginalAnalysisController::busyChanged, [&] { return !restorer.busy(); }),
                "the restore is prepared");
        return restorer.errorMessage().contains(QStringLiteral("has an original analysis that Analyse again kept"))
               && session->pendingCount() == 0;
    };
    const auto restore = [&](const QString &playlist) {
        require(restorer.restoreOriginalAnalysis(pioneer, engine, playlist),
                "the restore starts: " + restorer.errorMessage().toStdString());
        require(waitFor(&restorer, &OriginalAnalysisController::busyChanged, [&] { return !restorer.busy(); }),
                "the restore is prepared");
        require(restorer.errorMessage().isEmpty(), "restore: " + restorer.errorMessage().toStdString());
        return restorer.lastRestore();
    };
    const auto logText = [&]() { return bytesOf(stick.root / "Seabass" / "seabass.log"); };
    const auto keyOf = [](const std::string &name) {
        return application::normalizedPathKey("Contents/UnknownArtist/original_analysis_restore_computer/" + name);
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
    const auto oneLibraryRow = [&](const std::string &name) {
        return rowOf(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(stick.pioneer)), name);
    };
    const auto anlzOf = [&](const std::string &name, const char *extension) {
        const std::string dat = pdbRow(name).analysisFile;
        return stick.root / pathFromUtf8(dat.substr(1, dat.size() - 4) + extension);
    };
    const auto keptRecordFile = [&](const std::string &name) {
        return local::keptRekordboxRecordFile(stick.root, keyOf(name));
    };
    const auto keptFile = [&](const std::string &name) {
        return local::keptRekordboxAnalysisFile(stick.root, keyOf(name));
    };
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
    const auto pdbTempoKey = [&](const std::string &name) {
        const auto id = static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId));
        return infrastructure::rekordbox::PdbRowWriter(pdbFile).trackTempoAndKeyId(id).value();
    };
    const auto oneLibraryTempo = [&](const std::string &name) {
        const auto rows =
            infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer)).tempoAndKeyIdsForPath(pathToUtf8(onStick / name));
        require(rows.size() == 1, "one OneLibrary row of " + name);
        return rows[0].bpmx100.value_or(-1);
    };
    const auto engineGrid = [&](const std::string &name) {
        return infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8()).gridFingerprintOf(engineRow(name).sourceId);
    };
    const auto hotCueOf = [](const domain::Track &track) {
        for (const auto &cue : track.cues) {
            if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 1 && !cue.isLoop) {
                return cue.positionMs;
            }
        }
        return -1.0;
    };
    const auto changeIdOf = [&](const std::string &name) {
        return RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_restore_computer/" + name);
    };
    const auto invalidate = [&]() { LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root)); };

    // The import: three tracks into "Kept", Seabass's analysis.
    writeBeatWav(computer / "k one.wav", 40, 120.0);
    writeBeatWav(computer / "k two.wav", 41, 120.0);
    writeBeatWav(computer / "k three.wav", 42, 120.0);
    require(importer.importFiles(pioneer, engine,
                                 QVariantList{pathToQString(computer / "k one.wav"), pathToQString(computer / "k two.wav"),
                                              pathToQString(computer / "k three.wav")},
                                 QStringLiteral("Kept"), true),
            "the import starts");
    require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }), "import ends");
    require(saveNow().value("error").toString().isEmpty(), "the import is saved");
    require(ledger().count(keyOf("k one.wav")) == 1, "the import recorded k one");

    // k one and k three made rekordbox's.
    const std::map<std::string, std::string> rekordboxNames{{"k one.wav", "one"}, {"k three.wav", "three"}};
    for (const auto &[name, unused] : rekordboxNames) {
        (void)unused;
        const int seconds = name == "k one.wav" ? 40 : 42;
        writeBeatWav(onStick / name, seconds, 120.0, 0.28);
        AnlzFile dat = AnlzFile::readRaw(pathToUtf8(anlzOf(name, "DAT")));
        touchWaveforms(dat);
        dat.writeRaw(pathToUtf8(anlzOf(name, "DAT")));
        AnlzFile ext = AnlzFile::readRaw(pathToUtf8(anlzOf(name, "EXT")));
        touchWaveforms(ext);
        ext.writeRaw(pathToUtf8(anlzOf(name, "EXT")));
        if (name == "k one.wav") {
            fs::remove(anlzOf(name, "2EX"));
        } else {
            AnlzFile twoEx = AnlzFile::readRaw(pathToUtf8(anlzOf(name, "2EX")));
            touchWaveforms(twoEx);
            twoEx.writeRaw(pathToUtf8(anlzOf(name, "2EX")));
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
    // A hot cue on beat 8 of rekordbox's grid of k one, in every library.
    const auto rekordboxGrid = infrastructure::rekordbox::readBeatGrid(pathToUtf8(stick.pioneer), pdbRow("k one.wav").sourceId);
    require(rekordboxGrid.size() > 20, "k one has rekordbox's grid");
    const double onBeat = std::round(rekordboxGrid[8].timeMs);
    require(session->stage(std::make_unique<AddCueChange>(QStringLiteral("rekordbox"), pioneer,
                                                          QString::fromStdString(pdbRow("k one.wav").sourceId), onBeat,
                                                          QStringLiteral("hot"), 1, QStringLiteral("#00FF00"),
                                                          QStringLiteral("drop"), false, 0.0, QStringLiteral("k one"))),
            "the rekordbox cue is staged");
    require(session->stage(std::make_unique<AddCueChange>(QStringLiteral("engine"), engine,
                                                          QString::fromStdString(engineRow("k one.wav").sourceId), onBeat,
                                                          QStringLiteral("hot"), 1, QStringLiteral("#00FF00"),
                                                          QStringLiteral("drop"), false, 0.0, QStringLiteral("k one"))),
            "the Engine cue is staged");
    require(saveNow().value("error").toString().isEmpty(), "the cues are saved");
    require(std::abs(hotCueOf(pdbRow("k one.wav")) - onBeat) < 1.0 && std::abs(hotCueOf(engineRow("k one.wav")) - onBeat) < 1.0,
            "the cue is on rekordbox's beat in rekordbox and Engine");
    // The cue as rekordbox writes one, with a name the DJ typed, and with
    // it a loop and a memory cue (#239).
    const auto beatMs = [&](std::size_t beat) { return static_cast<std::uint32_t>(std::lround(rekordboxGrid[beat].timeMs)); };
    const std::vector<testing::DressedCue> djCues{
        {1, static_cast<std::uint32_t>(onBeat), 0, testing::DjName, 507, 0, 22, 0x00FF00},
        {2, beatMs(12), 0, "1.1Bars", 0, 0, 0, 0x000000},
        {4, beatMs(16), beatMs(20), testing::LoopName, 108, 0, 36, 0x24FF8C},
        {0, beatMs(24), 0, testing::MemoryName, 260, 3, 0, 0}};
    testing::dressAnalysisFiles(pathToUtf8(anlzOf("k one.wav", "EXT")), pathToUtf8(anlzOf("k one.wav", "DAT")), djCues);
    // The same pads in Engine: Analyse again moves cues in all libraries
    // or in none.
    {
        std::vector<domain::CuePoint> pads;
        const domain::Track dressed = pdbRow("k one.wav");
        for (const domain::CuePoint &cue : dressed.cues) {
            if (cue.kind == domain::CuePoint::Kind::Hot) {
                pads.push_back(cue);
            }
        }
        require(pads.size() == 3, "k one has three pads");
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engineUtf8())
            .writeHotCues(engineRow("k one.wav").sourceId, pads);
    }
    invalidate();
    // Name, colour, kind and loop of every cue, places aside.
    // Black is said as no colour: a cue without one reads as either, as its
    // entry has it.
    const auto saidOf = [](const domain::Track &track) {
        std::string out;
        for (const auto &cue : track.cues) {
            out += (cue.kind == domain::CuePoint::Kind::Hot ? "pad " + std::to_string(cue.hotCueNumber) : std::string("memory"))
                + (cue.isLoop ? " loop " + std::to_string(std::lround((cue.loopEndMs - cue.positionMs) / 100.0)) : "")
                + " '" + cue.comment + "' " + (cue.color == "#000000" ? std::string() : cue.color) + "; ";
        }
        return out;
    };
    const std::string djSaid = saidOf(pdbRow("k one.wav"));
    require(djSaid.find(testing::DjName) != std::string::npos && djSaid.find(testing::MemoryName) != std::string::npos,
            "k one's cues have the DJ's names: " + djSaid);

    // rekordbox's analysis as it is now: what a restore has to give back.
    std::map<std::string, std::map<std::string, std::string>> original;
    std::map<std::string, std::string> originalEngineGrid;
    for (const auto &[name, unused] : rekordboxNames) {
        (void)unused;
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            if (fs::exists(anlzOf(name, extension))) {
                original[name][extension] = bytesOf(anlzOf(name, extension));
            }
        }
        originalEngineGrid[name] = engineGrid(name);
    }
    const auto originalKeyId = pdbTempoKey("k one.wav").keyId;
    require(pdbTempoKey("k one.wav").tempo == 11950 && oneLibraryTempo("k one.wav") == 11950,
            "rekordbox's tempo in both libraries");

    // A save's first write of the record finds every cue where it was, in
    // both libraries (#241).
    const auto recordFirst = [&](const std::string &at, const auto &saveIt) {
        const double device = hotCueOf(pdbRow("k one.wav"));
        const double own = hotCueOf(engineRow("k one.wav"));
        int writes = 0;
        bool unmoved = true;
        local::setCueOriginsAfterWriteHookForTesting([&](const std::string &) {
            if (writes++ == 0) {
                unmoved = std::abs(hotCueOf(pdbRow("k one.wav")) - device) < 0.5
                    && std::abs(hotCueOf(engineRow("k one.wav")) - own) < 0.5;
            }
        });
        const QVariantMap summary = saveIt();
        local::setCueOriginsAfterWriteHookForTesting(nullptr);
        require(writes > 0 && unmoved, at + ": the record is on the stick before a cue moves");
        return summary;
    };

    // 1. Analyse again, the cues moved with the grid.
    {
        const QVariantMap again = analyseAgain(QStringLiteral("Kept"), true);
        require(again.value("analysed").toInt() == 3, "three tracks analysed again");
        require(recordFirst("1", saveNow).value("error").toString().isEmpty(), "Analyse again is saved");
        for (const auto &[name, unused] : rekordboxNames) {
            (void)unused;
            local::StickKeptRekordboxAnalysisStore store(stick.root);
            const auto kept = store.find(keyOf(name));
            require(kept.status == local::KeptRekordboxAnalysisLookup::Status::Found, "1: " + name + "'s analysis kept");
            require(kept.entry.files.size() == 1, "1: one file set");
            const auto &set = kept.entry.files[0];
            require(set.dat && *set.dat == original[name]["DAT"] && set.ext && *set.ext == original[name]["EXT"],
                    "1: the .DAT and .EXT kept as they were");
            require(name == "k one.wav" ? !set.twoEx : (set.twoEx && *set.twoEx == original[name]["2EX"]),
                    "1: the .2EX kept as it was, or none where there was none");
            int pdbRows = 0;
            int oneLibraryRows = 0;
            for (const auto &row : kept.entry.rows) {
                require(row.tempo && *row.tempo == 11950, "1: the rows' tempo kept");
                pdbRows += row.library == "rekordbox" ? 1 : 0;
                oneLibraryRows += row.library == "onelibrary" ? 1 : 0;
            }
            require(pdbRows == 1 && oneLibraryRows == 1, "1: a row of each rekordbox library kept");
            require(fs::exists(keptEngineFile(name)), "1: Engine's analysis of " + name + " kept");
            require(fs::exists(anlzOf(name, "2EX")), "1: a .2EX where Analyse again made one");
            require(pdbTempoKey(name).tempo != 11950, "1: the tempo is Seabass's now");
        }
        require(!fs::exists(keptFile("k two.wav")) && !fs::exists(keptEngineFile("k two.wav")),
                "1: k two, Seabass's alone, keeps nothing");
        const double moved = hotCueOf(pdbRow("k one.wav"));
        std::cerr << "  the cue from " << onBeat << " to " << moved << " ms" << std::endl;
        require(std::abs(moved - (onBeat + 30.0)) <= 3.0 && std::abs(hotCueOf(engineRow("k one.wav")) - moved) < 1.5,
                "1: the cue followed Seabass's grid in rekordbox and Engine");
        require(saidOf(pdbRow("k one.wav")) == djSaid && saidOf(oneLibraryRow("k one.wav")) == djSaid,
                "1: every cue moved with its name, colour and loop: " + saidOf(pdbRow("k one.wav")));
        std::cout << "case 1 (Analyse again keeps rekordbox's and the player's analysis; nothing for a track Seabass "
                     "alone analysed) OK\n";
    }
    const double seabassCue = hotCueOf(pdbRow("k one.wav"));
    // The cue origins record of a track, as the stick holds it (#192).
    const auto originsOf = [&](const std::string &name) {
        return local::StickCueOriginsStore(stick.root).find(keyOf(name));
    };
    const auto originsBytes = [&](const std::string &name) {
        const fs::path file = local::cueOriginsFile(stick.root, keyOf(name));
        return fs::exists(file) ? bytesOf(file) : std::string("absent");
    };
    {
        const auto record = originsOf("k one.wav");
        require(record.status == local::CueOriginsLookup::Status::Found, "1: Analyse again wrote k one's cue origins");
        bool rekordbox = false;
        bool engineLine = false;
        for (const auto &line : record.record.cues) {
            std::cerr << "  origin " << line.library << " pad " << line.origin.hotCueNumber << " at "
                      << line.origin.positionMs << ", last " << line.lastMs << " by " << line.movedBy << std::endl;
            const bool first = line.origin.kind == domain::CuePoint::Kind::Hot && line.movedBy == "analyse-again"
                && std::abs(line.lastMs - line.origin.positionMs) > 20.0;
            const bool ofRekordbox = line.library.rfind("rekordbox:", 0) == 0;
            rekordbox = rekordbox || (first && ofRekordbox && std::abs(line.origin.positionMs - onBeat) < 1.0);
            engineLine = engineLine || (first && line.library == "engine" && std::abs(line.origin.positionMs - onBeat) < 1.5);
        }
        require(rekordbox && engineLine, "1: the hot cue's first place, on rekordbox's beat, in rekordbox and Engine");
        require(originsOf("k three.wav").status == local::CueOriginsLookup::Status::None,
                "1: no record for k three, which has no cue");
    }
    const std::string originsAfterAnalyse = originsBytes("k one.wav");

    // 2. Analyse again once more: the kept original stays.
    {
        const std::string before = bytesOf(keptFile("k one.wav"));
        const auto keptBefore = local::StickKeptRekordboxAnalysisStore(stick.root).find(keyOf("k one.wav")).entry;
        analyseAgain(QStringLiteral("Kept"), false);
        require(saveNow().value("error").toString().isEmpty(), "the second Analyse again is saved");
        const auto keptAfter = local::StickKeptRekordboxAnalysisStore(stick.root).find(keyOf("k one.wav")).entry;
        require(keptAfter.files == keptBefore.files && keptAfter.rows == keptBefore.rows
                    && keptAfter.originalGrid == keptBefore.originalGrid,
                "2: the second Analyse again does not replace the kept original");
        const auto record = local::StickKeptRekordboxAnalysisStore(stick.root).findRecord(keyOf("k one.wav"));
        require(record.status == local::KeptRekordboxRecordLookup::Status::Found && !record.record.seabassGrids.empty(),
                "2: the kept entry's record knows Seabass's grids");
        (void)before;
        require(!fs::exists(keptFile("k two.wav")), "2: still nothing for k two");
        std::cout << "case 2 (analysing again twice keeps the first original) OK\n";
    }

    // 3.
    require(keptCount(QStringLiteral("Kept")) == 2, "3: two tracks of Kept have an original kept");
    require(restorer.cachedKeptCount(pioneer, engine, QStringLiteral("Kept")) == 2,
            "3: the answer is there at once for the menu's next opening");
    std::cout << "case 3 (the count of a playlist's tracks with an original kept) OK\n";

    // What a restore must leave as it was found, for 5.
    const std::map<std::string, std::string> beforeRestore{
        {"dat", bytesOf(anlzOf("k one.wav", "DAT"))},
        {"ext", bytesOf(anlzOf("k one.wav", "EXT"))},
        {"2ex", bytesOf(anlzOf("k one.wav", "2EX"))},
        {"kept", bytesOf(keptFile("k one.wav"))},
        {"keptEngine", bytesOf(keptEngineFile("k one.wav"))},
        {"ledger", bytesOf(infrastructure::paths::stickAnalysisLedger(stick.root))},
        {"grids", bytesOf(infrastructure::paths::stickBeatGridLedger(stick.root))}};
    const std::string seabassEngineGrid = engineGrid("k one.wav");

    // 4. Restore, the cue switch as the review sets it: off for 30 ms.
    {
        const QVariantMap staged = restore(QStringLiteral("Kept"));
        require(staged.value("staged").toInt() == 2 && staged.value("askedCueTracks").toInt() == 1
                    && staged.value("autoCueTracks").toInt() == 0,
                "4: two restores staged, one track's cues asked about");
        const QVariantList review = restorer.cueReview();
        require(review.size() == 1 && !review[0].toMap().value("moveCues").toBool()
                    && review[0].toMap().value("changeId").toString() == changeIdOf("k one.wav"),
                "4: the cue review starts off");
        const AnlzFile datNow = AnlzFile::readRaw(pathToUtf8(anlzOf("k one.wav", "DAT")));
        require(saveNow().value("error").toString().isEmpty(), "4: the restore is saved");
        require(originsBytes("k one.wav") == originsAfterAnalyse, "4: no cue moved back, the cue origins as they were");
        require(restorer.cachedKeptCount(pioneer, engine, QStringLiteral("Kept")) == 0,
                "4: after the save the cached answer follows what the save put back, with no new count asked");
        // The rule: every section the original's, the cue lists the
        // current file's.
        const AnlzFile datOriginal = AnlzFile::fromBytes(original["k one.wav"]["DAT"], "original");
        const AnlzFile datAfter = AnlzFile::readRaw(pathToUtf8(anlzOf("k one.wav", "DAT")));
        require(datAfter.headerBytes == datOriginal.headerBytes && datAfter.sections.size() == datOriginal.sections.size(),
                "4: the .DAT has the original's header and sections");
        std::size_t cueAt = 0;
        std::vector<const infrastructure::rekordbox::AnlzRawSection *> cuesNow;
        for (const auto &section : datNow.sections) {
            if (isCueList(section.fourcc)) {
                cuesNow.push_back(&section);
            }
        }
        for (std::size_t i = 0; i < datAfter.sections.size(); ++i) {
            if (isCueList(datAfter.sections[i].fourcc)) {
                require(cueAt < cuesNow.size() && datAfter.sections[i].rawBytes == cuesNow[cueAt++]->rawBytes,
                        "4: a cue list is the current one");
            } else {
                require(datAfter.sections[i].rawBytes == datOriginal.sections[i].rawBytes,
                        "4: every other section is the original's");
            }
        }
        require(!fs::exists(anlzOf("k one.wav", "2EX")), "4: the .2EX Analyse again made is taken away");
        require(bytesOf(anlzOf("k three.wav", "DAT")) == original["k three.wav"]["DAT"]
                    && bytesOf(anlzOf("k three.wav", "EXT")) == original["k three.wav"]["EXT"]
                    && bytesOf(anlzOf("k three.wav", "2EX")) == original["k three.wav"]["2EX"],
                "4: k three, its cues untouched, byte for byte its original files");
        for (const auto &[name, unused] : rekordboxNames) {
            (void)unused;
            require(pdbTempoKey(name).tempo == 11950 && oneLibraryTempo(name) == 11950,
                    "4: rekordbox's tempo back in export.pdb and exportLibrary.db");
            require(engineGrid(name) == originalEngineGrid[name], "4: Engine's grid back");
            require(ledger().count(keyOf(name)) == 0, "4: the analysis ledger entry gone");
            require(gridLedger().count(keyOf(name)) == 0, "4: the beat grid ledger line gone");
            require(!fs::exists(keptFile(name)) && !fs::exists(keptEngineFile(name)), "4: the kept entries gone");
        }
        require(pdbTempoKey("k one.wav").keyId == originalKeyId, "4: the key as it was");
        require(ledger().count(keyOf("k two.wav")) == 1, "4: k two keeps its entry");
        require(std::abs(hotCueOf(pdbRow("k one.wav")) - seabassCue) < 1.0
                    && std::abs(hotCueOf(engineRow("k one.wav")) - seabassCue) < 1.5,
                "4: the cue stays where Analyse again left it, its switch off");
        require(keptCount(QStringLiteral("Kept")) == 0, "4: nothing kept any more");
        require(restoreRefused(QStringLiteral("Kept")), "4: a second restore finds nothing, and says so");
        std::cout << "case 4 (restore: the originals with the current cue lists, rows and Engine back, the ledgers "
                     "and kept entries cleared; the cue left by its switch) OK\n";
    }

    // 5. Undo Last Save.
    {
        undoNow();
        invalidate();
        require(bytesOf(anlzOf("k one.wav", "DAT")) == beforeRestore.at("dat")
                    && bytesOf(anlzOf("k one.wav", "EXT")) == beforeRestore.at("ext")
                    && bytesOf(anlzOf("k one.wav", "2EX")) == beforeRestore.at("2ex"),
                "5: the analysis files as before the restore");
        require(bytesOf(keptFile("k one.wav")) == beforeRestore.at("kept")
                    && bytesOf(keptEngineFile("k one.wav")) == beforeRestore.at("keptEngine"),
                "5: the kept entries back");
        require(bytesOf(infrastructure::paths::stickAnalysisLedger(stick.root)) == beforeRestore.at("ledger")
                    && bytesOf(infrastructure::paths::stickBeatGridLedger(stick.root)) == beforeRestore.at("grids"),
                "5: the ledgers back");
        require(engineGrid("k one.wav") == seabassEngineGrid && pdbTempoKey("k one.wav").tempo != 11950,
                "5: Engine and export.pdb hold Seabass's analysis again");
        require(keptCount(QStringLiteral("Kept")) == 2, "5: the restore is offered again");
        require(originsBytes("k one.wav") == originsAfterAnalyse,
                "5: the cue origins as they were (the restore undone wrote none)");
        std::cout << "case 5 (Undo Last Save of a restore puts everything back, kept entries too) OK\n";
    }

    // 7. Refusals, while Seabass's analysis is there again. Each save
    //    restores k three and leaves k one alone; Undo puts k three back.
    {
        // The audio file of another size.
        restore(QStringLiteral("Kept"));
        const fs::path audio = onStick / "k one.wav";
        const auto size = fs::file_size(audio);
        {
            std::ofstream out(audio, std::ios::binary | std::ios::app);
            out << std::string(100, '\0');
        }
        std::size_t logBefore = logText().size();
        QVariantMap saved = saveNow();
        require(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 1,
                "7: the save lands with k three alone");
        require(logText().substr(logBefore).find("its audio file changed since its analysis was kept") != std::string::npos,
                "7: refused for an audio file of another size, saying why");
        require(bytesOf(anlzOf("k one.wav", "DAT")) == beforeRestore.at("dat")
                    && bytesOf(keptFile("k one.wav")) == beforeRestore.at("kept"),
                "7: nothing of k one written, its kept entry as it was");
        undoNow();
        fs::resize_file(audio, size);
        invalidate();

        // The grid changed by a third party after the restore was staged.
        restore(QStringLiteral("Kept"));
        AnlzFile dat = AnlzFile::readRaw(pathToUtf8(anlzOf("k one.wav", "DAT")));
        shiftGrid(dat, 5);
        dat.writeRaw(pathToUtf8(anlzOf("k one.wav", "DAT")));
        const std::string theirs = bytesOf(anlzOf("k one.wav", "DAT"));
        logBefore = logText().size();
        saved = saveNow();
        require(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 1,
                "7: the save lands with k three alone");
        require(logText().substr(logBefore).find("it was changed outside Seabass since the original was kept")
                    != std::string::npos,
                "7: refused for a grid changed by someone else, saying why");
        require(bytesOf(anlzOf("k one.wav", "DAT")) == theirs && bytesOf(keptFile("k one.wav")) == beforeRestore.at("kept"),
                "7: the other grid not written over, the kept entry as it was");
        undoNow();
        {
            std::ofstream out(anlzOf("k one.wav", "DAT"), std::ios::binary | std::ios::trunc);
            out << beforeRestore.at("dat");
        }
        invalidate();
        require(keptCount(QStringLiteral("Kept")) == 2, "7: both still offered");
        std::cout << "case 7 (refused for an audio file of another size and for a grid changed by someone else; "
                     "nothing written, the kept entries stay) OK\n";
    }

    // A save that goes back: an import into a place a folder is in.
    const auto failingImport = [&](const std::string &name) {
        writeBeatWav(computer / name, 30, 120.0);
        ImportRequest request;
        request.offered = {pathToUtf8(computer / name)};
        request.rekordboxPath = pioneer;
        request.enginePath = engine;
        request.date = "2026-11-26";
        const PreparedImport prepared = prepareTrackImport(request, application::CancellationToken{});
        require(prepared.refusal.empty() && !prepared.staged.changes.empty(), "the blocked import is prepared");
        require(session->stageAll(prepared.staged.changes), "the blocked import is staged");
        QStringList ids;
        fs::path destination;
        for (const auto &staged : prepared.staged.changes) {
            ids << staged->id();
            if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(staged)) {
                destination = pathFromUtf8(import->destinationFile());
            }
        }
        require(!destination.empty(), "the import has a destination");
        fs::create_directories(destination);  // in the way
        return std::pair{ids, destination};
    };

    // 8a. A save with a restore in it that goes back.
    {
        restore(QStringLiteral("Kept"));
        const auto [ids, destination] = failingImport("k blocked.wav");
        const QVariantMap failed = saveNow();
        require(!failed.value("error").toString().isEmpty(), "8a: the save goes back");
        require(bytesOf(anlzOf("k one.wav", "DAT")) == beforeRestore.at("dat")
                    && bytesOf(anlzOf("k one.wav", "2EX")) == beforeRestore.at("2ex")
                    && bytesOf(keptFile("k one.wav")) == beforeRestore.at("kept")
                    && bytesOf(keptEngineFile("k one.wav")) == beforeRestore.at("keptEngine")
                    && bytesOf(infrastructure::paths::stickAnalysisLedger(stick.root)) == beforeRestore.at("ledger"),
                "8a: the files, the kept store and the ledger as before");
        fs::remove_all(destination);
        session->unstageAll(ids);
        restorer.dropStaged();
        require(session->pendingCount() == 0, "8a: nothing waits");
        std::cout << "case 8a (a save with a restore that goes back leaves the kept store as it was) OK\n";
    }

    // 6. Restore with the cue switch on: the cue back on rekordbox's beat.
    // First over a damaged record: the restore never waits on it.
    {
        const fs::path record = local::cueOriginsFile(stick.root, keyOf("k one.wav"));
        const std::string damaged = "seabass-cue-origins\t1\nnot a record\n";
        { std::ofstream(record, std::ios::binary | std::ios::trunc) << damaged; }
        const std::size_t logBefore = logText().size();
        restore(QStringLiteral("Kept"));
        require(restorer.setMoveCuesBack(changeIdOf("k one.wav"), true), "6: the switch is set");
        const QVariantMap summary = saveNow();
        require(summary.value("error").toString().isEmpty(), "6: the restore over a damaged record is saved");
        require(std::abs(hotCueOf(pdbRow("k one.wav")) - onBeat) < 1.0
                    && std::abs(hotCueOf(engineRow("k one.wav")) - onBeat) < 1.5,
                "6: over a damaged record, the cue back on rekordbox's beat all the same");
        require(bytesOf(record) == damaged, "6: the damaged record left as it is");
        require(logText().substr(logBefore).find("went on without the cue origins") != std::string::npos,
                "6: the log says the restore went on without the record");
        undoNow();
        invalidate();
        require(bytesOf(record) == damaged && std::abs(hotCueOf(pdbRow("k one.wav")) - seabassCue) < 1.0,
                "6: undone");
        { std::ofstream(record, std::ios::binary | std::ios::trunc) << originsAfterAnalyse; }
        std::cout << "case 6a (a restore over a damaged cue origins record goes on without it) OK\n";
    }
    // 6b. A stick whose names a build before #239 lost: the cues where
    // Analyse again put them, encoded afresh, the names in the cue origins
    // alone. The restore gives name and colour back. A cue rekordbox wrote
    // since with another name, or with none, is the DJ's and stays so.
    {
        std::vector<testing::DressedCue> now;
        const domain::Track moved = pdbRow("k one.wav");
        for (testing::DressedCue cue : djCues) {
            for (const auto &at : moved.cues) {
                if ((at.kind == domain::CuePoint::Kind::Hot ? at.hotCueNumber : 0) == static_cast<int>(cue.pad)) {
                    cue.timeMs = static_cast<std::uint32_t>(at.positionMs);
                    cue.endMs = at.isLoop ? static_cast<std::uint32_t>(at.loopEndMs) : 0;
                }
            }
            now.push_back(cue);
        }
        const std::string ext = pathToUtf8(anlzOf("k one.wav", "EXT"));
        const auto restoreCues = [&]() {
            invalidate();
            restore(QStringLiteral("Kept"));
            require(restorer.setMoveCuesBack(changeIdOf("k one.wav"), true), "6b: the switch is set");
            require(saveNow().value("error").toString().isEmpty(), "6b: the restore is saved");
            invalidate();
            require(std::abs(hotCueOf(pdbRow("k one.wav")) - onBeat) < 1.0, "6b: the cue is back");
            const std::string said = saidOf(pdbRow("k one.wav"));
            undoNow();
            invalidate();
            return said;
        };
        testing::loseNames(ext, now);
        std::string said = restoreCues();
        require(said == djSaid, "6b: names and colours back from the cue origins: " + said);
        now[0].name = "Neu";
        now[2].name = "";
        testing::dressAnalysisFiles(ext, pathToUtf8(anlzOf("k one.wav", "DAT")), now);
        invalidate();
        const std::string djSince = saidOf(pdbRow("k one.wav"));
        said = restoreCues();
        require(said == djSince && said != djSaid, "6b: what the DJ renamed or cleared since stays: " + said);
        for (const char *extension : {"DAT", "EXT"}) {
            std::ofstream(anlzOf("k one.wav", extension), std::ios::binary | std::ios::trunc)
                << beforeRestore.at(extension == std::string("DAT") ? "dat" : "ext");
        }
        invalidate();
        std::cout << "case 6b (a restore gives names lost to an older build back, and leaves the DJ's later ones) OK\n";
    }
    {
        restore(QStringLiteral("Kept"));
        require(restorer.setMoveCuesBack(changeIdOf("k one.wav"), true), "6: the switch is set");
        require(recordFirst("6", saveNow).value("error").toString().isEmpty(), "6: the restore is saved");
        require(std::abs(hotCueOf(pdbRow("k one.wav")) - onBeat) < 1.0
                    && std::abs(hotCueOf(oneLibraryRow("k one.wav")) - onBeat) < 1.0
                    && std::abs(hotCueOf(engineRow("k one.wav")) - onBeat) < 1.5,
                "6: the cue back on rekordbox's beat in all three libraries");
        const AnlzFile datOriginal = AnlzFile::fromBytes(original["k one.wav"]["DAT"], "original");
        const AnlzFile datAfter = AnlzFile::readRaw(pathToUtf8(anlzOf("k one.wav", "DAT")));
        require(datAfter.sections.size() == datOriginal.sections.size(), "6: the original's sections");
        for (std::size_t i = 0; i < datAfter.sections.size(); ++i) {
            if (!isCueList(datAfter.sections[i].fourcc)) {
                require(datAfter.sections[i].rawBytes == datOriginal.sections[i].rawBytes,
                        "6: every section but the cue lists is the original's");
            }
        }
        require(engineGrid("k one.wav") == originalEngineGrid["k one.wav"], "6: Engine's grid back");
        for (const char *extension : {"DAT", "EXT"}) {
            require(bytesOf(anlzOf("k one.wav", extension)) == original["k one.wav"][extension],
                    std::string("6: moved and restored, the .") + extension + " byte for byte the original");
        }
        require(!fs::exists(anlzOf("k one.wav", "2EX")), "6: and no .2EX, as before");
        {
            const auto before = local::parseCueOrigins(originsAfterAnalyse);
            const auto after = originsOf("k one.wav");
            require(after.status == local::CueOriginsLookup::Status::Found
                        && after.record.cues.size() == before.record.cues.size(),
                    "6: the restore starts no line in the cue origins");
            for (const auto &line : after.record.cues) {
                if (line.library.rfind("rekordbox:", 0) == 0 || line.library == "engine") {
                    require(std::abs(line.lastMs - line.origin.positionMs) < 1.5,
                            "6: " + line.library + "'s line: its last place is its first again");
                }
            }
        }
        std::cout << "case 6 (restore with the cue switch on: the cue moves back with the grid in every library) OK\n";
    }

    // 8b. Analyse again in a save that goes back, then saved, then undone.
    {
        const std::string datBefore = bytesOf(anlzOf("k one.wav", "DAT"));
        analyseAgain(QStringLiteral("Kept"), false);
        const auto [ids, destination] = failingImport("k blocked two.wav");
        const QVariantMap failed = saveNow();
        require(!failed.value("error").toString().isEmpty(), "8b: the save goes back");
        require(!fs::exists(keptFile("k one.wav")) && !fs::exists(keptEngineFile("k one.wav"))
                    && bytesOf(anlzOf("k one.wav", "DAT")) == datBefore,
                "8b: nothing kept, nothing written");
        fs::remove_all(destination);
        session->unstageAll(ids);
        require(saveNow().value("error").toString().isEmpty(), "8b: Analyse again saved");
        require(fs::exists(keptFile("k one.wav")) && fs::exists(keptEngineFile("k one.wav")), "8b: kept now");
        undoNow();
        invalidate();
        require(!fs::exists(keptFile("k one.wav")) && !fs::exists(keptEngineFile("k one.wav"))
                    && bytesOf(anlzOf("k one.wav", "DAT")) == datBefore,
                "8b: Undo Last Save takes away what Analyse again kept");
        std::cout << "case 8b (Analyse again in a save that goes back keeps nothing; Undo takes away what it kept) OK\n";
    }

    // 9. Free Up Space.
    {
        analyseAgain(QStringLiteral("Kept"), false);
        require(saveNow().value("error").toString().isEmpty(), "9: Analyse again saved");
        local::KeptRekordboxAnalysis gone =
            local::StickKeptRekordboxAnalysisStore(stick.root).find(keyOf("k one.wav")).entry;
        gone.pathKey = "contents/unknownartist/unknownalbum/k gone.wav";
        gone.stickPath = "/Contents/UnknownArtist/original_analysis_restore_computer/k gone.wav";
        local::KeptRekordboxRecord goneRecord;
        goneRecord.pathKey = gone.pathKey;
        local::StickKeptRekordboxAnalysisStore(stick.root).keep(gone, goneRecord);
        KeptAnalysisSpaceController space;
        // #383: the page reads stick "one"; a swap before Save is refused further down.
        EditSessionRegistry::setStickIdentityProbeForTesting(
            [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("one"), true}; });
        space.refresh(pioneer, engine);
        require(waitFor(&space, &KeptAnalysisSpaceController::busyChanged, [&] { return !space.busy(); }), "9: listed");
        const QVariantList groups = space.groups();
        std::map<std::string, QVariantMap> byName;
        for (const QVariant &g : groups) {
            const QVariantMap group = g.toMap();
            byName[group.value("kind").toString().toStdString() + (group.value("gone").toBool() ? ":gone" : "")] = group;
        }
        const auto sizeOf = [&](const std::vector<fs::path> &files) {
            qlonglong sum = 0;
            for (const fs::path &file : files) {
                sum += static_cast<qlonglong>(fs::file_size(file));
            }
            return sum;
        };
        require(groups.size() == 3 && byName.count("rekordbox") && byName.count("engine") && byName.count("rekordbox:gone"),
                "9: three groups: rekordbox's, the player's, and one of a track gone");
        require(byName["rekordbox"].value("count").toInt() == 2
                    && byName["rekordbox"].value("bytes").toLongLong()
                           == sizeOf({keptFile("k one.wav"), keptRecordFile("k one.wav"), keptFile("k three.wav"),
                                      keptRecordFile("k three.wav")})
                    && !byName["rekordbox"].value("included").toBool(),
                "9: rekordbox's kept analyses of two tracks, their size with their records', unticked");
        require(byName["engine"].value("count").toInt() == 2
                    && byName["engine"].value("bytes").toLongLong()
                           == sizeOf({keptEngineFile("k one.wav"), keptEngineFile("k three.wav")})
                    && !byName["engine"].value("included").toBool(),
                "9: the player's kept analyses of two tracks, their size, unticked");
        require(byName["rekordbox:gone"].value("count").toInt() == 1 && !byName["rekordbox:gone"].value("included").toBool()
                    && space.includedCount() == 0,
                "9: the one of a track not on the stick under its name unticked too");
        std::cerr << "  Free Up Space: " << space.totalCount() << " kept, " << space.totalBytesHuman().toStdString()
                  << std::endl;
        // #388: a tick stages the group's removal in the stick's session;
        // nothing is removed before Save.
        require(registry->sessionFor(registry->libraryIdForPath(engine)) == session,
                "9: the page stages in the stick's session");
        for (int i = 0; i < groups.size(); ++i) {
            require(space.setIncluded(i, true), "9: a tick stages");
        }
        require(space.includedCount() == 5 && session->hasChange(QStringLiteral("free-up-space:kept"))
                    && fs::exists(keptFile("k one.wav")) && fs::exists(keptEngineFile("k one.wav")),
                "9: all three groups staged, nothing removed yet");
        require(space.setIncluded(0, false) && space.includedCount() < 5 && space.setIncluded(0, true)
                    && space.includedCount() == 5,
                "9: untick unstages, tick stages again");
        // #383: another stick at the same place between the read and Save: refused, nothing removed;
        // and a tick on it is refused too.
        EditSessionRegistry::setStickIdentityProbeForTesting(
            [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("two"), true}; });
        require(!space.setIncluded(0, false) && space.errorMessage().contains(QStringLiteral("not the one this page read")),
                "9: a tick on a different stick at the place is refused (#383)");
        const QVariantMap refusedSave = saveNow();
        require(!refusedSave.value("error").toString().isEmpty() && fs::exists(keptFile("k one.wav"))
                    && fs::exists(keptEngineFile("k one.wav"))
                    && fs::exists(local::keptRekordboxAnalysisFile(stick.root, gone.pathKey)),
                "9: Save refuses a different stick at the place, and removes nothing (#383)");
        EditSessionRegistry::setStickIdentityProbeForTesting(
            [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("one"), true}; });
        // The track of the group kept for a track gone is back before Save:
        // that kept analysis is one to restore from now, left alone and said.
        const fs::path backTrack = onStick / "k gone.wav";
        std::ofstream(backTrack, std::ios::binary) << "back again";
        const QVariantMap summary = saveNow();
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        require(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 4
                    && summary.value("total").toInt() == 5 && summary.value("skipped").toInt() == 1
                    && summary.value("owner").toString() == "free-up-space",
                "9: four removed by Free Up Space's Save, the one whose track is back counted skipped");
        require(summary.value("notes").toString().contains(QStringLiteral("4 kept original analyses, "))
                    && summary.value("notes").toString().contains(QStringLiteral(" removed for good.")),
                "9: the summary says what went for good");
        require(summary.value("notes").toString().contains(
                    QStringLiteral("1 original analysis was kept, because its track is on the stick again")),
                "9: the one whose track is back is said: " + summary.value("notes").toString().toStdString());
        require(fs::exists(local::keptRekordboxAnalysisFile(stick.root, gone.pathKey))
                    && fs::exists(local::keptRekordboxRecordFile(stick.root, gone.pathKey)),
                "9: the kept analysis whose track is back is left alone");
        // Undo Last Save puts the records back, leaving out those whose
        // kept analysis is gone: never listed, they would never be removed.
        require(session->canUndo(), "9: Undo Last Save is offered");
        undoNow();
        require(session->lastSummary().value("error").toString().isEmpty(), "9: the undo ran");
        require(!fs::exists(keptRecordFile("k one.wav")) && !fs::exists(keptRecordFile("k three.wav")),
                "9: after Undo, no record is left of a kept analysis that is gone");
        require(session->lastSummary().value("notes").toString().contains(
                    QStringLiteral("2 entries for files already removed were left out.")),
                "9: the undo says how many: " + session->lastSummary().value("notes").toString().toStdString());
        require(fs::exists(local::keptRekordboxAnalysisFile(stick.root, gone.pathKey))
                    && fs::exists(local::keptRekordboxRecordFile(stick.root, gone.pathKey)),
                "9: the kept analysis whose track is back, and its record, are still there after Undo");
        // The track goes again: listed as gone once more, and removed. The
        // undo's own refresh may still run: a refresh asked while busy is
        // dropped, so wait for it first, or the listing read is stale.
        require(waitFor(&space, &KeptAnalysisSpaceController::busyChanged, [&] { return !space.busy(); }),
                "9: the undo's refresh is done");
        fs::remove(backTrack);
        space.refresh(pioneer, engine);
        require(waitFor(&space, &KeptAnalysisSpaceController::busyChanged, [&] { return !space.busy(); }),
                "9: listed again");
        require(space.groups().size() == 1 && space.groups().at(0).toMap().value("gone").toBool(),
                "9: only the one of a track gone is left");
        require(space.setIncluded(0, true), "9: ticked");
        const QVariantMap rest = saveNow();
        require(rest.value("error").toString().isEmpty() && rest.value("written").toInt() == 1, "9: removed");
        require(!fs::exists(keptFile("k one.wav")) && !fs::exists(keptEngineFile("k one.wav"))
                    && !fs::exists(keptRecordFile("k one.wav"))
                    && !fs::exists(local::keptRekordboxAnalysisFile(stick.root, gone.pathKey))
                    && !fs::exists(local::keptRekordboxRecordFile(stick.root, gone.pathKey)),
                "9: their files are gone, the records with them");
        require(keptCount(QStringLiteral("Kept")) == 0, "9: no track of Kept has an original kept");
        require(restoreRefused(QStringLiteral("Kept")), "9: the restore is no longer offered");
        require(pdbTempoKey("k one.wav").tempo != 11950, "9: Seabass's analysis stays");
        std::cout << "case 9 (Free Up Space lists, sizes and removes the kept originals; restore is not offered "
                     "after) OK\n";
    }

    // 10. A five-minute track, for the size what is kept of it takes.
    {
        writeBeatWav(computer / "k long.wav", 300, 124.0);
        require(importer.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "k long.wav")},
                                     QStringLiteral("Long"), true),
                "10: the import starts");
        require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }), "10: import");
        require(saveNow().value("error").toString().isEmpty(), "10: imported");
        local::AnalysisLedger without = ledger();
        without.erase(keyOf("k long.wav"));
        std::string error;
        require(local::writeAnalysisLedger(stick.root, without, [](const std::string &) {}, &error), error);
        writeBeatWav(onStick / "k long.wav", 300, 124.0, 0.28);
        local::BeatGridLedger lines = gridLedger();
        lines.erase(keyOf("k long.wav"));
        require(local::writeBeatGridLedger(stick.root, lines, &error), error);
        analyseAgain(QStringLiteral("Long"), false);
        require(saveNow().value("error").toString().isEmpty(), "10: analysed again");
        std::uintmax_t files = 0;
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            const auto size = fs::file_size(anlzOf("k long.wav", extension));
            files += size;
            std::cout << "  five minutes: ." << extension << " " << size << " bytes" << std::endl;
        }
        const auto kept = fs::file_size(keptFile("k long.wav"));
        std::cout << "  five minutes: the three files " << files << " bytes, kept on the stick as " << kept
                  << " bytes; the player's analysis kept as " << fs::file_size(keptEngineFile("k long.wav"))
                  << " bytes" << std::endl;
        require(kept > 0 && kept < files, "10: the kept entry is smaller than the files, deflated");
        std::cout << "case 10 (what is kept of a five-minute track) OK\n";
    }

    // 12. A row that spells its file "//Contents/...".
    const std::string spelled = "k spelled.wav";
    const std::string spelledStored = "//Contents/UnknownArtist/original_analysis_restore_computer/" + spelled;
    std::map<std::string, std::string> spelledOriginal;
    {
        writeBeatWav(computer / spelled, 40, 120.0);
        require(importer.importFiles(pioneer, engine, QVariantList{pathToQString(computer / spelled)},
                                     QStringLiteral("Spelled"), true),
                "12: the import starts");
        require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }), "12: import");
        require(saveNow().value("error").toString().isEmpty(), "12: imported");
        // Made rekordbox's, as k three is above.
        writeBeatWav(onStick / spelled, 40, 120.0, 0.28);
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            AnlzFile file = AnlzFile::readRaw(pathToUtf8(anlzOf(spelled, extension)));
            touchWaveforms(file);
            file.writeRaw(pathToUtf8(anlzOf(spelled, extension)));
            spelledOriginal[extension] = bytesOf(anlzOf(spelled, extension));
        }
        infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
            .setTempoAndKeyForPath(pathToUtf8(onStick / spelled), 119.5, "");
        local::AnalysisLedger without = ledger();
        without.erase(keyOf(spelled));
        std::string error;
        require(local::writeAnalysisLedger(stick.root, without, [](const std::string &) {}, &error), error);
        local::BeatGridLedger lines = gridLedger();
        lines.erase(keyOf(spelled));
        require(local::writeBeatGridLedger(stick.root, lines, &error), error);
        // The row replaced by one that spells the file "//Contents/...",
        // naming the same analysis files, in the playlist in its place.
        const domain::Track imported = pdbRow(spelled);
        const auto oldId = static_cast<std::uint32_t>(std::stoul(imported.sourceId));
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            // First, as no two rows may name one analysis file.
            require(rows.removeTrack(oldId), "12: the imported row taken away");
            const std::string head = "/Contents/Respelled";
            infrastructure::rekordbox::PdbRowWriter::NewTrack track;
            track.pathOnStick =
                head + std::string(spelledStored.size() - head.size() - 1 - spelled.size(), 'x') + "/" + spelled;
            track.title = imported.title.empty() ? std::string("k spelled") : imported.title;
            track.analyzePath = imported.analysisFile;
            track.bpm = 119.5;
            track.durationSeconds = 40;
            track.sampleRateHz = 44100;
            track.fileSizeBytes = fs::file_size(onStick / spelled);
            track.date = "2026-11-29";
            const std::uint32_t newId = rows.addTrack(track);
            std::string refusal;
            require(rows.setTrackFilePath(newId, spelled, spelledStored, &refusal), "12: the row respelled: " + refusal);
            std::optional<std::uint32_t> playlist;
            for (const auto &node : rows.playlistTree()) {
                if (node.name == "Spelled" && node.parentId == 0) {
                    playlist = node.id;
                }
            }
            require(playlist && rows.repointPlaylistEntry(*playlist, oldId, newId), "12: the playlist names the new row");
            require(rows.commit(), "12: export.pdb written");
        }
        invalidate();
        const auto storedPaths = infrastructure::rekordbox::PdbRowWriter(pdbFile).trackFilePaths();
        require(std::count_if(storedPaths.begin(), storedPaths.end(), [&](const auto &row) { return row.second == spelledStored; })
                    == 1,
                "12: export.pdb has the file as \"//Contents/...\" alone");
        require(pdbTempoKey(spelled).tempo == 11950, "12: rekordbox's tempo in the respelled row");

        analyseAgain(QStringLiteral("Spelled"), false);
        require(saveNow().value("error").toString().isEmpty(), "12: analysed again");
        require(pdbTempoKey(spelled).tempo != 11950, "12: the respelled row has Seabass's tempo");
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            require(bytesOf(anlzOf(spelled, extension)) != spelledOriginal[extension],
                    std::string("12: the row's .") + extension + " is rewritten");
        }
        const auto kept = local::StickKeptRekordboxAnalysisStore(stick.root).find(keyOf(spelled));
        require(kept.status == local::KeptRekordboxAnalysisLookup::Status::Found && kept.entry.files.size() == 1
                    && kept.entry.files[0].dat && *kept.entry.files[0].dat == spelledOriginal["DAT"],
                "12: the row's analysis files kept as they were");
        int keptPdbRows = 0;
        for (const auto &row : kept.entry.rows) {
            if (row.library == "rekordbox") {
                ++keptPdbRows;
                require(std::to_string(row.rowId) == pdbRow(spelled).sourceId && row.tempo && *row.tempo == 11950,
                        "12: the respelled row's tempo kept");
            }
        }
        require(keptPdbRows == 1, "12: one export.pdb row kept");

        restore(QStringLiteral("Spelled"));
        require(saveNow().value("error").toString().isEmpty(), "12: restored");
        require(pdbTempoKey(spelled).tempo == 11950, "12: rekordbox's tempo back in the respelled row");
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            require(bytesOf(anlzOf(spelled, extension)) == spelledOriginal[extension],
                    std::string("12: the row's .") + extension + " is the original again");
        }
        std::cout << "case 12 (a row that spells its file \"//Contents/...\": Analyse again and the restore write it "
                     "and its analysis files) OK\n";
    }

    // 13. A second row given to the file earlier in the save.
    {
        const auto planted = std::make_shared<PdbRowPlanter::Planted>();
        require(session->stage(std::make_unique<PdbRowPlanter>(pioneer, "/Contents/UnknownArtist/original_analysis_restore_computer/./" + spelled,
                                                               planted)),
                "13: the second row is staged");
        analyseAgain(QStringLiteral("Spelled"), false);
        const std::size_t logBefore = logText().size();
        const QVariantMap summary = saveNow();
        require(summary.value("error").toString().isEmpty(), "13: the save lands");
        require(summary.value("notes").toString().contains(
                    QStringLiteral("One track was not analysed again: a change earlier in this save gave it other "
                                   "rows in rekordbox")),
                "13: the summary says why: " + summary.value("notes").toString().toStdString());
        require(planted->usedScratch && planted->row != 0, "13: the row went into a scratch copy of export.pdb");
        require(logText().substr(logBefore).find("its rows in export.pdb changed in this save since they were looked at")
                    != std::string::npos,
                "13: Analyse again leaves the track alone, saying why");
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            require(bytesOf(anlzOf(spelled, extension)) == spelledOriginal[extension],
                    std::string("13: the .") + extension + " is not written");
        }
        const auto tempos = infrastructure::rekordbox::PdbRowWriter(pdbFile);
        require(tempos.trackTempoAndKeyId(planted->row).value().tempo == 0, "13: the planted row has no tempo");
        require(pdbTempoKey(spelled).tempo == 11950, "13: the respelled row keeps rekordbox's tempo");
        undoNow();
        invalidate();
        require(!infrastructure::rekordbox::PdbRowWriter(pdbFile).trackExists(planted->row), "13: Undo takes the row away");
        std::cout << "case 13 (a row given to the file earlier in the save: Analyse again writes nothing) OK\n";
    }

    // 14. A row naming an analysis file that was not the track's when it
    //     was analysed: given to the file after Analyse again was staged.
    {
        analyseAgain(QStringLiteral("Spelled"), false);
        // The track's own analysis files copied to a folder no row names.
        const std::string otherDat = "/PIONEER/USBANLZ/P999/00000001/ANLZ0000.DAT";
        const fs::path otherFolder = stick.root / "PIONEER" / "USBANLZ" / "P999" / "00000001";
        fs::create_directories(otherFolder);
        for (const char *extension : {"DAT", "EXT"}) {
            fs::copy_file(anlzOf(spelled, extension), otherFolder / (std::string("ANLZ0000.") + extension),
                          fs::copy_options::overwrite_existing);
        }
        std::uint32_t planted = 0;
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            const std::string stored = "/Contents/UnknownArtist/original_analysis_restore_computer/./" + spelled;
            const std::string head = "/Contents/Planted";
            infrastructure::rekordbox::PdbRowWriter::NewTrack track;
            track.pathOnStick = head + std::string(stored.size() - head.size() - 1 - spelled.size(), 'x') + "/" + spelled;
            track.title = "planted";
            track.analyzePath = otherDat;
            track.date = "2026-11-29";
            planted = rows.addTrack(track);
            std::string refusal;
            require(rows.setTrackFilePath(planted, spelled, stored, &refusal), "14: the row planted: " + refusal);
            require(rows.commit(), "14: export.pdb written");
        }
        const std::size_t logBefore = logText().size();
        const QVariantMap summary = saveNow();
        require(summary.value("error").toString().isEmpty(), "14: the save lands");
        require(logText().substr(logBefore).find("which was not one of the track's when it was analysed") != std::string::npos,
                "14: Analyse again leaves the track alone, saying why in the log");
        require(summary.value("notes").toString().contains(
                    QStringLiteral("One track was not analysed again: one of its rows in rekordbox now names an "
                                   "analysis file that was not its own when it was analysed")),
                "14: the summary says why: " + summary.value("notes").toString().toStdString());
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            require(bytesOf(anlzOf(spelled, extension)) == spelledOriginal[extension],
                    std::string("14: the .") + extension + " is not written");
        }
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            require(rows.removeTrack(planted) && rows.commit(), "14: the planted row taken away again");
        }
        fs::remove_all(stick.root / "PIONEER" / "USBANLZ" / "P999");
        invalidate();
        std::cout << "case 14 (a row naming an analysis file that was not the track's: Analyse again writes nothing, "
                     "and the summary says why) OK\n";
    }

    // 14b. The same for two tracks of one playlist in one save: the
    //      plural note. A second track imported into "Spelled", and a
    //      row naming another analysis file planted for each track's
    //      file after Analyse again was staged.
    {
        const std::string second = "l spelled.wav";
        writeBeatWav(computer / second, 43, 118.0);
        require(importer.importFiles(pioneer, engine, QVariantList{pathToQString(computer / second)},
                                     QStringLiteral("Spelled"), true),
                "14b: the import starts");
        require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }),
                "14b: the import ends");
        require(saveNow().value("error").toString().isEmpty(), "14b: the import is saved");
        analyseAgain(QStringLiteral("Spelled"), false);
        // Each track's own analysis files copied to a folder no row names.
        const std::vector<std::pair<std::string, std::string>> tracks{{spelled, "P999"}, {second, "P998"}};
        std::vector<std::uint32_t> planted;
        for (const auto &[name, folder] : tracks) {
            const std::string dat = "/PIONEER/USBANLZ/" + folder + "/00000001/ANLZ0000.DAT";
            const fs::path other = stick.root / "PIONEER" / "USBANLZ" / folder / "00000001";
            fs::create_directories(other);
            for (const char *extension : {"DAT", "EXT"}) {
                fs::copy_file(anlzOf(name, extension), other / (std::string("ANLZ0000.") + extension),
                              fs::copy_options::overwrite_existing);
            }
            const std::string stored = [&] {
                const auto id = static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId));
                for (const auto &[rowId, path] : infrastructure::rekordbox::PdbRowWriter(pdbFile).trackFilePaths()) {
                    if (rowId == id) {
                        return path;
                    }
                }
                require(false, "14b: " + name + "'s stored path");
                return std::string();
            }();
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            const std::string head = "/Contents/Planted";
            infrastructure::rekordbox::PdbRowWriter::NewTrack track;
            track.pathOnStick = head + std::string(stored.size() - head.size() - 1 - name.size(), 'x') + "/" + name;
            track.title = "planted";
            track.analyzePath = dat;
            track.date = "2026-11-29";
            const std::uint32_t row = rows.addTrack(track);
            std::string refusal;
            require(rows.setTrackFilePath(row, name, stored, &refusal), "14b: the row planted: " + refusal);
            require(rows.commit(), "14b: export.pdb written");
            planted.push_back(row);
        }
        std::map<std::string, std::map<std::string, std::string>> before;
        for (const auto &[name, folder] : tracks) {
            (void)folder;
            for (const char *extension : {"DAT", "EXT", "2EX"}) {
                before[name][extension] = bytesOf(anlzOf(name, extension));
            }
        }
        const QVariantMap summary = saveNow();
        require(summary.value("error").toString().isEmpty(), "14b: the save lands");
        require(summary.value("notes").toString().contains(
                    QStringLiteral("2 tracks were not analysed again: each has a row in rekordbox that now names an "
                                   "analysis file that was not its own when it was analysed")),
                "14b: the plural summary says why: " + summary.value("notes").toString().toStdString());
        for (const auto &[name, folder] : tracks) {
            (void)folder;
            for (const char *extension : {"DAT", "EXT", "2EX"}) {
                require(bytesOf(anlzOf(name, extension)) == before[name][extension],
                        std::string("14b: the .") + extension + " of " + name + " is not written");
            }
        }
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            for (const std::uint32_t row : planted) {
                require(rows.removeTrack(row), "14b: the planted row taken away again");
            }
            require(rows.commit(), "14b: export.pdb written");
        }
        fs::remove_all(stick.root / "PIONEER" / "USBANLZ" / "P999");
        fs::remove_all(stick.root / "PIONEER" / "USBANLZ" / "P998");
        invalidate();
        std::cout << "case 14b (two tracks with a row naming another analysis file: the plural note) OK\n";
    }

    // 15. Restore of a track whose Engine row keeps Seabass's grid (nothing
    //     of the player's analysis kept for it): rekordbox's analysis back,
    //     the ledger entry kept for Engine, and what was said of its audio
    //     kept with it: Engine's grid is still the one made from that
    //     decode.
    {
        writeBeatWav(computer / "k five.wav", 40, 120.0);
        require(importer.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "k five.wav")},
                                     QStringLiteral("Partial"), true),
                "15: the import starts");
        require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }),
                "15: the import ends");
        require(saveNow().value("error").toString().isEmpty(), "15: the import is saved");
        // Made rekordbox's, as k one is above.
        const std::string name = "k five.wav";
        writeBeatWav(onStick / name, 40, 120.0, 0.28);
        for (const char *extension : {"DAT", "EXT"}) {
            AnlzFile file = AnlzFile::readRaw(pathToUtf8(anlzOf(name, extension)));
            touchWaveforms(file);
            file.writeRaw(pathToUtf8(anlzOf(name, extension)));
        }
        fs::remove(anlzOf(name, "2EX"));
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            rows.setTrackTempoAndKey(static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId)), 119.5, "");
            require(rows.commit(), "15: export.pdb takes rekordbox's tempo");
        }
        infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
            .setTempoAndKeyForPath(pathToUtf8(onStick / name), 119.5, "");
        {
            local::AnalysisLedger without = ledger();
            without.erase(keyOf(name));
            std::string error;
            require(local::writeAnalysisLedger(stick.root, without, [](const std::string &) {}, &error), error);
            local::BeatGridLedger lines = gridLedger();
            lines.erase(keyOf(name));
            require(local::writeBeatGridLedger(stick.root, lines, &error), error);
        }
        invalidate();
        require(analyseAgain(QStringLiteral("Partial"), false).value("analysed").toInt() == 1, "15: analysed again");
        require(saveNow().value("error").toString().isEmpty(), "15: Analyse again is saved");
        require(fs::exists(keptFile(name)) && fs::exists(keptEngineFile(name)), "15: both originals kept");
        // Nothing of the player's kept: Engine keeps Seabass's grid. And
        // something said of the audio, as a damaged file's analysis would.
        fs::remove(keptEngineFile(name));
        {
            local::AnalysisLedger said = ledger();
            require(said.count(keyOf(name)) == 1 && !said.at(keyOf(name)).engineGrid.empty(),
                    "15: the ledger has the track, Engine's grid Seabass's");
            said.at(keyOf(name)).damagedAudio = "d1000";
            std::string error;
            require(local::writeAnalysisLedger(stick.root, said, [](const std::string &) {}, &error), error);
        }
        restore(QStringLiteral("Partial"));
        require(saveNow().value("error").toString().isEmpty(), "15: the restore is saved");
        const local::AnalysisLedger after = ledger();
        require(after.count(keyOf(name)) == 1, "15: the entry stays, for Engine's grid");
        const local::AnalysisLedgerEntry &entry = after.at(keyOf(name));
        require(entry.rekordboxGrid.empty() && !entry.engineGrid.empty(),
                "15: rekordbox's grid no longer Seabass's, Engine's still");
        require(entry.damagedAudio == "d1000", "15: what was said of the audio kept, got " + entry.damagedAudio);
        // And the details say it for Engine's row, which holds that grid,
        // and not for rekordbox's, which has its own back.
        const std::string onStickFile = pathToUtf8(onStick / name);
        require(damagedAudioRemarkOf("engine", engine.toStdString(), onStickFile)
                    == "Audio damaged at 0:01: the beat grid after it may be off.",
                "15: said in Engine's details: \"" + damagedAudioRemarkOf("engine", engine.toStdString(), onStickFile) + "\"");
        require(damagedAudioRemarkOf("rekordbox", pioneer.toStdString(), onStickFile).empty(),
                "15: nothing said in rekordbox's details");
        std::cout << "case 15 (a restore that leaves Engine Seabass's grid: the entry stays, the remark on the "
                     "audio with it) OK\n";
    }

    // 16. A file whose DeviceLibrary row and a OneLibrary row with analysis
    //     files of its own hold the cues: Analyse again with the cues.
    {
        const std::string name = "k one.wav";
        // rekordbox's analysis back, as the setup made it: Analyse again
        // has a grid to change and the cue to move.
        std::ofstream(anlzOf(name, "DAT"), std::ios::binary | std::ios::trunc) << original[name]["DAT"];
        std::ofstream(anlzOf(name, "EXT"), std::ios::binary | std::ios::trunc) << original[name]["EXT"];
        fs::remove(anlzOf(name, "2EX"));
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            rows.setTrackTempoAndKey(static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId)), 119.5, "");
            require(rows.commit(), "16: export.pdb takes rekordbox's tempo");
        }
        infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
            .setTempoAndKeyForPath(pathToUtf8(onStick / name), 119.5, "");
        {
            local::AnalysisLedger without = ledger();
            without.erase(keyOf(name));
            std::string error;
            require(local::writeAnalysisLedger(stick.root, without, [](const std::string &) {}, &error), error);
            local::BeatGridLedger lines = gridLedger();
            lines.erase(keyOf(name));
            require(local::writeBeatGridLedger(stick.root, lines, &error), error);
        }
        const auto rows = testing::giveOneLibraryItsOwnAnalysisApart(pathToUtf8(stick.root), pdbRow(name).sourceId, false);
        require(rows && !rows->own.empty(), "16: OneLibrary's row given files of its own");
        invalidate();
        const auto ownBefore = testing::oneLibraryRowWithCuesApart(pathToUtf8(stick.root), rows->own);
        require(ownBefore && !ownBefore->cues.empty(), "16: OneLibrary's row holds the cues");
        const double deviceBefore = hotCueOf(pdbRow(name));
        const double ownCueBefore = hotCueOf(*ownBefore);
        // 16c. Skipped after Analyse again planned the cue move: what it
        // kept of rekordbox's analysis cannot be read. No line, the record
        // byte for byte as it was.
        {
            const fs::path kept = keptFile(name);
            const bool had = fs::exists(kept);
            const std::string keptBytes = had ? bytesOf(kept) : std::string();
            fs::create_directories(kept.parent_path());
            { std::ofstream(kept, std::ios::binary | std::ios::trunc) << "not a kept analysis\n"; }
            const std::string recordBefore = originsBytes(name);
            const std::size_t logBefore = logText().size();
            analyseAgain(QStringLiteral("Kept"), true);
            const QVariantMap skipped = saveNow();
            invalidate();
            require(skipped.value("error").toString().isEmpty(), "16c: the save lands");
            require(logText().substr(logBefore).find("cannot be read") != std::string::npos,
                    "16c: Analyse again left the track alone for the kept analysis it cannot read");
            require(std::abs(hotCueOf(pdbRow(name)) - deviceBefore) < 1.0, "16c: the cue is not moved");
            require(originsBytes(name) == recordBefore, "16c: the cue origins byte for byte as they were");
            if (had) {
                std::ofstream(kept, std::ios::binary | std::ios::trunc) << keptBytes;
            } else {
                fs::remove(kept);
            }
            invalidate();
            std::cout << "case 16c (a skip after the cue move was planned leaves the cue origins as they were) OK\n";
        }
        analyseAgain(QStringLiteral("Kept"), true);
        const QVariantMap summary = saveNow();
        invalidate();
        require(summary.value("error").toString().isEmpty(), "16: Analyse again is saved");
        const auto ownAfter = testing::oneLibraryRowWithCuesApart(pathToUtf8(stick.root), rows->own);
        const double deviceAfter = hotCueOf(pdbRow(name));
        require(std::abs(deviceAfter - deviceBefore) > 20.0, "16: DeviceLibrary's cue moved");
        require(ownAfter && std::abs(hotCueOf(*ownAfter) - deviceAfter) < 1.0,
                "16: the OneLibrary row with files of its own moved with it");
        const auto record = originsOf(name);
        require(record.status == local::CueOriginsLookup::Status::Found, "16: the record reads");
        const std::string ownLibrary = "onelibrary:" + application::normalizedPathKey(ownBefore->analysisFile.substr(1));
        int ownLines = 0;
        for (const auto &line : record.record.cues) {
            std::cerr << "  16: " << line.library << " pad " << line.origin.hotCueNumber << " at "
                      << line.origin.positionMs << ", last " << line.lastMs << " by " << line.movedBy << std::endl;
            if (line.library == ownLibrary && line.origin.kind == domain::CuePoint::Kind::Hot
                && line.origin.hotCueNumber == 1) {
                ++ownLines;
                require(std::abs(line.origin.positionMs - ownCueBefore) < 1.0
                            && std::abs(line.lastMs - hotCueOf(*ownAfter)) < 1.0 && line.movedBy == "analyse-again",
                        "16: its line holds where its cue was and where it went");
            }
        }
        require(ownLines == 1, "16: one line of the OneLibrary row's own (" + ownLibrary + ")");
        std::cout << "case 16 (a OneLibrary row with files of its own moves with DeviceLibrary's and gets lines of its own) OK\n";

        // 16b. Restore original analysis with the cues: the OneLibrary
        // row's line follows its cue back.
        restore(QStringLiteral("Kept"));
        require(restorer.setMoveCuesBack(changeIdOf(name), true), "16b: the switch is set");
        require(saveNow().value("error").toString().isEmpty(), "16b: the restore is saved");
        invalidate();
        const auto ownBack = testing::oneLibraryRowWithCuesApart(pathToUtf8(stick.root), rows->own);
        require(ownBack && saidOf(*ownBack) == djSaid && saidOf(pdbRow(name)) == djSaid,
                "16b: both rows' cues with their names and colours: " + (ownBack ? saidOf(*ownBack) : std::string("unread")));
        std::cerr << "  16b: DeviceLibrary " << hotCueOf(pdbRow(name)) << ", OneLibrary own "
                  << (ownBack ? hotCueOf(*ownBack) : -1.0) << ", Engine " << hotCueOf(engineRow(name)) << std::endl;
        require(std::abs(hotCueOf(pdbRow(name)) - deviceBefore) < 1.0, "16b: DeviceLibrary's cue back");
        require(ownBack && std::abs(hotCueOf(*ownBack) - ownCueBefore) < 1.0, "16b: the OneLibrary row's cue back");
        int back = 0;
        for (const auto &line : originsOf(name).record.cues) {
            std::cerr << "  16b: " << line.library << " pad " << line.origin.hotCueNumber << " at "
                      << line.origin.positionMs << ", last " << line.lastMs << " by " << line.movedBy << " then "
                      << line.lastBy << std::endl;
            if (line.library == ownLibrary && line.origin.hotCueNumber == 1) {
                back += std::abs(line.lastMs - line.origin.positionMs) < 1.0 && line.lastBy == "restore-analysis" ? 1 : 0;
            }
        }
        require(back == 1, "16b: the OneLibrary row's line: its last place its first again, by the restore");
        std::cout << "case 16b (the restore brings the OneLibrary row's line back with its cue) OK\n";
    }

    // 11. A stick that goes takes its counts along, told by the
    // registry's MediaController of the moment, never by one it replaced.
    // Last, since it leaves the stick marked gone.
    {
        const QString libraryId = registry->libraryIdForPath(pioneer);
        const auto known = [&] { return restorer.cachedKeptCount(pioneer, engine, QStringLiteral("Kept")) >= 0; };
        seabass::gui::MediaController first;
        seabass::gui::MediaController second;
        registry->setMediaController(&first);
        keptCount(QStringLiteral("Kept"));
        require(known(), "11: the count is cached");
        emit first.stickRemoved(libraryId, QStringLiteral("STICK"));
        require(!known(), "11: the stick's removal forgets its count");

        registry->setMediaController(&second);
        keptCount(QStringLiteral("Kept"));
        require(known(), "11: counted again");
        emit first.stickRemoved(libraryId, QStringLiteral("STICK"));
        require(known(), "11: the replaced controller is no longer followed");
        emit second.stickRemoved(libraryId, QStringLiteral("STICK"));
        require(!known(), "11: the new controller is followed");
        registry->setMediaController(nullptr);
        std::cout << "case 11 (a removed stick takes its counts along) OK\n";
    }

    std::cout << "original_analysis_restore_test: all cases passed\n";
    // Ended as the app ends (endProcess()): a warm a save started, a
    // prepare or a view's read could still run when main returned, and the
    // exit handlers and static destructors freed the caches under it
    // (#182: mekka's cores). Waited for within its two seconds, else _Exit.
    return seabass::gui::endProcess(0);
}
