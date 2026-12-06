// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Metadata Restore's beat grids and waveforms as a staged change (#149):
// RestoreBackedUpAnalysisChange through the save loop and Undo Last Save,
// on a copy of the cue-offsets stick (rekordbox's own analysis files with
// their detailed waveforms, a Prime 4's Engine analysis, the audio files):
//
//   restore_backed_up_analysis_change_test <tests/fixtures/cue-offsets/stick>
//
// The track is beats-C-badcrc-44100.mp3 (Engine row 91, an MP3 whose
// lead-in is 51.179 ms). Its analysis in all three libraries is backed
// up, then replaced as Analyse again replaces it (another track's grid
// and waveforms; Engine's row given another row's columns), the analysis
// ledger and the beat grid ledger naming the replacements as Seabass's.
//
// 1. Restored in one save: every library's grid is the backup's again,
//    the rows' tempo (which follows the grid) is the backup's, and both
//    ledgers let go of the grids that are not Seabass's any more. Undo
//    Last Save puts back every byte: the analysis files, export.pdb,
//    exportLibrary.db, m.db and the ledgers.
// 2. A row whose tempo was set by hand since (not its grid's) keeps it.
// 3. The backup taken while Engine's row carried the mark of Engine's
//    rekordbox import (#50), the mark gone since: the grid goes back
//    moved onto Engine's timeline by the file's 51.179 ms. With the mark
//    still on, it goes as it is and the mark stays.
// 4. The audio file another size than when the backup was taken: refused,
//    nothing written.

#include <QString>

#include <cassert>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/scan_library.hpp"
#include "engine_change_fixture.hpp"
#include "fixture_copy.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/restore_backed_up_analysis_change.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "scratch_path.hpp"

using namespace seabass;
namespace fs = std::filesystem;
namespace local = infrastructure::local;
using gui::RestoreBackedUpAnalysisChange;
using infrastructure::rekordbox::AnlzFile;
using testing::fileBytes;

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

const char *const Extensions[] = {"DAT", "EXT", "2EX"};
const std::string Audio = "/Contents/UnknownArtist/UnknownAlbum/beats-C-badcrc-44100.mp3";
const std::string OtherAudio = "/Contents/UnknownArtist/UnknownAlbum/beats-B-noencoder-44100.mp3";
constexpr std::int64_t EngineRow = 91;
constexpr std::int64_t OtherEngineRow = 92;
constexpr double LeadInMs = 51.179;

struct Stick
{
    fs::path root, pioneer, engine, db;
    std::string audio;
    QString pioneerPath() const { return gui::pathToQString(pioneer); }
    QString enginePath() const { return gui::pathToQString(engine); }
};

Stick makeStick(const fs::path &fixture)
{
    Stick s;
    s.root = testing::scratchRoot() / "seabass_149_restore_change";
    fs::remove_all(s.root);
    fs::create_directories(s.root);
    s.pioneer = s.root / "PIONEER";
    s.engine = s.root / "Engine Library";
    std::error_code ec;
    testing::copyPioneerFixture(fixture / "PIONEER", s.pioneer, ec);
    assert(!ec);
    fs::copy(fixture / "Engine Library", s.engine, fs::copy_options::recursive, ec);
    assert(!ec);
    fs::copy(fixture / "Contents", s.root / "Contents", fs::copy_options::recursive, ec);
    assert(!ec);
    s.db = s.engine / "Database2" / "m.db";
    s.audio = pathToUtf8(s.root / pathFromUtf8(Audio.substr(1)));
    return s;
}

std::optional<domain::Track> rowOf(std::vector<domain::Track> rows, const std::string &stickPath)
{
    for (const auto &row : rows) {
        const std::string path = row.filePath;
        if (path.size() >= stickPath.size() && path.compare(path.size() - stickPath.size(), stickPath.size(), stickPath) == 0) {
            return row;
        }
    }
    return std::nullopt;
}

fs::path setFile(const Stick &s, const std::string &analyzePath, const std::string &extension)
{
    return local::anlzSetFile(s.pioneer, analyzePath, extension);
}

std::map<std::string, std::optional<std::string>> setOnStick(const Stick &s, const std::string &analyzePath)
{
    std::map<std::string, std::optional<std::string>> files;
    for (const char *extension : Extensions) {
        const fs::path path = setFile(s, analyzePath, extension);
        files[extension] = fs::exists(path) ? std::optional<std::string>(fileBytes(path)) : std::nullopt;
    }
    return files;
}

std::string gridOfSet(const Stick &s, const std::string &analyzePath)
{
    return infrastructure::rekordbox::pqtzGridFingerprint(AnlzFile::readRaw(pathToUtf8(setFile(s, analyzePath, "DAT"))));
}

// Every beat of the .DAT's grid `ms` later: the click tracks' grids are
// the same in rekordbox (one click every 0.5 s from 1.000 s), so the
// replacement is made to differ.
void shiftGrid(const Stick &s, const std::string &analyzePath, std::uint32_t ms)
{
    const fs::path path = setFile(s, analyzePath, "DAT");
    AnlzFile file = AnlzFile::readRaw(pathToUtf8(path));
    for (auto &section : file.sections) {
        if (section.fourcc != 0x5051545a) {  // "PQTZ"
            continue;
        }
        auto &raw = section.rawBytes;
        const auto be32 = [&](std::size_t at) {
            return std::uint32_t(std::uint8_t(raw[at])) << 24 | std::uint32_t(std::uint8_t(raw[at + 1])) << 16
                   | std::uint32_t(std::uint8_t(raw[at + 2])) << 8 | std::uint32_t(std::uint8_t(raw[at + 3]));
        };
        const std::uint32_t header = be32(4);
        const std::uint32_t beats = be32(20);
        for (std::uint32_t i = 0; i < beats; ++i) {
            const std::size_t at = header + i * 8 + 4;
            const std::uint32_t time = be32(at) + ms;
            for (int b = 0; b < 4; ++b) {
                raw[at + b] = static_cast<char>((time >> (24 - 8 * b)) & 0xff);
            }
        }
    }
    file.writeRaw(pathToUtf8(path));
}

// What Analyse again leaves: `from`'s grid and waveforms, the cue lists
// as they were.
void replaceSet(const Stick &s, const std::string &analyzePath, const std::string &from)
{
    for (const char *extension : Extensions) {
        const fs::path target = setFile(s, analyzePath, extension);
        const fs::path source = setFile(s, from, extension);
        if (fs::exists(target) && fs::exists(source)) {
            infrastructure::rekordbox::mergeAnlzAnalysis(AnlzFile::readRaw(pathToUtf8(target)),
                                                         AnlzFile::readRaw(pathToUtf8(source)), false)
                .writeRaw(pathToUtf8(target));
        }
    }
}

std::uint32_t pdbTempo(const Stick &s, std::uint32_t row)
{
    const infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.pioneer / "rekordbox" / "export.pdb"));
    const auto now = pdb.trackTempoAndKeyId(row);
    return now ? now->tempo : 0;
}

void setPdbTempo(const Stick &s, std::uint32_t row, std::uint32_t tempo)
{
    infrastructure::rekordbox::PdbRowWriter pdb(pathToUtf8(s.pioneer / "rekordbox" / "export.pdb"));
    pdb.putBackTrackTempoAndKey(row, {tempo, infrastructure::rekordbox::PdbRowWriter::TrackTempoAndKeyPutBack::Key::Leave, {}});
    assert(pdb.commit());
}

std::optional<std::int64_t> oneLibraryTempo(const Stick &s)
{
    infrastructure::onelibrary::OneLibraryReader reader(pathToUtf8(s.pioneer));
    const auto row = rowOf(application::ScanLibrary(reader).execute(), Audio);
    return row ? std::optional<std::int64_t>(std::llround(row->bpm * 100.0)) : std::nullopt;
}

application::EngineAnalysisColumns engineColumns(const Stick &s, std::int64_t id)
{
    std::string error;
    const auto row = infrastructure::engine::readEngineAnalysisRow(pathToUtf8(s.db), id, &error);
    assert(row);
    return row->columns;
}

std::string markOf(const Stick &s)
{
    const auto rows = testing::sqlRows(pathToUtf8(s.db), "SELECT thirdPartySourceId FROM PerformanceData WHERE trackId = "
                                                             + std::to_string(EngineRow));
    return rows.empty() ? "<none>" : rows[0][0];
}

struct Snapshot
{
    std::map<std::string, std::optional<std::string>> rekordboxSet, oneLibrarySet;
    std::string pdb, oneLibrary;
    testing::DatabaseDump engine;
    std::optional<std::string> analysisLedger, gridLedger;
};

std::optional<std::string> bytesIfThere(const fs::path &path)
{
    return fs::exists(path) ? std::optional<std::string>(fileBytes(path)) : std::nullopt;
}

Snapshot snapshot(const Stick &s, const std::string &rbPath, const std::string &olPath)
{
    Snapshot snap;
    snap.rekordboxSet = setOnStick(s, rbPath);
    snap.oneLibrarySet = setOnStick(s, olPath);
    snap.pdb = fileBytes(s.pioneer / "rekordbox" / "export.pdb");
    snap.oneLibrary = fileBytes(s.pioneer / "rekordbox" / "exportLibrary.db");
    snap.engine = testing::dumpDatabase(pathToUtf8(s.db));
    snap.analysisLedger = bytesIfThere(pathFromUtf8(gui::analysisLedgerBackupTarget(pathToUtf8(s.root), "t")->file));
    snap.gridLedger = bytesIfThere(pathFromUtf8(gui::beatGridLedgerFileOf(pathToUtf8(s.root))));
    return snap;
}

bool same(const Snapshot &a, const Snapshot &b, const std::string &what)
{
    bool ok = true;
    const auto one = [&](bool equal, const std::string &part) {
        if (!equal) {
            std::cerr << "  " << what << ": " << part << " differs" << std::endl;
            ok = false;
        }
    };
    one(a.rekordboxSet == b.rekordboxSet, "the rekordbox set");
    one(a.oneLibrarySet == b.oneLibrarySet, "the OneLibrary set");
    one(a.pdb == b.pdb, "export.pdb");
    one(a.oneLibrary == b.oneLibrary, "exportLibrary.db");
    // Information's import counter aside: every save that writes
    // export.pdb levels it with export.pdb, the Undo's too
    // (add_engine_track_change_test.cpp says why).
    auto diffs = testing::differences(a.engine, b.engine);
    std::erase_if(diffs, [](const auto &d) { return d.table == "Information"; });
    testing::printDifferences(diffs);
    one(diffs.empty(), "m.db");
    one(a.analysisLedger == b.analysisLedger, "the analysis ledger");
    one(a.gridLedger == b.gridLedger, "the beat grid ledger");
    return ok;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: restore_backed_up_analysis_change_test <tests/fixtures/cue-offsets/stick>\n";
        return 2;
    }
    const Stick s = makeStick(pathFromUtf8(argv[1]));
    const QString stickRoot = gui::pathToQString(s.root);

    infrastructure::rekordbox::KaitaiRekordboxReader rbReader(pathToUtf8(s.pioneer));
    infrastructure::onelibrary::OneLibraryReader olReader(pathToUtf8(s.pioneer));
    const auto rbTrack = rowOf(application::ScanLibrary(rbReader).execute(), Audio);
    const auto rbOther = rowOf(application::ScanLibrary(rbReader).execute(), OtherAudio);
    const auto olTrack = rowOf(application::ScanLibrary(olReader).execute(), Audio);
    if (!rbTrack || !rbOther || !olTrack || rbTrack->analysisFile.empty() || olTrack->analysisFile.empty()) {
        std::cerr << "FAILED: the fixture's rows for the click track" << std::endl;
        return 1;
    }
    const std::string rbPath = rbTrack->analysisFile;
    const std::string olPath = olTrack->analysisFile;
    const auto rbRow = static_cast<std::uint32_t>(std::stoul(rbTrack->sourceId));
    const std::uint64_t audioBytes = fs::file_size(pathFromUtf8(s.audio));

    // The backup, as a run takes it; the tempo kept made to differ from the
    // row's now, so its going back can be seen.
    std::string error;
    auto rb = local::readAnlzAnalysisForBackup(s.pioneer, "rekordbox", rbPath, audioBytes, &error);
    auto ol = local::readAnlzAnalysisForBackup(s.pioneer, "onelibrary", olPath, audioBytes, &error);
    auto eng = local::readEngineAnalysisForBackup(s.engine, EngineRow, audioBytes, &error);
    assert(rb && ol && eng && rb->anlzFiles.count("EXT") && !eng->engineOnRekordboxTimeline);
    rb->rowTempo = 11950;
    ol->rowTempo = 11950;
    const std::string rbGrid = gridOfSet(s, rbPath);
    const application::EngineAnalysisColumns engineOriginal = engineColumns(s, EngineRow);
    check(pdbTempo(s, rbRow) == 12000 && oneLibraryTempo(s) == 12000, "the rows' tempo is their grid's, 120");

    // Analyse again, as far as the stick shows it.
    const auto analyseAgain = [&]() {
        replaceSet(s, rbPath, rbOther->analysisFile);
        shiftGrid(s, rbPath, 20);
        if (olPath != rbPath) {
            replaceSet(s, olPath, rbOther->analysisFile);
            shiftGrid(s, olPath, 20);
        }
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow,
                                                                 engineColumns(s, OtherEngineRow), &error),
              "Engine's row given another analysis " + error);
    };
    analyseAgain();
    const std::string replacedGrid = gridOfSet(s, rbPath);
    check(replacedGrid != rbGrid, "the rekordbox grid was replaced");
    // The ledgers name the replacements as Seabass's.
    const std::string key = gui::analysisLedgerKeyOf(s.audio, pathToUtf8(s.root));
    const std::string engineReplaced = [&] {
        infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(s.engine));
        return writer.gridFingerprintOf(std::to_string(EngineRow));
    }();
    {
        local::AnalysisLedgerEntry entry;
        entry.pathKey = key;
        entry.fileSize = audioBytes;
        entry.fileMtimeUnix = 1764160000;
        entry.inputRevision = 1;
        entry.gridRevision = 1;
        entry.keyRevision = 1;
        entry.waveformRevision = 1;
        entry.libraryVersion = "1.1.0";
        entry.tempoMin = "70.00";
        entry.tempoMax = "180.00";
        entry.rekordboxGrid = replacedGrid;
        entry.engineGrid = engineReplaced;
        entry.analysedAtUnix = 1764163600;
        check(local::writeAnalysisLedger(s.root, {{key, entry}}, [](const std::string &) {}, &error),
              "the analysis ledger written " + error);
        check(local::writeBeatGridLedger(s.root, {{key, engineReplaced}}, &error), "the beat grid ledger written " + error);
    }

    const auto makeChange = [&](const local::BackedUpAnalysis &engine) {
        return std::make_shared<RestoreBackedUpAnalysisChange>(
            s.audio, Audio, stickRoot, s.pioneerPath(), s.enginePath(),
            std::vector<RestoreBackedUpAnalysisChange::Analysis>{{*rb, rbPath}, {*ol, olPath}, {engine, {}}},
            std::vector<std::int64_t>{EngineRow}, QStringLiteral("Click"));
    };
    const auto applied = [](const gui::SaveLoopResult &r, const QString &id) {
        return r.appliedIds.contains(id) && !r.skippedIds.contains(id) && r.error.isEmpty();
    };

    // 1. The restore, and Undo.
    {
        const Snapshot before = snapshot(s, rbPath, olPath);
        const auto change = makeChange(*eng);
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "1: the restore is applied: " + saved.error.toStdString());
        check(gridOfSet(s, rbPath) == rbGrid, "1: rekordbox's grid is the backup's");
        for (const auto &[extension, bytes] : setOnStick(s, rbPath)) {
            const auto kept = rb->anlzFiles.find(extension);
            check(bytes && kept != rb->anlzFiles.end()
                      && AnlzFile::fromBytes(*bytes, "a").toBytes().size() == kept->second.size(),
                  "1: the ." + extension + " is back");
        }
        check(pdbTempo(s, rbRow) == 11950, "1: export.pdb's row has the kept tempo");
        check(oneLibraryTempo(s) == 11950, "1: exportLibrary.db's row has the kept tempo");
        check(engineColumns(s, EngineRow).beatData == engineOriginal.beatData, "1: Engine's grid is the backup's");
        const auto ledger = local::readAnalysisLedger(s.root, &error);
        check(!ledger.count(key), "1: the analysis ledger lets go of the track: no library holds Seabass's grid");
        check(!local::readBeatGridLedger(s.root, &error).count(key), "1: and so does the beat grid ledger");

        const auto undone = testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        check(undone.error.isEmpty(), "1: Undo Last Save runs: " + undone.error.toStdString());
        check(same(before, snapshot(s, rbPath, olPath), "1 undone"), "1: Undo puts back every byte");
    }

    // 2. A tempo the DJ set by hand since stays.
    {
        setPdbTempo(s, rbRow, 12345);
        const auto change = makeChange(*eng);
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "2: the restore is applied");
        check(pdbTempo(s, rbRow) == 12345, "2: export.pdb's row keeps the tempo set by hand");
        check(oneLibraryTempo(s) == 11950, "2: exportLibrary.db's row, following its grid, has the kept tempo");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        setPdbTempo(s, rbRow, 12000);
    }

    // 3. The rekordbox-import mark (#50).
    {
        // The backup taken from the row as Engine's import left it.
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE PerformanceData SET thirdPartySourceId = 1 WHERE trackId = 91; "
                                                 "UPDATE PerformanceData SET beatData = (SELECT beatData FROM PerformanceData "
                                                 "WHERE trackId = 92) WHERE trackId = 91;"),
              "3: Engine's row marked");
        // The grid it had, on rekordbox's timeline: the original's columns.
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow, engineOriginal, &error),
              "3: the row's analysis as the import left it");
        const auto marked = local::readEngineAnalysisForBackup(s.engine, EngineRow, audioBytes, &error);
        check(marked && marked->engineOnRekordboxTimeline, "3: the backup says the grid is on rekordbox's timeline");
        // The player loaded it since: the mark gone. Then Analyse again.
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE PerformanceData SET thirdPartySourceId = NULL WHERE trackId = 91;"),
              "3: the mark gone");
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow,
                                                                 engineColumns(s, OtherEngineRow), &error),
              "3: replaced");
        const auto change = makeChange(*marked);
        auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "3: the restore onto the unmarked row is applied: " + saved.error.toStdString());
        const auto kept = infrastructure::engine::beatGridOfColumns(engineOriginal).beats;
        const auto now = infrastructure::engine::beatGridOfColumns(engineColumns(s, EngineRow)).beats;
        // A beat the move takes before the file's start is not read back:
        // the kept beats from the first one past the shift are compared.
        std::size_t dropped = 0;
        while (dropped < kept.size() && kept[dropped].timeMs < LeadInMs) {
            ++dropped;
        }
        bool moved = now.size() >= 8 && kept.size() >= dropped + 8;
        for (std::size_t i = 0; moved && i < now.size() && i + dropped < kept.size(); ++i) {
            moved = std::abs((kept[i + dropped].timeMs - now[i].timeMs) - LeadInMs) < 0.05;
        }
        check(moved, "3: the grid goes back moved onto Engine's timeline by the file's 51.179 ms (first beat "
                         + (kept.empty() || now.empty() ? std::string("none")
                                                        : std::to_string(kept[0].timeMs) + " kept, "
                                                              + std::to_string(now[0].timeMs) + " now")
                         + ")");
        check(markOf(s) == "<null>", "3: the row stays unmarked");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());

        // The mark still on: as it is, the mark kept.
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE PerformanceData SET thirdPartySourceId = 1 WHERE trackId = 91;"),
              "3: marked again");
        const auto change2 = makeChange(*marked);
        saved = testing::saveChanges({change2}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change2->id()), "3: the restore onto the marked row is applied");
        check(engineColumns(s, EngineRow).beatData == engineOriginal.beatData && markOf(s) == "1",
              "3: onto a marked row the grid goes as it is, the mark left on");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE PerformanceData SET thirdPartySourceId = NULL WHERE trackId = 91;"),
              "3: unmarked");
    }

    // 4. Another encoding of the audio: refused, nothing written.
    {
        const std::string audio = fileBytes(pathFromUtf8(s.audio));
        std::ofstream(pathFromUtf8(s.audio), std::ios::binary | std::ios::app) << '\0';
        const Snapshot before = snapshot(s, rbPath, olPath);
        const auto change = makeChange(*eng);
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(saved.skippedIds.contains(change->id()), "4: an audio file of another size is refused");
        check(same(before, snapshot(s, rbPath, olPath), "4"), "4: and nothing is written");
        std::ofstream(pathFromUtf8(s.audio), std::ios::binary | std::ios::trunc) << audio;
    }

    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "restore_backed_up_analysis_change_test: all cases passed" << std::endl;
    return 0;
}
