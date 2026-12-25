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
//    rekordbox import (#50), the mark gone since: the grid goes back as
//    kept, not moved (a marked row's beatData is on Engine's timeline
//    already: the player never rewrites it, 2026-11-22), the row unmarked.
//    And a grid kept from an unmarked row onto a row that carries the mark
//    and a hot cue: the grid as kept, the hot cue moved onto Engine's
//    timeline by the file's 51.179 ms and the mark taken off, as every
//    grid write does.
// 4. The audio file another size than when the backup was taken: refused,
//    nothing written.
// 5. Engine's bpm and key: set by hand since (bpm not its bpmAnalyzed, key
//    not its analysis record's), they stay; following the analysis, the
//    kept ones go on.
// 6. Engine's overview file (Database2/OverviewData/<uuid>/91.rgb): put
//    back with the columns, and Undo Last Save puts back its bytes.
// 7. The analysis ledger keeps a library's line where the grid put back
//    is the one it records as Seabass's (recordAnalysisAfterCommit), and
//    lets go of the other's; Undo puts the ledger back.
// 8. A backup taken with the detailed waveforms turned off, onto a stick
//    with its .EXT and .2EX: the .DAT goes back, the .EXT and .2EX stay as
//    the stick has them.
// 9. Engine rows staged that are not the file's rows now (another file's
//    row): refused, nothing written, that row untouched.
// 10. The row's beat grid lock is the row's: a backup taken unlocked goes
//     onto a row locked since, and the lock stays.
// 11. The writer: the overview file written, then the columns refused by
//     the database: the overview file is put back as it was.
// 12. (#453) The backup's grid goes in only where no cue point set on
//     today's grid would end up off its beat (on today's beat up to 20 ms
//     beside it, more than 5 ms further on the backup's); otherwise the
//     whole analysis of the track stays, and the log says why.
//     a. Engine: today's grid a quarter beat after the backup's, a hot cue
//        on today's beat: left as it is.
//     b. rekordbox: today's .DAT grid 20 ms after the backup's (Analyse
//        again's), a hot cue on today's beat (read from the stick's .DAT):
//        left as it is.
//     c. As a, the cue points restored in the same save: the backup's cues
//        are the grid's own, the cue set on today's grid does not stay, so
//        the grid goes in.
//     d. As a, "Restore the grid anyway" for the one cue point: goes in.
//     e. As a, "anyway" for none: one at the save is more, left, said.
//     f. As a, "anyway" answered for today's cue points, then the cues
//        ticked so the page finds the grid goes in: the save is told of no
//        answer, and a cue point on today's beat leaves the grid.
//     The reason in the log is in SEABASS_HAS_RESTORE_OVER_CUES blocks
//     (restore_over_cues_453.hpp).

#include <QString>

#include <djinterop/djinterop.hpp>
#include <djinterop/engine/engine.hpp>
#include <djinterop/engine/v3/beat_data_blob.hpp>
#include <djinterop/engine/v3/track_data_blob.hpp>

#include <cstring>

#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/scan_library.hpp"
#include "domain/metadata_restore.hpp"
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
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#include "restore_over_cues_453.hpp"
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
        // Generic separators: on Windows filePath is native.
        const std::string path = pathToGenericUtf8(pathFromUtf8(row.filePath));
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

// The key of the row's analysis record (trackData), as the player wrote it.
std::int32_t recordKeyOf(const Stick &s)
{
    const std::string &bytes = engineColumns(s, EngineRow).trackData.bytes;
    std::vector<std::byte> blob(bytes.size());
    std::memcpy(blob.data(), bytes.data(), bytes.size());
    return djinterop::engine::v3::track_data_blob::from_blob(blob).key;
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
    std::optional<std::string> analysisLedger, gridLedger, overviewFile;
};

std::optional<std::string> bytesIfThere(const fs::path &path)
{
    return fs::exists(path) ? std::optional<std::string>(fileBytes(path)) : std::nullopt;
}

// Row 91's overview file, where Engine 3.x keeps it.
fs::path overviewFileOf(const Stick &s)
{
    const auto uuid = testing::sqlRows(pathToUtf8(s.db), "SELECT uuid FROM Information");
    assert(!uuid.empty());
    return s.engine / pathFromUtf8(infrastructure::engine::engineOverviewFileRelativePath(uuid[0][0], EngineRow));
}

void writeFile(const fs::path &path, const std::string &bytes)
{
    // Removed first: the copy may share it with the fixture (a hard link).
    std::error_code ec;
    fs::remove(path, ec);
    fs::create_directories(path.parent_path(), ec);
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

// Row 91's first hot cue, in samples; -1 for none.
double hotCueOf(const Stick &s)
{
    auto db = djinterop::engine::load_database(pathToUtf8(s.engine));
    auto track = db.track_by_id(EngineRow);
    assert(track);
    const auto hot = track->hot_cues();
    return !hot.empty() && hot[0] ? hot[0]->sample_offset : -1.0;
}

void setHotCue(const Stick &s, double sampleOffset)
{
    auto db = djinterop::engine::load_database(pathToUtf8(s.engine));
    auto track = db.track_by_id(EngineRow);
    assert(track);
    track->set_hot_cue_at(0, djinterop::hot_cue{"drop", sampleOffset, djinterop::pad_color{0xEA, 0xC5, 0x32, 0xFF}});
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
    snap.overviewFile = bytesIfThere(overviewFileOf(s));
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
    one(a.overviewFile == b.overviewFile, "Engine's overview file");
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

    // 1b. The analyses read from the backup when the save comes to them:
    //     applied the same; one that cannot be read refuses the track and
    //     leaves every byte.
    {
        const Snapshot before = snapshot(s, rbPath, olPath);
        int loads = 0;
        const auto lazy = [&](bool readable) {
            local::BackedUpAnalysis named;
            named.library = rb->library;
            RestoreBackedUpAnalysisChange::Analysis analysis{named, rbPath, {}};
            analysis.load = [&loads, readable, &rb](std::string *why) -> std::optional<local::BackedUpAnalysis> {
                ++loads;
                if (!readable) {
                    *why = "gone";
                    return std::nullopt;
                }
                return *rb;
            };
            return std::make_shared<RestoreBackedUpAnalysisChange>(
                s.audio, Audio, stickRoot, s.pioneerPath(), QString(),
                std::vector<RestoreBackedUpAnalysisChange::Analysis>{analysis}, std::vector<std::int64_t>{},
                QStringLiteral("Click"));
        };
        const auto unreadable = lazy(false);
        const auto refused = testing::saveChanges({unreadable}, s.pioneerPath(), s.enginePath());
        check(loads == 1 && !applied(refused, unreadable->id()), "1b: one that cannot be read is refused");
        check(same(before, snapshot(s, rbPath, olPath), "1b refused"), "1b: and every byte is as it was");
        const auto change = lazy(true);
        check(loads == 1, "1b: nothing is read before the save");
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(loads == 2 && applied(saved, change->id()) && gridOfSet(s, rbPath) == rbGrid,
              "1b: read in the save and put back: " + saved.error.toStdString());
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        check(same(before, snapshot(s, rbPath, olPath), "1b undone"), "1b: Undo puts back every byte");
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
        // The backup taken from the row as Engine's import left it: marked,
        // its grid (as every marked row's) on Engine's timeline.
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE PerformanceData SET thirdPartySourceId = 1 WHERE trackId = 91;"),
              "3: Engine's row marked");
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow, engineOriginal, &error),
              "3: the row's analysis as the import left it");
        const auto marked = local::readEngineAnalysisForBackup(s.engine, EngineRow, audioBytes, &error);
        check(marked && marked->engineOnRekordboxTimeline, "3: the backup says the row carried the mark");
        // The player loaded it since: the mark gone. Then Analyse again.
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE PerformanceData SET thirdPartySourceId = NULL WHERE trackId = 91;"),
              "3: the mark gone");
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow,
                                                                 engineColumns(s, OtherEngineRow), &error),
              "3: replaced");
        const auto change = makeChange(*marked);
        auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "3: the restore onto the unmarked row is applied: " + saved.error.toStdString());
        check(engineColumns(s, EngineRow).beatData == engineOriginal.beatData,
              "3: the grid goes back as kept, its bytes not moved");
        check(markOf(s) == "<null>", "3: the row stays unmarked");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());

        // A grid kept from an unmarked row, onto a row that carries the mark
        // and a hot cue: the grid as kept, the cue moved onto Engine's
        // timeline, the mark off.
        constexpr double Rate = 44100.0;
        const double cueAt = 5.0 * Rate;
        setHotCue(s, cueAt);
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE PerformanceData SET thirdPartySourceId = 1 WHERE trackId = 91;"),
              "3: marked, with a hot cue");
        const Snapshot before = snapshot(s, rbPath, olPath);
        const auto change2 = makeChange(*eng);
        saved = testing::saveChanges({change2}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change2->id()), "3: the restore onto the marked row with a cue is applied: "
                                                 + saved.error.toStdString());
        check(engineColumns(s, EngineRow).beatData == engineOriginal.beatData, "3: the grid goes on as kept");
        check(std::abs(hotCueOf(s) - (cueAt - LeadInMs / 1000.0 * Rate)) < 1.0,
              "3: the hot cue moved onto Engine's timeline by the file's 51.179 ms (at "
                  + std::to_string(hotCueOf(s)) + ", was " + std::to_string(cueAt) + ")");
        check(markOf(s) == "<null>", "3: and the mark taken off");
        const auto undone = testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        check(undone.error.isEmpty() && same(before, snapshot(s, rbPath, olPath), "3 undone"),
              "3: Undo puts the cue, the mark and the grid back");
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

    // 5. Engine's bpm and key (C).
    {
        local::BackedUpAnalysis other = *eng;
        other.engineColumns->bpm = application::EngineSqlValue::ofInteger(119);
        other.engineColumns->bpmAnalyzed = application::EngineSqlValue::ofReal(119.0);
        other.engineColumns->key = application::EngineSqlValue::ofInteger(21);
        const auto rowValues = [&]() {
            const auto columns = engineColumns(s, EngineRow);
            return std::to_string(columns.bpm.integer) + "/" + std::to_string(columns.key.integer);
        };
        // Set by hand since: the row's bpm is not its bpmAnalyzed, its key
        // not its analysis record's.
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE Track SET bpm = 128, key = 5 WHERE id = 91;"),
              "5: bpm and key set by hand");
        auto change = makeChange(other);
        auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "5: the restore is applied: " + saved.error.toStdString());
        check(rowValues() == "128/5", "5: bpm and key set by hand stay (" + rowValues() + ")");
        check(engineColumns(s, EngineRow).bpmAnalyzed == other.engineColumns->bpmAnalyzed,
              "5: the analysed bpm, the analysis's, goes back");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        check(rowValues() == "128/5", "5: undone");
        // Following the analysis: the kept ones go on.
        const std::int32_t recordKey = recordKeyOf(s);
        std::cout << "5: the row's analysis record names key " << recordKey << std::endl;
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE Track SET bpm = 120, key = "
                                                     + (recordKey == 0 ? std::string("NULL") : std::to_string(recordKey))
                                                     + " WHERE id = 91;"),
              "5: bpm and key as the analysis says");
        change = makeChange(other);
        saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "5: the restore is applied");
        check(rowValues() == "119/21", "5: bpm and key that follow the analysis take the kept ones (" + rowValues() + ")");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        // As Seabass writes the two: bpm the whole number of bpmAnalyzed.
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE Track SET bpm = 103, bpmAnalyzed = 102.536 WHERE id = 91;"),
              "5: a bpm that is its bpmAnalyzed rounded");
        change = makeChange(other);
        saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "5: the restore is applied");
        check(rowValues().starts_with("119/"), "5: a rounded bpm follows the analysis too (" + rowValues() + ")");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());
    }

    // 6. Engine's overview file, and its Undo.
    {
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow, engineOriginal, &error),
              "6: the row's own analysis, to back up");
        const fs::path overview = overviewFileOf(s);
        const std::string keptBytes(4096, '\x11');
        writeFile(overview, keptBytes);
        const auto withFile = local::readEngineAnalysisForBackup(s.engine, EngineRow, audioBytes, &error);
        check(withFile && withFile->engineColumns && withFile->engineColumns->overviewFile == keptBytes,
              "6: the backup holds the overview file " + error);
        // Analyse again, the overview file replaced too.
        writeFile(overview, std::string(4096, '\x22'));
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow,
                                                                 engineColumns(s, OtherEngineRow), &error),
              "6: replaced");
        const Snapshot before = snapshot(s, rbPath, olPath);
        const auto change = makeChange(*withFile);
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "6: the restore is applied: " + saved.error.toStdString());
        check(bytesIfThere(overview) == keptBytes, "6: the overview file is the backup's");
        check(engineColumns(s, EngineRow).beatData == engineOriginal.beatData, "6: and the grid");
        const auto undone = testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        check(undone.error.isEmpty(), "6: Undo Last Save runs: " + undone.error.toStdString());
        check(same(before, snapshot(s, rbPath, olPath), "6 undone"), "6: Undo puts back the overview file's bytes");
        std::error_code ec;
        fs::remove(overview, ec);
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow, engineOriginal, &error),
              "6: the row as it was");
    }

    // 7. The analysis ledger keeps the library whose grid goes back as its
    //    own: rekordbox's line names the grid the backup holds.
    {
        analyseAgain();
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
        entry.rekordboxGrid = rbGrid;
        entry.engineGrid = engineReplaced;
        entry.analysedAtUnix = 1764163600;
        check(local::writeAnalysisLedger(s.root, {{key, entry}}, [](const std::string &) {}, &error),
              "7: the analysis ledger written " + error);
        const Snapshot before = snapshot(s, rbPath, olPath);
        const auto change = makeChange(*eng);
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "7: the restore is applied: " + saved.error.toStdString());
        const auto ledger = local::readAnalysisLedger(s.root, &error);
        const auto line = ledger.find(key);
        check(line != ledger.end() && line->second.rekordboxGrid == rbGrid && line->second.engineGrid.empty(),
              "7: the ledger keeps rekordbox's grid as Seabass's and lets go of Engine's");
        const auto undone = testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        check(undone.error.isEmpty() && same(before, snapshot(s, rbPath, olPath), "7 undone"),
              "7: Undo puts the ledger back");
    }

    // 8. Detailed waveforms not kept: the .DAT goes back, the stick's .EXT
    //    and .2EX stay as they are.
    {
        // The backup as a run with them off takes it: the .DAT, the others
        // named as left out (readAnlzAnalysisForBackup(), the analysis
        // test checks that).
        auto datOnly = *rb;
        auto olDatOnly = *ol;
        for (auto *one : {&datOnly, &olDatOnly}) {
            one->anlzFiles.erase("EXT");
            one->anlzFiles.erase("2EX");
            one->partsNotKept = {"EXT", "2EX"};
        }
        const auto stickBefore = setOnStick(s, rbPath);
        const auto change = std::make_shared<RestoreBackedUpAnalysisChange>(
            s.audio, Audio, stickRoot, s.pioneerPath(), s.enginePath(),
            std::vector<RestoreBackedUpAnalysisChange::Analysis>{{datOnly, rbPath}, {olDatOnly, olPath}},
            std::vector<std::int64_t>{EngineRow}, QStringLiteral("Click"));
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "8: the restore is applied: " + saved.error.toStdString());
        const auto after = setOnStick(s, rbPath);
        check(gridOfSet(s, rbPath) == rbGrid, "8: the .DAT's grid is the backup's");
        check(after.at("EXT") == stickBefore.at("EXT") && after.at("2EX") == stickBefore.at("2EX"),
              "8: the .EXT and .2EX are as the stick had them");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());
    }

    // 9. Engine rows staged that are not the file's (another file's row).
    {
        analyseAgain();
        const Snapshot before = snapshot(s, rbPath, olPath);
        const auto change = std::make_shared<RestoreBackedUpAnalysisChange>(
            s.audio, Audio, stickRoot, s.pioneerPath(), s.enginePath(),
            std::vector<RestoreBackedUpAnalysisChange::Analysis>{{*rb, rbPath}, {*ol, olPath}, {*eng, {}}},
            std::vector<std::int64_t>{OtherEngineRow}, QStringLiteral("Click"));
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        const bool refused = saved.skippedIds.contains(change->id());
        check(refused, "9: Engine rows that are not the file's are refused");
        check(same(before, snapshot(s, rbPath, olPath), "9"), "9: nothing written, the other file's row untouched");
        if (!refused) {
            testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        }
    }

    // 10. The lock is the row's.
    {
        local::BackedUpAnalysis unlocked = *eng;
        unlocked.engineColumns->isBeatGridLocked = application::EngineSqlValue::ofInteger(0);
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE Track SET isBeatGridLocked = 1 WHERE id = 91;"),
              "10: the row's grid locked since");
        const auto change = makeChange(unlocked);
        const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
        check(applied(saved, change->id()), "10: the restore is applied: " + saved.error.toStdString());
        const auto lock = engineColumns(s, EngineRow).isBeatGridLocked;
        check(lock.type == application::EngineSqlValue::Type::Integer && lock.integer == 1,
              "10: the row's lock stays, not the backup's");
        check(engineColumns(s, EngineRow).beatData == engineOriginal.beatData, "10: the grid goes back under it");
        testing::undoSave(saved, s.pioneerPath(), s.enginePath());
        check(testing::sqlExec(pathToUtf8(s.db), "UPDATE Track SET isBeatGridLocked = 0 WHERE id = 91;"),
              "10: unlocked");
    }

    // 11. The writer: the columns refused after the overview file was
    //     written: the file is put back.
    {
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow, engineOriginal, &error),
              "11: the row's own analysis, to back up");
        const fs::path overview = overviewFileOf(s);
        writeFile(overview, std::string(4096, '\x33'));
        const auto withFile = local::readEngineAnalysisForBackup(s.engine, EngineRow, audioBytes, &error);
        check(withFile && withFile->engineColumns, "11: backed up " + error);
        const std::string onStick(4096, '\x44');
        writeFile(overview, onStick);
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow,
                                                                 engineColumns(s, OtherEngineRow), &error),
              "11: replaced");
        const auto columnsBefore = engineColumns(s, EngineRow);
        // The database refuses the row's write (a trigger in the way).
        check(testing::sqlExec(pathToUtf8(s.db),
                               "CREATE TRIGGER refuse_149_track BEFORE UPDATE ON Track BEGIN SELECT RAISE(ABORT, "
                               "'refused by the test'); END; CREATE TRIGGER refuse_149_performance BEFORE UPDATE ON "
                               "PerformanceData BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;"),
              "11: the writes refused");
        bool threw = false;
        if (withFile && withFile->engineColumns) {
            try {
                infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(s.engine));
                (void)writer.putBackAnalysis(std::to_string(EngineRow), *withFile->engineColumns);
            } catch (const std::exception &) {
                threw = true;
            }
        }
        check(threw, "11: the column write fails");
        check(bytesIfThere(overview) == onStick, "11: and the overview file is put back as it was");
        check(engineColumns(s, EngineRow) == columnsBefore, "11: the columns as they were");
        check(testing::sqlExec(pathToUtf8(s.db), "DROP TRIGGER refuse_149_track; DROP TRIGGER refuse_149_performance;"),
              "11: the writes allowed again");
        std::error_code ec;
        fs::remove(overview, ec);
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow, engineOriginal, &error),
              "11: the row as it was");
    }

    // 12. (#453) The backup's grid under today's cue points.
    {
        // Engine's row with the backup's grid a quarter beat later, and a hot
        // cue on one of its beats.
        constexpr double Rate = 44100.0;
        const double quarterBeat = 0.125 * Rate;  // a 120 BPM click
        const auto blobOf = [](const std::string &bytes) {
            const auto *start = reinterpret_cast<const std::byte *>(bytes.data());
            return djinterop::engine::v3::beat_data_blob::from_blob(std::vector<std::byte>(start, start + bytes.size()));
        };
        const auto todaysEngineGrid = [&] {
            application::EngineAnalysisColumns today = engineOriginal;
            auto blob = blobOf(today.beatData.bytes);
            for (auto &marker : blob.adjusted_beat_grid) {
                marker.sample_offset += quarterBeat;
            }
            for (auto &marker : blob.default_beat_grid) {
                marker.sample_offset += quarterBeat;
            }
            const auto bytes = blob.to_blob();
            today.beatData = application::EngineSqlValue::ofBlob(
                std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
            check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow, today, &error),
                  "12: today's Engine grid a quarter beat later " + error);
            // A beat about 10 s in: the first marker and its spacing.
            const auto &grid = blob.adjusted_beat_grid;
            const double perBeat = (grid[1].sample_offset - grid[0].sample_offset)
                                   / static_cast<double>(grid[1].beat_number - grid[0].beat_number);
            const double beat = grid[0].sample_offset + perBeat * std::ceil((10.0 * Rate - grid[0].sample_offset) / perBeat);
            setHotCue(s, beat);
            return today;
        };
        const auto engineOnly = [&](bool cuesAlsoRestored) {
            auto change = std::make_shared<RestoreBackedUpAnalysisChange>(
                s.audio, Audio, stickRoot, s.pioneerPath(), s.enginePath(),
                std::vector<RestoreBackedUpAnalysisChange::Analysis>{{*eng, {}}}, std::vector<std::int64_t>{EngineRow},
                QStringLiteral("Click"), 1, cuesAlsoRestored);
            if (cuesAlsoRestored) {
                // The page says where the row's cue points will be once the
                // save is done: the backup's list, which has no cue point
                // here; the one set on today's grid does not stay.
                change->setCuesAfterRestore({std::nullopt, {{EngineRow, {}}}, {}});
            }
            return change;
        };
#if SEABASS_HAS_RESTORE_OVER_CUES
        const auto says = [](const gui::SaveLoopResult &r, const char *what) {
            return (r.notes.join(QLatin1Char(' ')) + QLatin1Char(' ') + r.info.join(QLatin1Char(' ')))
                .contains(QString::fromUtf8(what));
        };
#endif

        // a. Engine.
        {
            const auto today = todaysEngineGrid();
            const double cue = hotCueOf(s);
            const Snapshot before = snapshot(s, rbPath, olPath);
            const auto change = engineOnly(false);
            const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
            check(saved.error.isEmpty() && saved.skippedIds.contains(change->id()),
                  "12a: the restore is left alone: " + saved.error.toStdString());
            check(engineColumns(s, EngineRow).beatData == today.beatData,
                  "12a: Engine's grid stays today's, not moved from under the hot cue");
            check(hotCueOf(s) == cue && same(before, snapshot(s, rbPath, olPath), "12a"), "12a: nothing written");
#if SEABASS_HAS_RESTORE_OVER_CUES
            check(says(saved, testing::restore453::AnalysisLeft) && says(saved, testing::restore453::MovesBeatUnder),
                  "12a: and the save says why");
#endif
            if (applied(saved, change->id()) && !saved.skippedIds.contains(change->id())) {
                testing::undoSave(saved, s.pioneerPath(), s.enginePath());
            }
        }

        // d (M3). As a, answered "Restore the grid anyway" for the one cue
        // point the page counted: the grid goes in, the cue stays.
        // e (N4). Answered for none: one off the beat at the save is more
        // than the answer covered, so the row stays and the save says so.
        for (const int upTo : {0, 1}) {
            const std::string where = upTo == 1 ? "12d" : "12e";
            const auto today = todaysEngineGrid();
            const double cue = hotCueOf(s);
            const auto change = engineOnly(false);
            change->setGridOverCuesAnswered(true, upTo);
            const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
            const bool goes = upTo == 1;
            if (goes) {
                check(applied(saved, change->id()) && !saved.skippedIds.contains(change->id()),
                      where + ": anyway, the restore is applied: " + saved.error.toStdString());
                check(engineColumns(s, EngineRow).beatData == engineOriginal.beatData, where + ": the backup's grid goes in");
            } else {
                check(saved.error.isEmpty() && saved.skippedIds.contains(change->id()),
                      where + ": anyway for fewer, the restore is left alone: " + saved.error.toStdString());
                check(engineColumns(s, EngineRow).beatData == today.beatData, where + ": Engine's grid stays today's");
#if SEABASS_HAS_RESTORE_OVER_CUES
                check(says(saved, "more than the 0 it was to be restored anyway for"), where + ": and the save says why");
#endif
            }
            check(hotCueOf(s) == cue, where + ": the cue point stays where it is");
            if (applied(saved, change->id()) && !saved.skippedIds.contains(change->id())) {
                const auto undone = testing::undoSave(saved, s.pioneerPath(), s.enginePath());
                check(undone.error.isEmpty() && engineColumns(s, EngineRow).beatData == today.beatData, where + ": undone");
            }
        }

        // f (MUST 1 of round 3). Answered "anyway" for 2 cue points on
        // today's grid, then the cue points ticked: under the restored ones
        // the page finds the grid goes in, a question the answer was not
        // to. The save is told of no answer, so a cue point on today's beat
        // the restored list does not cover (measured as the row has it)
        // leaves the grid where it is.
        {
            using OverCues = domain::RestoreAnalysisOffer::OverCues;
            domain::RestoreAnalysisOffer offer;
            offer.kind = domain::RestoreAnalysisOffer::Kind::Replaces;
            offer.gridOverCues = OverCues::OffTheBeat;
            offer.cuesOffBeat = 2;
            offer.gridOverCuesWithCues = OverCues::GoesIn;
            offer.answerGridOverCues(true, false);
            const auto asked = offer.anywayForSave(false);
            check(asked.answered && asked.upTo == 2, "12f: answered for the 2 the row counted");
            const auto anyway = offer.anywayForSave(true);
            check(!anyway.answered, "12f: with the cue points ticked the answer is to another question");
            const auto today = todaysEngineGrid();
            const double cue = hotCueOf(s);
            const auto change = engineOnly(false);
            change->setGridOverCuesAnswered(anyway.answered, anyway.upTo);
            const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
            check(saved.error.isEmpty() && saved.skippedIds.contains(change->id()),
                  "12f: the restore is left alone: " + saved.error.toStdString());
            check(engineColumns(s, EngineRow).beatData == today.beatData, "12f: the grid stays today's");
            check(hotCueOf(s) == cue, "12f: the cue point stays where it is");
            if (applied(saved, change->id()) && !saved.skippedIds.contains(change->id())) {
                testing::undoSave(saved, s.pioneerPath(), s.enginePath());
            }
        }

        // c. As a, the cue points restored in the same save.
        {
            const auto today = todaysEngineGrid();
            const auto change = engineOnly(true);
            const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
            check(applied(saved, change->id()), "12c: the restore is applied: " + saved.error.toStdString());
            check(engineColumns(s, EngineRow).beatData == engineOriginal.beatData,
                  "12c: the backup's grid goes in with the backup's cue points");
            const auto undone = testing::undoSave(saved, s.pioneerPath(), s.enginePath());
            check(undone.error.isEmpty() && engineColumns(s, EngineRow).beatData == today.beatData, "12c: undone");
        }
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(s.db), EngineRow, engineOriginal, &error),
              "12: Engine's row as it was");

        // b. rekordbox: Analyse again's grid (the other track's, 20 ms
        // later) on the stick, a hot cue on one of its beats.
        {
            const auto setBefore = setOnStick(s, rbPath);
            replaceSet(s, rbPath, rbOther->analysisFile);
            shiftGrid(s, rbPath, 20);
            const std::string todaysGrid = gridOfSet(s, rbPath);
            check(todaysGrid != rbGrid, "12b: today's rekordbox grid is not the backup's");
            domain::CuePoint cue;
            cue.kind = domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 1;
            // On a beat of today's grid, as the stick's .DAT has it (the
            // other click's beats, 20 ms later), 10 beats in.
            infrastructure::rekordbox::FilesystemAnlzSource stickFiles(pathToUtf8(s.pioneer));
            const auto todaysBeats = infrastructure::rekordbox::readTrackAnalysis(stickFiles, rbPath).beats;
            check(todaysBeats.size() > 10, "12b: today's grid reads");
            cue.positionMs = todaysBeats.size() > 10 ? todaysBeats[10].timeMs : 0.0;
            cue.color = "#FF0000";
            infrastructure::rekordbox::RekordboxCueWriter(pathToUtf8(s.pioneer)).writeHotCues(rbTrack->sourceId, {cue});
            const Snapshot before = snapshot(s, rbPath, olPath);
            const auto change = std::make_shared<RestoreBackedUpAnalysisChange>(
                s.audio, Audio, stickRoot, s.pioneerPath(), s.enginePath(),
                std::vector<RestoreBackedUpAnalysisChange::Analysis>{{*rb, rbPath}}, std::vector<std::int64_t>{},
                QStringLiteral("Click"));
            const auto saved = testing::saveChanges({change}, s.pioneerPath(), s.enginePath());
            check(saved.error.isEmpty() && saved.skippedIds.contains(change->id()),
                  "12b: the restore is left alone: " + saved.error.toStdString());
            check(gridOfSet(s, rbPath) == todaysGrid, "12b: the .DAT keeps today's grid, not moved from under the hot cue");
            check(same(before, snapshot(s, rbPath, olPath), "12b"), "12b: nothing written");
#if SEABASS_HAS_RESTORE_OVER_CUES
            check(says(saved, testing::restore453::AnalysisLeft) && says(saved, testing::restore453::MovesBeatUnder),
                  "12b: and the save says why");
#endif
            if (applied(saved, change->id()) && !saved.skippedIds.contains(change->id())) {
                testing::undoSave(saved, s.pioneerPath(), s.enginePath());
            }
            for (const auto &[extension, bytes] : setBefore) {
                if (bytes) {
                    writeFile(setFile(s, rbPath, extension), *bytes);
                }
            }
        }
    }

    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "restore_backed_up_analysis_change_test: all cases passed" << std::endl;
    return 0;
}
