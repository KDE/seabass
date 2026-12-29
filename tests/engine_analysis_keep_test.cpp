// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The player's own analysis kept before Seabass replaces it, and put back
// (LibdjinteropEngineCueWriter with a KeptEngineAnalysisStore), on scratch
// copies of tests/fixtures/testshark_t73's m-after-R1b.db: rows a Prime 4
// analysed (13: N1, FLAC 48 kHz; 14: N3, FLAC 44.1 kHz) and one it did
// not (9: B01, FLAC 44.1 kHz).
//
// 1. A copy over an analysed row keeps it first, exactly; a second copy
//    keeps nothing new (first kept wins); restore puts every column and
//    the overview file back byte for byte (an overview file the player had
//    comes back, one it did not have goes), and drops the entry.
// 2. Restore refuses a row changed since Seabass wrote it (the grid locked
//    on the player; the player's new analysis), each with its reason. Force
//    writes over the lock, never over the player's new analysis.
// 3. After the player analysed the row anew, the next copy keeps that
//    newer analysis in place of the first one.
// 4. A failure to keep leaves the row untouched: the store refusing
//    throws; no key, or a damaged entry, is CannotKeepEngines in a preview
//    as in a write, never a throw.
// 5. Let the player analyse again: the row waits for the player's analysis,
//    the entry stays, and restore still puts it back.
// 6. A row the player never analysed keeps nothing when completed, and its
//    length is the file's own count (a lossless file without one is
//    NoSampleCount, nothing written). A later copy over it keeps nothing
//    either: the analysis there is Seabass's.
// 7. An entry kept for another row is Stale; writeBeatGrid() keeps too.
// 8. A write cut short never costs the kept original: the overview file's
//    write failing after the columns (copy), the columns' transaction
//    failing after the entry was written (copy again), the file failing
//    after the columns are put back (restore). Each time the next run takes
//    the row for Seabass's own: the original stays byte for byte, and a
//    restore gives the player's analysis back.
// 9. A flag that is not a number, or up over beat data that does not
//    decode: RowUnreadable, the row left alone, never filled.
// 10. No entry yet, the row's grid the ledger's over the player's own
//    waveform: a copy of the waveform keeps the row first.
// 11. A grid the DJ moved after Seabass wrote the row, replaced with
//    overwriteEngineEdits: the kept original takes the DJ's grid.
// 13. Marked analysed with no analysis stored (Engine DJ 5.1): completed
//    from rekordbox with its tempo and key (the grid's own tempo, the
//    row's key, where rekordbox has none), cues left as they are; left as
//    it is for grids alone or with no length; a row holding a record, an
//    overview file or beat data that does not decode is still unreadable.
// 14. An overview file that cannot be looked at is not taken for absent:
//    a copy and a restore fail naming it, the row and the entry left alone.
// 15. A kept entry that cannot be read now is not a damaged one to clear:
//    Let the Player Analyse Again leaves the row alone, as what it has now
//    cannot be kept, and leaves the file.
// 16. (#453, plan test 2b) Restore Engine's Analysis puts the player's grid
//    P back only where no cue point set on today's grid C would end up off
//    its beat: a cue on today's beat (up to 20 ms beside it) objects when P
//    leaves it more than 5 ms further from a beat. A cue an old copy
//    stranded (on P, off C) does not object, and the restore puts it on
//    its beat again. At the edges: 19 and 21 ms beside C's beat, and 4 and
//    6 ms further on P. Where it objects: nothing written, the kept entry
//    stays, the preview says the same. The new outcome, "Restore the grid
//    anyway" and the cues to measure are in SEABASS_HAS_RESTORE_OVER_CUES
//    blocks (restore_over_cues_453.hpp).
// 17. (#633) Let the Player Analyse Again: an analysed row with nothing kept
//    is kept first, byte for byte, and its cue points, loop and main cue
//    stay; a grid locked or moved on the player is left alone, in a preview
//    as in the write, unless asked for, and then kept first and put back
//    whole; a grid Seabass wrote or that is rekordbox's is no such grid; one
//    locked between the preview and the write is left; no keep, no mark; a
//    grid the DJ moved on Seabass's copy goes into the kept original. A grid
//    Seabass wrote, locked since, is said not to be kept (a copied one, and
//    a row Seabass completed), and no kept original gives way to it; so is
//    beat data that cannot be read, which is asked about too. A copy that
//    writes only the waveform of a row whose grid the DJ moved puts that
//    grid into the kept original first, so Restore and Let the Player
//    Analyse Again bring it back; where it does not fit, the waveform is not
//    written; a grid that is rekordbox's is not taken for the DJ's.
//
// usage: engine_analysis_keep_test <tests/fixtures>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <djinterop/engine/v3/beat_data_blob.hpp>
#include <djinterop/engine/v3/engine_library.hpp>
#include <djinterop/engine/v3/track_data_blob.hpp>
#include <sqlite3.h>

#include "application/use_cases/copy_beat_grids.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "restore_over_cues_453.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure::engine;
using application::EngineAnalysisColumns;
using Restore = application::EngineAnalysisRestoreResult::Outcome;
using Status = application::KeptEngineAnalysisLookup::Status;
using Outcome = BeatGridWriteResult::Outcome;
using Waveform = AnalysisImportResult::Waveform;
using infrastructure::local::StickKeptEngineAnalysisStore;

namespace
{

// #453: whether a writer takes a restore without the cue points to measure.
template<class W>
concept RestoresWithoutCuesToMeasure = requires(W &w) {
    w.restoreEngineAnalysis(std::string(), std::string(), application::EngineAnalysisRestoreOptions{});
};
template<class W>
concept RestoresWithCuesToMeasure = requires(W &w) {
    w.restoreEngineAnalysis(std::string(), std::string(), application::EngineAnalysisRestoreOptions{},
                            application::CuesToMeasure::rowsNow());
};

fs::path g_fixtures;
int failures = 0;
const std::string kUuid = "00000000-0000-4000-8000-000000000040";

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

struct Stick
{
    fs::path root;     // the stick
    fs::path library;  // its Engine Library
    std::string mdb;
};

Stick freshStick(const std::string &name)
{
    const fs::path root = testing::scratchRoot() / "engine_analysis_keep_test" / name;
    fs::remove_all(root);
    fs::create_directories(root / "Engine Library" / "Database2");
    const fs::path mdb = root / "Engine Library" / "Database2" / "m.db";
    fs::copy_file(g_fixtures / "testshark_t73" / "engine" / "m-after-R1b.db", mdb);
    return {root, root / "Engine Library", pathToUtf8(mdb)};
}

void exec(const std::string &mdb, const std::string &sql)
{
    sqlite3 *db = nullptr;
    sqlite3_open_v2(mdb.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    char *message = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message) != SQLITE_OK) {
        std::cerr << "SQL failed: " << sql << ": " << (message ? message : "") << "\n";
        ++failures;
    }
    sqlite3_free(message);
    sqlite3_close(db);
}

std::string overviewPath(std::int64_t id)
{
    return "Database2/OverviewData/" + kUuid + "/" + std::to_string(id) + ".rgb";
}

// The row as stored, and its overview file.
EngineAnalysisColumns snapshot(const Stick &stick, std::int64_t id)
{
    std::string error;
    auto row = readEngineAnalysisRow(stick.mdb, id, &error);
    if (!row) {
        throw std::runtime_error(error);
    }
    EngineAnalysisColumns c = row->columns;
    c.overviewFileRelativePath = overviewPath(id);
    const fs::path file = stick.library / pathFromUtf8(c.overviewFileRelativePath);
    if (fs::exists(file)) {
        std::ifstream in(file, std::ios::binary);
        c.overviewFile = std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    return c;
}

// The row's cue columns as stored, as one string to compare.
std::string cueColumns(const std::string &mdb, std::int64_t id)
{
    sqlite3 *db = nullptr;
    sqlite3_open_v2(mdb.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
    sqlite3_stmt *stmt = nullptr;
    std::string out;
    if (sqlite3_prepare_v2(db, "SELECT quote(quickCues), quote(loops) FROM PerformanceData WHERE trackId = ?", -1,
                           &stmt, nullptr)
        == SQLITE_OK) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            out = std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))) + "|"
                + reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1));
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return out;
}

// The player's cue points off a row: Copy Beat Grids leaves a grid that
// would strand them (#430).
template<typename Writer>
void takeCuesOff(const Stick &stick, Writer &writer, std::int64_t id)
{
    writer.writeHotCues(std::to_string(id), {});
    auto library = djinterop::engine::v3::engine_library::load(pathToUtf8(stick.library));
    auto performance = library.performance_data();
    auto quickCues = performance.get_quick_cues(id);
    quickCues.is_main_cue_adjusted = false;
    performance.set_quick_cues(id, quickCues);
}

std::string synthetic(std::size_t bytes, unsigned seed)
{
    std::string out(bytes, '\0');
    unsigned state = seed;
    for (char &c : out) {
        state = state * 1103515245u + 12345u;
        c = static_cast<char>((state >> 16) & 0x1f);
    }
    return out;
}

RekordboxAnalysis analysisOf(double seconds, double bpm, unsigned seed)
{
    RekordboxAnalysis a;
    const double beatMs = 60000.0 / bpm;
    for (int i = 0; i * beatMs < seconds * 1000.0; ++i) {
        a.beats.push_back({std::round(37.0 + i * beatMs), i % 4 + 1});
    }
    a.threeBandPreview = synthetic(1200 * 3, seed);
    a.scrollEntries = static_cast<std::uint32_t>(std::ceil(seconds * 150.0));
    a.bpm = bpm;
    a.key = 5;
    return a;
}

LibdjinteropEngineCueWriter writerFor(const Stick &stick, StickKeptEngineAnalysisStore &store)
{
    LibdjinteropEngineCueWriter writer(pathToUtf8(stick.library));
    writer.setLeadInSource([](const std::string &) { return std::optional<domain::Mp3LeadIn>(); });
    writer.setKeptAnalysisStore(&store);
    return writer;
}

// Every copy here but those of the refresh case writes over the waveform
// the player drew: keeping it before it is replaced is what this tests.
AnalysisImportOptions keyed(const std::string &key)
{
    AnalysisImportOptions o;
    o.keepKey = key;
    o.overwritePlayerWaveforms = true;
    return o;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: engine_analysis_keep_test <tests/fixtures>\n";
        return 2;
    }
    g_fixtures = pathFromUtf8(argv[1]);
    const RekordboxAnalysis first = analysisOf(240.0, 120.0, 1);
    const RekordboxAnalysis second = analysisOf(240.0, 121.0, 2);

    // 1. Kept first, exactly; first kept wins; put back byte for byte.
    for (const bool hadFile : {false, true}) {
        const Stick stick = freshStick(hadFile ? "restore-with-file" : "restore");
        if (hadFile) {
            // An overview file the player wrote (any bytes will do: they
            // must come back as they were).
            const fs::path file = stick.library / pathFromUtf8(overviewPath(13));
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << synthetic(3000, 9);
        }
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const EngineAnalysisColumns before = snapshot(stick, 13);
        check(before.isAnalyzed.integer == 1 && !before.trackData.isNull(), "row 13 is the player's analysis");
        const auto copied = writer.importAnalysis("13", first, keyed("k13"));
        check(copied.grid.outcome == Outcome::Written && copied.waveform == Waveform::Written, "the copy writes");
        check(copied.keptEngineAnalysis, "and keeps the player's analysis first");
        auto kept = store.find("k13");
        check(kept.status == Status::Found && kept.entry.original == before,
              "the kept analysis is the row before the copy, every column and the file");
        check(kept.entry.trackId == 13 && kept.entry.libraryUuid == kUuid
                  && kept.entry.trackFile == "../Contents/Seabass Test/T73/T73-N1-click-48k-120bpm.flac",
              "with what it belongs to");
        check(!(snapshot(stick, 13) == before), "the row changed");
        AnalysisImportOptions ours = keyed("k13");
        ours.ownGridFingerprint = copied.grid.gridFingerprint;  // as the ledger says
        const auto again = writer.importAnalysis("13", second, ours);
        check(again.grid.outcome == Outcome::Written && !again.keptEngineAnalysis, "a second copy keeps nothing new");
        check(store.find("k13").entry.original == before, "first kept wins");
        const auto restored = writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow());
        check(restored.outcome == Restore::Restored, "restored");
        check(snapshot(stick, 13) == before, std::string("the row is as it was, byte for byte")
                                                 + (hadFile ? ", its overview file too" : ", with no overview file"));
        check(store.find("k13").status == Status::None, "the entry is dropped");
        check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()).outcome == Restore::NothingKept, "nothing left to restore");
    }

    // 2. Changed since Seabass wrote it: refused, unless forced.
    {
        const Stick stick = freshStick("changed-since");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const EngineAnalysisColumns before = snapshot(stick, 13);
        writer.importAnalysis("13", first, keyed("k13"));
        exec(stick.mdb, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = 13");
        const auto preview = writer.restoreEngineAnalysis("13", "k13", {false, true}, application::CuesToMeasure::rowsNow());
        check(preview.outcome == Restore::ChangedSince && preview.reason.find("changed on the player") != std::string::npos,
              "a grid locked on the player since: " + preview.reason);
        const auto locked = snapshot(stick, 13);
        check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()).outcome == Restore::ChangedSince && snapshot(stick, 13) == locked,
              "refused, nothing written");
        check(writer.restoreEngineAnalysis("13", "k13", {true, false}, application::CuesToMeasure::rowsNow()).outcome == Restore::Restored, "forced");
        check(snapshot(stick, 13) == before, "and then the row is as it was");

        // The player's new analysis since: refused, and forced too, since
        // it is newer than what was kept and would be lost unkept.
        writer.importAnalysis("13", first, keyed("k13"));
        exec(stick.mdb, "UPDATE PerformanceData SET trackData = (SELECT trackData FROM PerformanceData WHERE trackId = 5)"
                        " WHERE trackId = 13");
        const auto newer = snapshot(stick, 13);
        const auto reanalysed = writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow());
        check(reanalysed.outcome == Restore::ChangedSince && reanalysed.reason.find("analysed it again") != std::string::npos,
              "the player's new analysis since: " + reanalysed.reason);
        const auto forced = writer.restoreEngineAnalysis("13", "k13", {true, false}, application::CuesToMeasure::rowsNow());
        check(forced.outcome == Restore::ChangedSince && forced.reason.find("analysed it again") != std::string::npos,
              "forced over the player's new analysis: refused all the same");
        check(snapshot(stick, 13) == newer && store.find("k13").status == Status::Found,
              "the new analysis stays, and so does what was kept");
    }

    // 3. The player analysed the row anew: the next copy keeps that.
    {
        const Stick stick = freshStick("reanalysed");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const EngineAnalysisColumns before = snapshot(stick, 13);
        writer.importAnalysis("13", first, keyed("k13"));
        // A new analysis by the player: other blobs (row 15's: 48 kHz,
        // 240 s, like this one).
        exec(stick.mdb, "UPDATE PerformanceData SET trackData = (SELECT trackData FROM PerformanceData WHERE trackId = 15),"
                        " overviewWaveFormData = (SELECT overviewWaveFormData FROM PerformanceData WHERE trackId = 15),"
                        " beatData = (SELECT beatData FROM PerformanceData WHERE trackId = 15) WHERE trackId = 13");
        const EngineAnalysisColumns newer = snapshot(stick, 13);
        const auto copied = writer.importAnalysis("13", second, keyed("k13"));
        check(copied.waveform == Waveform::Written && copied.keptEngineAnalysis, "the newer analysis is kept");
        check(store.find("k13").entry.original == newer && !(newer == before), "in place of the first");
        // A grid the DJ moved is not an analysis: nothing new is kept.
        exec(stick.mdb, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = 13");
        AnalysisImportOptions force = keyed("k13");
        force.overwriteEngineEdits = true;
        const auto over = writer.importAnalysis("13", first, force);
        check(over.grid.outcome == Outcome::Written && !over.keptEngineAnalysis
                  && store.find("k13").entry.original == newer,
              "a lock set on the player keeps nothing new");
    }

    // 4. No keep, no write.
    {
        const Stick stick = freshStick("keep-fails");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const EngineAnalysisColumns before = snapshot(stick, 13);
        const auto refused = [&](const AnalysisImportOptions &options, const std::string &why) {
            bool threw = false;
            try {
                writer.importAnalysis("13", first, options);
            } catch (const std::runtime_error &e) {
                threw = std::string(e.what()).find("could not be kept") != std::string::npos;
            }
            check(threw, why + ": a failure to keep fails the write, saying so");
            check(snapshot(stick, 13) == before, why + ": the row is untouched");
        };
        store.setBeforeChange([](const std::string &) { throw std::runtime_error("the stick refused"); });
        refused(keyed("k13"), "the store refuses");
        store.setBeforeChange({});
        // No key (the file is not under the stick root): a refusal of its
        // own, in a preview as in a write, never a throw.
        for (const bool preview : {true, false}) {
            AnalysisImportOptions noKey = keyed("");
            noKey.previewOnly = preview;
            const auto r = writer.importAnalysis("13", first, noKey);
            check(r.grid.outcome == Outcome::CannotKeepEngines && r.waveform == Waveform::CannotKeepEngines
                      && r.grid.gridFingerprint.empty() && r.overviewFileRelativePath.empty(),
                  std::string("no key: cannot be kept, so not replaced") + (preview ? " (preview)" : ""));
            check(snapshot(stick, 13) == before, "no key: the row is untouched");
            BeatGridWriteOptions grid;
            grid.previewOnly = preview;
            check(writer.writeBeatGrid("13", first.beats, grid).outcome == Outcome::CannotKeepEngines,
                  "no key: writeBeatGrid() refuses the same way");
            check(snapshot(stick, 13) == before, "no key: the row is still untouched");
        }
        const fs::path file = infrastructure::local::keptEngineAnalysisFile(stick.root, "k13");
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << "seabass-engine-analysis\t1\ndamaged";
        // A damaged entry: refused as a row with no key is, in a preview as
        // in a write, so a preview never offers what the save would refuse
        // (and a save with other rows is not rolled back for it).
        for (const bool preview : {true, false}) {
            AnalysisImportOptions options = keyed("k13");
            options.previewOnly = preview;
            const auto r = writer.importAnalysis("13", first, options);
            check(r.grid.outcome == Outcome::CannotKeepEngines && r.waveform == Waveform::CannotKeepEngines
                      && r.overviewFileRelativePath.empty() && !r.keptEngineAnalysis,
                  std::string("a damaged entry: cannot be kept, so not replaced") + (preview ? " (preview)" : ""));
            BeatGridWriteOptions grid;
            grid.keepKey = "k13";
            grid.previewOnly = preview;
            check(writer.writeBeatGrid("13", first.beats, grid).outcome == Outcome::CannotKeepEngines,
                  "a damaged entry: writeBeatGrid() refuses the same way");
            check(snapshot(stick, 13) == before, "a damaged entry: the row is untouched");
        }
        check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()).outcome == Restore::KeptDamaged, "restore says damaged");
        check(writer.engineAnalysisFacts("13", "k13").kept == EngineAnalysisFacts::Kept::Damaged, "facts say damaged");
    }

    // 5. Let the player analyse again, then put it back all the same.
    {
        const Stick stick = freshStick("let-player");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const EngineAnalysisColumns before = snapshot(stick, 13);
        LetPlayerAnalyseOptions ours;  // as the ledger says
        ours.ownGridFingerprint = writer.importAnalysis("13", first, keyed("k13")).grid.gridFingerprint;
        LetPlayerAnalyseOptions look = ours;
        look.previewOnly = true;
        check(writer.letPlayerAnalyseAgain("13", "k13", look).outcome == LetPlayerAnalyseResult::Outcome::Marked,
              "a preview says it would mark");
        check(writer.letPlayerAnalyseAgain("13", "k13", ours).outcome == LetPlayerAnalyseResult::Outcome::Marked,
              "marked");
        const auto waiting = snapshot(stick, 13);
        check(waiting.isAnalyzed.integer == 0 && waiting.trackData.isNull() && waiting.overviewWaveFormData.isNull()
                  && waiting.beatData.isNull(),
              "the row waits for the player's analysis");
        const auto facts = writer.engineAnalysisFacts("13", "k13");
        check(!facts.rowAnalysed && facts.kept == EngineAnalysisFacts::Kept::Kept, "not analysed, the analysis kept");
        check(writer.letPlayerAnalyseAgain("13", "k13", ours).outcome == LetPlayerAnalyseResult::Outcome::NotAnalysed,
              "marking it again does nothing");
        check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()).outcome == Restore::Restored, "restored from waiting");
        // Seabass's overview file goes; the player had none.
        check(snapshot(stick, 13) == before, "and the row is as it was");
    }

    // 6. A row the player never analysed keeps nothing; the file's count.
    {
        const Stick stick = freshStick("completed");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const RekordboxAnalysis b01 = analysisOf(180.0, 102.0, 3);
        AnalysisImportOptions options = keyed("k9");
        options.fileSampleRateHz = 44100.0;
        options.fileCountRequired = true;
        const EngineAnalysisColumns before = snapshot(stick, 9);
        const auto noCount = writer.importAnalysis("9", b01, options);
        check(noCount.waveform == Waveform::NoSampleCount && !noCount.noSampleCountReason.empty()
                  && snapshot(stick, 9) == before,
              "a lossless file without its own count is not completed: " + noCount.noSampleCountReason);
        options.fileSampleCount = 7938000;
        const auto done = writer.importAnalysis("9", b01, options);
        check(done.completedRow && !done.keptEngineAnalysis, "completed, nothing kept");
        check(store.find("k9").status == Status::None, "no entry for a row the player never analysed");
        const std::string bytes = snapshot(stick, 9).trackData.bytes;
        const auto *start = reinterpret_cast<const std::byte *>(bytes.data());
        const auto record = djinterop::engine::v3::track_data_blob::from_blob(
            std::vector<std::byte>(start, start + bytes.size()));
        check(record.samples == 7938000 && record.sample_rate == 44100.0, "the length is the file's own count");
        AnalysisImportOptions again = keyed("k9");
        again.ownGridFingerprint = done.grid.gridFingerprint;
        const auto over = writer.importAnalysis("9", analysisOf(180.0, 103.0, 4), again);
        check(over.grid.outcome == Outcome::Written && store.find("k9").status == Status::None,
              "a copy over Seabass's own completion keeps nothing");
        check(writer.engineAnalysisFacts("9", "k9").rowAnalysed, "the completed row reads as analysed");
    }

    // 7. Stale entries; writeBeatGrid() keeps too.
    {
        const Stick stick = freshStick("stale");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        writer.importAnalysis("13", first, keyed("k13"));
        auto entry = store.find("k13").entry;
        entry.trackId = 99;
        store.keep(entry);
        check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()).outcome == Restore::Stale, "an entry of another row is stale");
        check(writer.engineAnalysisFacts("13", "k13").kept == EngineAnalysisFacts::Kept::Stale, "facts say stale");

        const EngineAnalysisColumns before = snapshot(stick, 14);
        BeatGridWriteOptions grid;
        grid.keepKey = "k14";
        check(writer.writeBeatGrid("14", analysisOf(240.0, 128.0, 5).beats, grid).outcome == Outcome::Written,
              "a grid written to row 14");
        check(store.find("k14").entry.original == before, "writeBeatGrid() kept the player's analysis first");
    }

    // 8. Cut short.
    for (const bool hadFile : {false, true}) {
        const std::string tag = hadFile ? " (the player had an overview file)" : " (no overview file)";
        const Stick stick = freshStick(hadFile ? "cut-short-with-file" : "cut-short");
        if (hadFile) {
            const fs::path file = stick.library / pathFromUtf8(overviewPath(13));
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << synthetic(3000, 11);
        }
        StickKeptEngineAnalysisStore store(stick.root);
        const EngineAnalysisColumns before = snapshot(stick, 13);
        const auto keptOriginal = [&]() { return store.find("k13").entry.original; };
        const auto throws = [&](const std::function<void()> &run) {
            try {
                run();
            } catch (const std::exception &) {
                return true;
            }
            return false;
        };
        const auto failingSink = [](const std::string &, const std::string &) {
            throw std::runtime_error("the stick is gone");
        };

        // a. The first copy: the columns written, the overview file not.
        {
            auto writer = writerFor(stick, store);
            writer.setOverviewFileSink(failingSink);
            check(throws([&] { writer.importAnalysis("13", first, keyed("k13")); }), "a. the file fails the copy" + tag);
        }
        const auto half = snapshot(stick, 13);
        check(!(half.trackData == before.trackData) || !(half.beatData == before.beatData)
                  || !(half.overviewWaveFormData == before.overviewWaveFormData),
              "a. the columns were written" + tag);
        check(half.overviewFile == before.overviewFile, "a. the file was not" + tag);
        check(keptOriginal() == before, "a. the player's analysis was kept first" + tag);
        {
            // The rerun redoes the write and keeps nothing new.
            auto writer = writerFor(stick, store);
            const auto again = writer.importAnalysis("13", first, keyed("k13"));
            check(again.waveform == Waveform::Written && !again.keptEngineAnalysis,
                  "a. the rerun writes the file, keeping nothing new" + tag);
            check(keptOriginal() == before, "a. the kept original is the player's, byte for byte" + tag);
        }
        const auto copied = snapshot(stick, 13);

        // b. A copy of another analysis: the entry written, then the
        // columns' transaction refused: another connection holds the
        // database's write lock, so the writer's BEGIN IMMEDIATE is busy
        // (after its 5 s wait). A lock, not a read-only file: root, as
        // KDE's CI runs, writes to one anyway.
        {
            auto writer = writerFor(stick, store);
            sqlite3 *holder = nullptr;
            store.setBeforeChange([&](const std::string &) {
                if (holder == nullptr) {
                    sqlite3_open_v2(stick.mdb.c_str(), &holder, SQLITE_OPEN_READWRITE, nullptr);
                    check(sqlite3_exec(holder, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK,
                          "b. the write lock is taken" + tag);
                }
            });
            check(throws([&] { writer.importAnalysis("13", second, keyed("k13")); }),
                  "b. the columns' transaction fails the copy" + tag);
            store.setBeforeChange({});
            check(holder != nullptr, "b. the entry was written before the columns" + tag);
            sqlite3_exec(holder, "ROLLBACK;", nullptr, nullptr, nullptr);
            sqlite3_close(holder);
        }
        check(snapshot(stick, 13) == copied, "b. the row is the first copy's still" + tag);
        {
            auto writer = writerFor(stick, store);
            const auto again = writer.importAnalysis("13", second, keyed("k13"));
            check(again.waveform == Waveform::Written && !again.keptEngineAnalysis,
                  "b. the rerun writes it, keeping nothing new" + tag);
            check(keptOriginal() == before, "b. the kept original is still the player's" + tag);
        }

        // c. A restore: the columns put back, the file step failing.
        {
            auto writer = writerFor(stick, store);
            writer.setOverviewFileSink(failingSink);
            writer.setOverviewFileRemover([](const std::string &) { throw std::runtime_error("the stick is gone"); });
            check(throws([&] { writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()); }), "c. the file fails the restore" + tag);
        }
        const auto halfBack = snapshot(stick, 13);
        check(halfBack.trackData == before.trackData && halfBack.beatData == before.beatData
                  && !(halfBack.overviewFile == before.overviewFile),
              "c. the columns are back, the file is Seabass's" + tag);
        check(keptOriginal() == before, "c. the entry stays" + tag);
        {
            // A copy now takes the row for Seabass's own, not the player's.
            auto writer = writerFor(stick, store);
            const auto over = writer.importAnalysis("13", first, keyed("k13"));
            check(!over.keptEngineAnalysis && keptOriginal() == before,
                  "c. a copy over the half restore keeps the original" + tag);
        }
        {
            auto writer = writerFor(stick, store);
            writer.setOverviewFileSink(failingSink);
            writer.setOverviewFileRemover([](const std::string &) { throw std::runtime_error("the stick is gone"); });
            check(throws([&] { writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()); }), "c. a second restore cut short" + tag);
        }
        {
            auto writer = writerFor(stick, store);
            const auto preview = writer.restoreEngineAnalysis("13", "k13", {false, true}, application::CuesToMeasure::rowsNow());
            check(preview.outcome == Restore::Restored, "c. the rerun of the restore is not refused: " + preview.reason + tag);
            check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()).outcome == Restore::Restored, "c. restored" + tag);
        }
        check(snapshot(stick, 13) == before, "c. the player's analysis is back, byte for byte" + tag);
        check(store.find("k13").status == Status::None, "c. and the entry is used up" + tag);
    }

    // 9. Unsure whether the player analysed the row: left alone.
    {
        const Stick stick = freshStick("unreadable-flag");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = NULL WHERE id IN (9, 13)");
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 1 WHERE id = 14");
        exec(stick.mdb, "UPDATE PerformanceData SET beatData = x'00010203' WHERE trackId = 14");
        for (const std::int64_t id : {9, 13, 14}) {
            const std::string name = "row " + std::to_string(id);
            const EngineAnalysisColumns before = snapshot(stick, id);
            AnalysisImportOptions options = keyed("k" + std::to_string(id));
            options.fileSampleRateHz = 44100.0;
            options.fileSampleCount = 7938000;
            const auto r = writer.importAnalysis(std::to_string(id), analysisOf(180.0, 102.0, 3), options);
            check(r.grid.outcome == Outcome::RowUnreadable && r.waveform == Waveform::RowUnreadable && !r.completedRow,
                  name + ": the analysis is not written");
            BeatGridWriteOptions grid;
            grid.unanalysed = UnanalysedRowGrid::Fill;
            grid.fileSampleRateHz = 44100.0;
            grid.fileDurationMs = 180000.0;
            grid.keepKey = options.keepKey;
            check(writer.writeBeatGrid(std::to_string(id), analysisOf(180.0, 102.0, 3).beats, grid).outcome
                      == Outcome::RowUnreadable,
                  name + ": nor the grid alone");
            check(snapshot(stick, id) == before, name + ": the row is untouched");
            check(store.find(options.keepKey).status == Status::None, name + ": nothing kept");
        }
        // Beat data the decoder must never be handed: a length and no
        // stream (four bytes: libdjinterop indexed past the end, an abort
        // on MSVC), too short for a length, a stream that never ends
        // (libdjinterop looped for ever), lengths no blob has. Each is
        // unreadable, the row left alone; a length of 0 with bytes after
        // it decodes to nothing, which is no beat data either.
        for (const auto &[blob, what] : std::vector<std::pair<std::string, std::string>>{
                 {"x'01'", "1 byte"},
                 {"x'000102'", "3 bytes"},
                 {"x'00010203'", "4 bytes, a length and nothing else"},
                 {"x'0001020378'", "5 bytes"},
                 {"x'00000000deadbeef'", "length 0, bytes after it"},
                 {"x'00000040789c4b4c4a'", "a stream cut short"},
                 {"x'ffffffff789c030000000001'", "a length of 4 GiB less one"},
                 {"x'7fffffff789c030000000001'", "a length of 2 GiB"}}) {
            exec(stick.mdb, "UPDATE PerformanceData SET beatData = " + blob + " WHERE trackId = 14");
            const EngineAnalysisColumns before = snapshot(stick, 14);
            AnalysisImportOptions options = keyed("k14");
            options.fileSampleRateHz = 44100.0;
            options.fileSampleCount = 7938000;
            const auto r = writer.importAnalysis("14", analysisOf(180.0, 102.0, 3), options);
            check(r.grid.outcome == Outcome::RowUnreadable && r.waveform == Waveform::RowUnreadable,
                  "beat data of " + what + ": unreadable");
            check(writer.engineAnalysisFacts("14", "k14").kept == EngineAnalysisFacts::Kept::None,
                  "beat data of " + what + ": nothing kept, no throw");
            check(snapshot(stick, 14) == before, "beat data of " + what + ": the row is untouched");
        }
    }

    // 10. Nothing kept yet, the row's grid Seabass's (the ledger's) over
    //     the player's own waveform: a copy that replaces the waveform too
    //     keeps the row first, and it can be put back. (Seen on a real
    //     stick: an earlier build had written only the grid.)
    {
        const Stick stick = freshStick("grid-ours-waveform-theirs");
        StickKeptEngineAnalysisStore store(stick.root);
        // The earlier grid write, by a writer that kept nothing.
        BeatGridWriteResult earlier;
        {
            LibdjinteropEngineCueWriter unkept(pathToUtf8(stick.library));
            unkept.setLeadInSource([](const std::string &) { return std::optional<domain::Mp3LeadIn>(); });
            earlier = unkept.writeBeatGrid("13", first.beats, {});
        }
        check(earlier.outcome == Outcome::Written && !earlier.gridFingerprint.empty(), "10. the earlier grid write");
        const EngineAnalysisColumns before = snapshot(stick, 13);
        auto writer = writerFor(stick, store);
        AnalysisImportOptions ledger = keyed("k13");
        ledger.ownGridFingerprint = earlier.gridFingerprint;
        AnalysisImportOptions gridOnly = ledger;
        gridOnly.waveforms = false;
        gridOnly.previewOnly = true;
        check(writer.importAnalysis("13", second, gridOnly).grid.outcome == Outcome::Written,
              "10. a grid-only copy would replace only Seabass's grid");
        const auto copied = writer.importAnalysis("13", second, ledger);
        check(copied.waveform == Waveform::Written && copied.keptEngineAnalysis,
              "10. the player's waveform is kept before it is replaced");
        check(store.find("k13").entry.original == before, "10. kept as the row was");
        check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()).outcome == Restore::Restored
                  && snapshot(stick, 13) == before,
              "10. and put back");
    }

    // 11. A grid the DJ moved on the player after Seabass wrote the row,
    //     replaced with overwriteEngineEdits: the kept original takes the
    //     DJ's grid, its analysis staying the player's first.
    {
        const Stick stick = freshStick("dj-moved-grid");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const EngineAnalysisColumns before = snapshot(stick, 13);
        const auto copied = writer.importAnalysis("13", first, keyed("k13"));
        check(copied.keptEngineAnalysis && store.find("k13").entry.original == before, "11. kept first");
        // The DJ moves the grid on the player by 4000 samples.
        EngineAnalysisColumns moved = snapshot(stick, 13);
        const auto blobOf = [](const std::string &bytes) {
            const auto *start = reinterpret_cast<const std::byte *>(bytes.data());
            return djinterop::engine::v3::beat_data_blob::from_blob(std::vector<std::byte>(start, start + bytes.size()));
        };
        auto beat = blobOf(moved.beatData.bytes);
        for (auto &marker : beat.adjusted_beat_grid) {
            marker.sample_offset += 4000.0;
        }
        const auto encoded = beat.to_blob();
        moved.beatData = application::EngineSqlValue::ofBlob(
            std::string(reinterpret_cast<const char *>(encoded.data()), encoded.size()));
        std::string error;
        check(writeEngineAnalysisColumns(stick.mdb, 13, moved, &error), "11. the DJ's move: " + error);
        AnalysisImportOptions over = keyed("k13");
        over.overwriteEngineEdits = true;
        over.ownGridFingerprint = copied.grid.gridFingerprint;  // the ledger
        const auto again = writer.importAnalysis("13", second, over);
        check(again.grid.outcome == Outcome::Written && again.keptEngineAnalysis, "11. the DJ's grid is kept");
        const auto original = store.find("k13").entry.original;
        const auto keptBeat = blobOf(original.beatData.bytes);
        const auto beforeBeat = blobOf(before.beatData.bytes);
        check(keptBeat.adjusted_beat_grid.size() == beat.adjusted_beat_grid.size()
                  && std::abs(keptBeat.adjusted_beat_grid.front().sample_offset
                              - beat.adjusted_beat_grid.front().sample_offset)
                      < 0.5,
              "11. the kept adjusted grid is the DJ's");
        check(keptBeat.default_beat_grid.size() == beforeBeat.default_beat_grid.size()
                  && keptBeat.sample_rate == beforeBeat.sample_rate && keptBeat.samples == beforeBeat.samples
                  && original.trackData == before.trackData
                  && original.overviewWaveFormData == before.overviewWaveFormData,
              "11. and the rest is the player's first analysis");
        // Seabass's own grid replaced again keeps nothing new.
        const auto third = writer.importAnalysis("13", first, over);
        check(third.grid.outcome == Outcome::Written && !third.keptEngineAnalysis
                  && store.find("k13").entry.original == original,
              "11. Seabass's own grid is never taken for the DJ's");
    }

    // 12. Not told to write over the player's waveform: the player's is left
    // byte for byte; one Seabass wrote over it (the player's kept) is
    // Seabass's and refreshed; the player's new analysis since is the
    // player's again and left.
    {
        const Stick stick = freshStick("players-waveform");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        AnalysisImportOptions plain = keyed("k13");
        plain.overwritePlayerWaveforms = false;
        const EngineAnalysisColumns before = snapshot(stick, 13);
        const auto left = writer.importAnalysis("13", first, plain);
        check(left.grid.outcome == Outcome::Written && left.waveform == Waveform::PlayersWaveform,
              "12. the grid written, the player's waveform left alone");
        const EngineAnalysisColumns afterLeft = snapshot(stick, 13);
        check(afterLeft.overviewWaveFormData == before.overviewWaveFormData && afterLeft.overviewFile == before.overviewFile,
              "12. the player's overview column and file byte for byte");

        const auto replaced = writer.importAnalysis("13", first, keyed("k13"));
        check(replaced.waveform == Waveform::Written, "12. told to, it is replaced");
        const EngineAnalysisColumns ours = snapshot(stick, 13);
        AnalysisImportOptions ledger = plain;
        ledger.ownGridFingerprint = replaced.grid.gridFingerprint;
        const auto refreshed = writer.importAnalysis("13", second, ledger);
        check(refreshed.waveform == Waveform::Written && !(snapshot(stick, 13).overviewWaveFormData == ours.overviewWaveFormData),
              "12. Seabass's own waveform, the player's kept, is refreshed without being told to");

        // The player analyses the row anew (row 15's blobs).
        exec(stick.mdb, "UPDATE PerformanceData SET trackData = (SELECT trackData FROM PerformanceData WHERE trackId = 15),"
                        " overviewWaveFormData = (SELECT overviewWaveFormData FROM PerformanceData WHERE trackId = 15),"
                        " beatData = (SELECT beatData FROM PerformanceData WHERE trackId = 15) WHERE trackId = 13");
        const EngineAnalysisColumns newer = snapshot(stick, 13);
        const auto again = writer.importAnalysis("13", first, plain);
        check(again.waveform == Waveform::PlayersWaveform
                  && snapshot(stick, 13).overviewWaveFormData == newer.overviewWaveFormData,
              "12. the player's new waveform is the player's: left alone");
    }

    // 12b. Unsure counts as the player's. A kept entry of another row or
    // library would otherwise say the waveform Seabass wrote over the
    // player's is Seabass's; a kept file that cannot be read stands for
    // the player's even where the ledger alone would call it Seabass's (a
    // row Seabass completed).
    for (const std::string which : {"another row", "another library"}) {
        const Stick stick = freshStick(which == "another row" ? "players-waveform-stale-row" : "players-waveform-stale-uuid");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const auto replaced = writer.importAnalysis("13", first, keyed("k13"));
        check(replaced.waveform == Waveform::Written, "12b. Seabass's waveform over the player's (" + which + ")");
        auto entry = store.find("k13").entry;
        if (which == "another row") {
            entry.trackId = 99;
        } else {
            entry.libraryUuid = "00000000-0000-0000-0000-000000000000";
        }
        store.keep(entry);
        const EngineAnalysisColumns ours = snapshot(stick, 13);
        AnalysisImportOptions plain = keyed("k13");
        plain.overwritePlayerWaveforms = false;
        plain.ownGridFingerprint = replaced.grid.gridFingerprint;
        const auto r = writer.importAnalysis("13", second, plain);
        check(r.waveform == Waveform::PlayersWaveform, "12b. a kept entry of " + which + ": taken for the player's, got "
                                                           + std::to_string(int(r.waveform)));
        check(snapshot(stick, 13).overviewWaveFormData == ours.overviewWaveFormData,
              "12b. " + which + ": the overview byte for byte as it was");
    }
    {
        const Stick stick = freshStick("players-waveform-damaged");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        AnalysisImportOptions complete = keyed("k9");
        complete.fileSampleRateHz = 44100.0;
        complete.fileCountRequired = true;
        complete.fileSampleCount = 7938000;
        const auto done = writer.importAnalysis("9", analysisOf(180.0, 102.0, 3), complete);
        check(done.completedRow, "12b. row 9 completed by Seabass");
        const fs::path file = infrastructure::local::keptEngineAnalysisFile(stick.root, "k9");
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << "seabass-engine-analysis\t1\ndamaged";
        const EngineAnalysisColumns before = snapshot(stick, 9);
        AnalysisImportOptions plain = keyed("k9");
        plain.overwritePlayerWaveforms = false;
        plain.ownGridFingerprint = done.grid.gridFingerprint;
        const auto r = writer.importAnalysis("9", analysisOf(180.0, 103.0, 4), plain);
        check(r.waveform == Waveform::PlayersWaveform,
              "12b. a kept file that cannot be read: taken for the player's, got " + std::to_string(int(r.waveform)));
        check(snapshot(stick, 9).overviewWaveFormData == before.overviewWaveFormData,
              "12b. damaged: the overview byte for byte as it was");
    }

    // 12c. The CLI's sequence through the use cases, with the store: N2's
    // flag put down over the player's analysis, its grid filled
    // (--unanalysed fill, the ledger then recording it), then a copy with
    // waveforms and the option off. The overview is the player's: left
    // alone, the row not completed, nothing written over it.
    {
        const Stick stick = freshStick("players-waveform-fill");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 0 WHERE id = 15");
        const EngineAnalysisColumns before = snapshot(stick, 15);
        check(!before.overviewWaveFormData.isNull(), "12c. N2 keeps the player's overview with its flag down");
        application::BeatGridCopyPlan plan;
        application::BeatGridCopyItem item;
        item.rekordboxTrackId = "r15";
        item.engineTrackId = "15";
        item.ledgerKey = "k15";
        plan.items.push_back(item);
        const RekordboxAnalysis n2 = analysisOf(240.0, 120.0, 7);
        application::BeatGridCopyOptions fill;
        fill.unanalysed = application::UnanalysedRowGrid::Fill;
        const auto fillGrid = [&] {
            return application::copyBeatGrids(
                plan, [&](const application::BeatGridCopyItem &) { return n2.beats; }, writer, {}, fill,
                [](const application::BeatGridCopyItem &) {
                    return application::BeatGridFileFacts{48000.0, 240000.0};
                });
        };
        const auto cued = fillGrid();
        check(cued.written == 0 && cued.cuesOffBeat.size() == 1 && snapshot(stick, 15) == before,
              "12c. with the player's cue on its own grid the row is left as it is");
        takeCuesOff(stick, writer, 15);
        const auto filled = fillGrid();
        check(filled.written == 1 && filled.ledgerEntries.contains("k15"), "12c. the grid filled and recorded");
        const EngineAnalysisColumns afterFill = snapshot(stick, 15);
        application::AnalysisCopyOptions copy;  // overwritePlayerWaveforms off
        const auto result = application::copyRekordboxAnalysis(
            plan, [&](const application::BeatGridCopyItem &) { return n2; }, writer, filled.ledgerEntries, copy,
            [](const application::BeatGridCopyItem &) {
                application::AnalysisFileFacts f;
                f.sampleRateHz = 48000.0;
                f.sampleCount = 48000ull * 240;
                return f;
            });
        check(result.waveforms.playersWaveform == 1 && result.waveforms.written == 0 && result.completedRows == 0,
              "12c. the player's waveform left alone, the row not completed: written "
                  + std::to_string(result.waveforms.written) + ", completed " + std::to_string(result.completedRows));
        check(snapshot(stick, 15).overviewWaveFormData == afterFill.overviewWaveFormData
                  && afterFill.overviewWaveFormData == before.overviewWaveFormData
                  && snapshot(stick, 15).overviewFile == before.overviewFile,
              "12c. N2's overview column and file byte for byte the player's");
    }

    // 12d. A row whose flag is down over the player's waveform, completed
    // with rekordbox's analysis because the option says to write over it
    // (Beat Grids & Waveforms' "Overwrite Engine's Analysis", a Sync after
    // Rekordbox Export answer): the player's row is kept first, and Restore
    // Engine's Analysis gives back exactly what it held, the overview column
    // and file byte for byte, its flag down again.
    {
        const Stick stick = freshStick("players-waveform-completed");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 0 WHERE id = 15");
        const fs::path file = stick.library / pathFromUtf8(overviewPath(15));
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << synthetic(2048, 41);
        const EngineAnalysisColumns before = snapshot(stick, 15);
        check(!before.overviewWaveFormData.isNull() && before.overviewFile && !before.overviewFile->empty(),
              "12d. N2 holds the player's overview, column and file, with its flag down");
        AnalysisImportOptions complete = keyed("k15");
        complete.fileSampleRateHz = 48000.0;
        complete.fileSampleCount = 48000ull * 240;
        const auto r = writer.importAnalysis("15", analysisOf(240.0, 120.0, 8), complete);
        check(r.completedRow && r.waveform == Waveform::Written, "12d. the row completed with rekordbox's analysis");
        check(r.keptEngineAnalysis, "12d. the player's row kept first");
        check(snapshot(stick, 15).overviewWaveFormData != before.overviewWaveFormData, "12d. the overview replaced");
        const auto restored = writer.restoreEngineAnalysis("15", "k15", {}, application::CuesToMeasure::rowsNow());
        check(restored.outcome == application::EngineAnalysisRestoreResult::Outcome::Restored,
              "12d. Restore Engine's Analysis puts it back: outcome " + std::to_string(int(restored.outcome)));
        const EngineAnalysisColumns after = snapshot(stick, 15);
        check(after.overviewWaveFormData == before.overviewWaveFormData && after.overviewFile == before.overviewFile,
              "12d. the player's overview, column and file, byte for byte");
        check(after == before, "12d. and every column of the row as it was, the flag down");
    }

    // 12e. 12c's row (the CLI's --unanalysed fill, then the player broke
    // off its own analysis, its waveform there with the flag down), now
    // completed over that waveform, the ledger's word on the grid handed
    // in: the waveform is the player's whatever the ledger says of the
    // grid, so the row is kept first and Restore gives it back exactly.
    {
        const Stick stick = freshStick("players-waveform-fill-completed");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 0 WHERE id = 15");
        takeCuesOff(stick, writer, 15);
        application::BeatGridCopyPlan plan;
        application::BeatGridCopyItem item;
        item.rekordboxTrackId = "r15";
        item.engineTrackId = "15";
        item.ledgerKey = "k15";
        plan.items.push_back(item);
        const RekordboxAnalysis n2 = analysisOf(240.0, 120.0, 7);
        application::BeatGridCopyOptions fill;
        fill.unanalysed = application::UnanalysedRowGrid::Fill;
        const auto filled = application::copyBeatGrids(
            plan, [&](const application::BeatGridCopyItem &) { return n2.beats; }, writer, {}, fill,
            [](const application::BeatGridCopyItem &) {
                return application::BeatGridFileFacts{48000.0, 240000.0};
            });
        check(filled.written == 1 && filled.ledgerEntries.contains("k15"), "12e. the grid filled and recorded");
        const EngineAnalysisColumns afterFill = snapshot(stick, 15);
        check(!afterFill.overviewWaveFormData.isNull(), "12e. the player's overview there, the flag down");
        AnalysisImportOptions complete = keyed("k15");
        complete.ownGridFingerprint = filled.ledgerEntries.at("k15");
        complete.fileSampleRateHz = 48000.0;
        complete.fileSampleCount = 48000ull * 240;
        const auto r = writer.importAnalysis("15", analysisOf(240.0, 121.0, 9), complete);
        check(r.completedRow && r.keptEngineAnalysis, "12e. completed, the player's row kept first");
        const auto restored = writer.restoreEngineAnalysis("15", "k15", {}, application::CuesToMeasure::rowsNow());
        check(restored.outcome == application::EngineAnalysisRestoreResult::Outcome::Restored,
              "12e. restored: outcome " + std::to_string(int(restored.outcome)));
        check(snapshot(stick, 15) == afterFill, "12e. the row as the player left it, its waveform byte for byte");
    }

    // 12g. #430 with #433: a row that records no sample rate has its cue
    // points placed at its file's, and compared there. With no rate at all
    // they cannot be told, and the grid check says so.
    {
        const auto cueAt = [](const application::EngineGridAndCues &row, double ms) {
            return row.cues && std::ranges::any_of(*row.cues, [ms](const domain::CuePoint &cue) {
                return std::abs(cue.positionMs - ms) < 1.0;
            });
        };
        const Stick stick = freshStick("grid-cues-no-row-rate");
        exec(stick.mdb, "UPDATE PerformanceData SET trackData = NULL WHERE trackId = 15");
        LibdjinteropEngineCueWriter writer(pathToUtf8(stick.library));
        writer.setSampleRateSource([](const std::string &) { return std::optional<double>(48000.0); });
        const auto fromFile = writer.gridAndCuesOf("15");
        check(fromFile.hasGrid && cueAt(fromFile, 28800.0), "12g. cue points placed at the file's sample rate");
        // And compared there: on the row's own grid nothing leaves its beat,
        // 200 ms on it does.
        std::vector<domain::Beat> same;
        std::vector<domain::Beat> off;
        for (const double at : fromFile.beatsMs) {
            same.push_back({at, 1});
            off.push_back({at + 200.0, 1});
        }
        check(!same.empty() && !application::gridKeptForCues(writer, "15", {}, same),
              "12g. cue points on both grids: the grid goes in");
        const auto leftOut = application::gridKeptForCues(writer, "15", {}, off);
        check(leftOut && leftOut->outcome == application::BeatGridWriteResult::Outcome::CuesOffBeat,
              "12g. cue points off the new grid: it is left out");

        // The beat data says 48000. A file that says otherwise would have the
        // cue points on another timeline than the beats.
        LibdjinteropEngineCueWriter differing(pathToUtf8(stick.library));
        differing.setSampleRateSource([](const std::string &) { return std::optional<double>(44100.0); });
        const auto twoRates = application::gridKeptForCues(differing, "15", {}, same);
        check(twoRates && twoRates->outcome == application::BeatGridWriteResult::Outcome::CuesNotCompared,
              "12g. file and beat data at different rates: not compared");

        LibdjinteropEngineCueWriter unrated(pathToUtf8(stick.library));
        unrated.setSampleRateSource([](const std::string &) { return std::optional<double>(); });
        std::vector<domain::Beat> beats;
        for (int i = 0; i < 400; ++i) {
            beats.push_back({i * 500.0, i % 4 + 1});
        }
        const auto unknown = application::gridKeptForCues(unrated, "15", {}, beats);
        check(unknown && unknown->outcome == application::BeatGridWriteResult::Outcome::CuesNotCompared,
              "12g. with no sample rate anywhere the grid is left as it cannot be compared");
    }

    const auto withBeatData = [](const Stick &stick, const auto &change) {
        EngineAnalysisColumns columns = snapshot(stick, 15);
        const auto *start = reinterpret_cast<const std::byte *>(columns.beatData.bytes.data());
        auto blob = djinterop::engine::v3::beat_data_blob::from_blob(
            std::vector<std::byte>(start, start + columns.beatData.bytes.size()));
        change(blob);
        const auto encoded = blob.to_blob();
        columns.beatData = application::EngineSqlValue::ofBlob(
            std::string(reinterpret_cast<const char *>(encoded.data()), encoded.size()));
        std::string error;
        check(writeEngineAnalysisColumns(stick.mdb, 15, columns, &error), "the beat data set: " + error);
    };
    // 12h. #430: a row has a grid where the one the player plays has two
    // markers or more, whatever the "set" flag says.
    {
        std::vector<domain::Beat> beats;
        for (int i = 0; i < 600; ++i) {
            beats.push_back({137.0 + i * 500.0, i % 4 + 1});
        }

        // Engine's own analysis, never set on the player: still a grid.
        const Stick own = freshStick("grid-cues-unset-grid");
        withBeatData(own, [](auto &blob) {
            blob.default_beat_grid = blob.adjusted_beat_grid;
            blob.is_beatgrid_set = 0;
        });
        LibdjinteropEngineCueWriter ownWriter(pathToUtf8(own.library));
        check(ownWriter.gridFingerprintOf("15").empty() && ownWriter.playsGrid("15"),
              "12h. an unset row plays its own analysis");
        check(application::gridKeptForCues(ownWriter, "15", {}, beats).has_value(),
              "12h. and its cue points keep it");

        // Set, and empty: no grid, so it is filled (#136).
        const Stick empty = freshStick("grid-cues-empty-grid");
        withBeatData(empty, [](auto &blob) {
            blob.adjusted_beat_grid.clear();
            blob.default_beat_grid.clear();
            blob.is_beatgrid_set = 1;
        });
        LibdjinteropEngineCueWriter emptyWriter(pathToUtf8(empty.library));
        check(!emptyWriter.playsGrid("15") && !emptyWriter.gridAndCuesOf("15").hasGrid,
              "12h. an empty grid is no grid");
        check(!application::gridKeptForCues(emptyWriter, "15", {}, beats), "12h. and nothing keeps it");
    }

    // 12i. #430: beat data that is there and cannot be read is not "no grid".
    // The row is not compared, whatever its flag and its cue points.
    {
        const Stick stick = freshStick("grid-cues-unreadable-grid");
        exec(stick.mdb, "UPDATE PerformanceData SET beatData = x'0000100001020304' WHERE trackId = 15");
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 0 WHERE id = 15");
        LibdjinteropEngineCueWriter writer(pathToUtf8(stick.library));
        std::vector<domain::Beat> beats;
        for (int i = 0; i < 600; ++i) {
            beats.push_back({137.0 + i * 500.0, i % 4 + 1});
        }
        const auto kept = application::gridKeptForCues(writer, "15", {}, beats);
        check(kept && kept->outcome == application::BeatGridWriteResult::Outcome::CuesNotCompared,
              "12i. beat data that cannot be read: the grid is left as it cannot be compared");
    }

    // 12j. #430: a row that records no sample rate has its beats read at the
    // beat data's own, never at one worked out from its tempo: half or double
    // the grid's tempo would put every beat elsewhere.
    {
        const Stick stick = freshStick("grid-cues-tempo");
        exec(stick.mdb, "UPDATE PerformanceData SET trackData = NULL WHERE trackId = 15");
        LibdjinteropEngineCueWriter writer(pathToUtf8(stick.library));
        writer.setSampleRateSource([](const std::string &) { return std::optional<double>(48000.0); });
        const auto recorded = writer.gridAndCuesOf("15");
        check(recorded.beatsMs.size() > 4, "12j. the row's own beats");
        std::vector<domain::Beat> off;
        for (const double at : recorded.beatsMs) {
            off.push_back({at + 200.0, 1});
        }
        const double bpm = 60000.0 / (recorded.beatsMs[2] - recorded.beatsMs[1]);
        for (const double factor : {0.5, 2.0}) {
            const std::string tempo = factor < 1.0 ? "half" : "double";
            exec(stick.mdb, "UPDATE Track SET bpm = " + std::to_string(std::lround(bpm * factor))
                                + ", bpmAnalyzed = " + std::to_string(bpm * factor) + " WHERE id = 15");
            const auto row = writer.gridAndCuesOf("15");
            check(row.beatsMs.size() == recorded.beatsMs.size()
                      && std::abs(row.beatsMs[1] - recorded.beatsMs[1]) < 1.0,
                  "12j. " + tempo + " the tempo: the beats stay where they are");
            const auto leftOut = application::gridKeptForCues(writer, "15", {}, off);
            check(leftOut && leftOut->outcome == application::BeatGridWriteResult::Outcome::CuesOffBeat,
                  "12j. " + tempo + " the tempo: cue points off the new grid keep it out");
        }

        // No rate in the beat data either: not compared, not worked out.
        const Stick none = freshStick("grid-cues-no-grid-rate");
        exec(none.mdb, "UPDATE PerformanceData SET trackData = NULL WHERE trackId = 15");
        withBeatData(none, [](auto &blob) { blob.sample_rate = 0.0; });
        LibdjinteropEngineCueWriter noneWriter(pathToUtf8(none.library));
        noneWriter.setSampleRateSource([](const std::string &) { return std::optional<double>(48000.0); });
        const auto unknown = application::gridKeptForCues(noneWriter, "15", {}, off);
        check(unknown && unknown->outcome == application::BeatGridWriteResult::Outcome::CuesNotCompared,
              "12j. with no rate recorded for the grid it is left as it cannot be compared");
    }

    // 12f. What was kept of a row whose flag is down over the player's
    // waveform cannot be read: a completion over it is refused, in a
    // preview as in the write, with the row as it was. Let the Player
    // Analyse Again clears the damaged entry (as the page's tip says) even
    // though the row is not analysed; the completion then keeps the row.
    {
        const Stick stick = freshStick("players-waveform-damaged-kept");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 0 WHERE id = 15");
        const fs::path kept = infrastructure::local::keptEngineAnalysisFile(stick.root, "k15");
        fs::create_directories(kept.parent_path());
        std::ofstream(kept, std::ios::binary) << "seabass-engine-analysis\t3\ndamaged";
        const EngineAnalysisColumns before = snapshot(stick, 15);
        AnalysisImportOptions complete = keyed("k15");
        complete.fileSampleRateHz = 48000.0;
        complete.fileSampleCount = 48000ull * 240;
        AnalysisImportOptions preview = complete;
        preview.previewOnly = true;
        const auto previewed = writer.importAnalysis("15", analysisOf(240.0, 120.0, 10), preview);
        check(previewed.waveform == Waveform::CannotKeepEngines && !previewed.completedRow,
              "12f. a preview refuses the completion: waveform " + std::to_string(int(previewed.waveform)));
        const auto refused = writer.importAnalysis("15", analysisOf(240.0, 120.0, 10), complete);
        check(refused.waveform == Waveform::CannotKeepEngines && !refused.completedRow,
              "12f. and the write: waveform " + std::to_string(int(refused.waveform)));
        check(snapshot(stick, 15) == before, "12f. the row as it was");
        const auto cleared = writer.letPlayerAnalyseAgain("15", "k15");
        check(cleared.outcome == application::LetPlayerAnalyseResult::Outcome::NotAnalysed
                  && cleared.clearedDamagedEntry,
              "12f. Let the Player Analyse Again clears the damaged entry of a row whose flag is down");
        check(store.find("k15").status == application::KeptEngineAnalysisLookup::Status::None,
              "12f. nothing kept any more");
        const auto completed = writer.importAnalysis("15", analysisOf(240.0, 120.0, 10), complete);
        check(completed.completedRow && completed.keptEngineAnalysis,
              "12f. then completed, the player's row kept first");
    }

    // 13. Marked analysed with nothing stored: the flag up, and no beat
    //     data, overview or analysis record (NULL or an empty blob) and no
    //     overview file; cues there. Engine DJ 5.1 left 30 such rows on two
    //     sticks it analysed (2026-11-23). Nothing of the player's is there
    //     to keep, so the row is completed from rekordbox exactly like one
    //     the player never analysed: tempo and key rekordbox's too, cues
    //     and loops as they were. Only with both parts: asked for the grid
    //     alone, or with no length to go by, it is left as it is. A row
    //     holding anything of an analysis (a record, an overview file, beat
    //     data that does not decode) is still unreadable and left alone.
    struct Shape
    {
        std::string beatData, overview, key, tag;
    };
    for (const Shape &shape : {Shape{"NULL", "NULL", "7", "NULL columns"}, Shape{"x''", "x''", "7", "empty blobs"},
                               Shape{"NULL", "x''", "NULL", "an empty overview, no key"}}) {
        const std::string tag = " (" + shape.tag + ")";
        const Stick stick = freshStick("analysed-nothing-stored");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        // Row 9 (B01, FLAC 44.1 kHz) as Engine DJ left those rows.
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 1, bpm = 85, bpmAnalyzed = 85.0, key = " + shape.key
                            + " WHERE id = 9");
        exec(stick.mdb, "UPDATE PerformanceData SET beatData = " + shape.beatData + ", overviewWaveFormData = "
                            + shape.overview + ", trackData = NULL WHERE trackId = 9");
        const EngineAnalysisColumns before = snapshot(stick, 9);
        const std::string cuesBefore = cueColumns(stick.mdb, 9);
        check(before.isAnalyzed.integer == 1 && cuesBefore.size() > 2 && !before.overviewFile,
              "13. the row's shape" + tag);

        AnalysisImportOptions options = keyed("k9");
        options.overwritePlayerWaveforms = false;
        options.fileSampleRateHz = 44100.0;
        options.fileSampleCount = 7938000;
        options.previewOnly = true;
        const RekordboxAnalysis rekordbox = analysisOf(180.0, 102.0, 3);
        const auto preview = writer.importAnalysis("9", rekordbox, options);
        check(preview.grid.outcome == Outcome::Written && preview.waveform == Waveform::Written && preview.completedRow
                  && preview.analysedNothingStored,
              "13. a preview completes it" + tag);
        check(snapshot(stick, 9) == before, "13. and writes nothing" + tag);

        options.previewOnly = false;
        const auto written = writer.importAnalysis("9", rekordbox, options);
        check(written.grid.outcome == Outcome::Written && written.waveform == Waveform::Written && written.completedRow
                  && written.analysedNothingStored && !written.keptEngineAnalysis,
              "13. the write completes it, nothing to keep" + tag);
        const EngineAnalysisColumns after = snapshot(stick, 9);
        check(!after.beatData.isNull() && !after.overviewWaveFormData.isNull() && !after.trackData.isNull()
                  && after.overviewFile.has_value() && after.isAnalyzed.integer == 1,
              "13. grid, waveform, record and overview file are rekordbox's" + tag);
        check(after.bpm.integer == 102 && std::abs(after.bpmAnalyzed.real - 102.0) < 1e-9 && after.key.integer == 5,
              "13. tempo and key rekordbox's, as its grid" + tag);
        const auto *start = reinterpret_cast<const std::byte *>(after.trackData.bytes.data());
        const auto record = djinterop::engine::v3::track_data_blob::from_blob(
            std::vector<std::byte>(start, start + after.trackData.bytes.size()));
        check(record.key == 5, "13. the record's key is the row's" + tag);
        check(cueColumns(stick.mdb, 9) == cuesBefore, "13. cues and loops byte for byte" + tag);
        check(store.find("k9").status == Status::None, "13. nothing kept" + tag);

        options.previewOnly = true;
        const auto again = writer.importAnalysis("9", rekordbox, options);
        check(again.grid.outcome == Outcome::AlreadySame && !again.analysedNothingStored, "13. then it is the same" + tag);
    }
    // rekordbox with no tempo or no key: the tempo is the grid's own and
    // the key stays the row's, the record saying the same.
    {
        const Stick stick = freshStick("analysed-nothing-stored-no-tempo-key");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 1, bpm = 85, bpmAnalyzed = 85.0, key = 7 WHERE id = 9");
        AnalysisImportOptions options = keyed("k9");
        options.overwritePlayerWaveforms = false;
        options.fileSampleRateHz = 44100.0;
        options.fileSampleCount = 7938000;
        RekordboxAnalysis bare = analysisOf(180.0, 102.0, 3);
        bare.bpm.reset();
        bare.key.reset();
        const auto r = writer.importAnalysis("9", bare, options);
        check(r.completedRow && r.analysedNothingStored, "13. completed without rekordbox's tempo and key");
        const EngineAnalysisColumns after = snapshot(stick, 9);
        check(std::abs(after.bpmAnalyzed.real - 102.0) < 0.05 && after.bpm.integer == 102,
              "13. the tempo is the grid's: " + std::to_string(after.bpmAnalyzed.real));
        const auto *start = reinterpret_cast<const std::byte *>(after.trackData.bytes.data());
        const auto record = djinterop::engine::v3::track_data_blob::from_blob(
            std::vector<std::byte>(start, start + after.trackData.bytes.size()));
        check(after.key.integer == 7 && record.key == 7, "13. the key stays the row's, in the record too");
    }
    // The row's write failing after the overview file went down: the file
    // goes again, so the row is not left holding a file and nothing else.
    {
        const Stick stick = freshStick("analysed-nothing-stored-write-fails");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 1 WHERE id = 9");
        exec(stick.mdb, "CREATE TRIGGER refuse BEFORE UPDATE ON PerformanceData BEGIN SELECT RAISE(ABORT, 'refused'); END");
        const EngineAnalysisColumns before = snapshot(stick, 9);
        AnalysisImportOptions options = keyed("k9");
        options.overwritePlayerWaveforms = false;
        options.fileSampleRateHz = 44100.0;
        options.fileSampleCount = 7938000;
        bool threw = false;
        try {
            writer.importAnalysis("9", analysisOf(180.0, 102.0, 3), options);
        } catch (const std::exception &) {
            threw = true;
        }
        check(threw, "13. the refused write throws");
        check(!fs::exists(stick.library / pathFromUtf8(overviewPath(9))), "13. and its overview file is gone again");
        check(snapshot(stick, 9) == before, "13. the row as it was");
    }
    // Left as it is: no length to go by, or the grid alone asked for.
    {
        const Stick stick = freshStick("analysed-nothing-stored-left");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 1 WHERE id = 9");
        const EngineAnalysisColumns before = snapshot(stick, 9);
        AnalysisImportOptions options = keyed("k9");
        options.overwritePlayerWaveforms = false;  // no file rate: its length cannot be known
        const auto r = writer.importAnalysis("9", analysisOf(180.0, 102.0, 3), options);
        check(r.grid.outcome == Outcome::RowNotAnalysed && r.waveform == Waveform::NoSampleCount && !r.completedRow
                  && r.analysedNothingStored,
              "13. no length: left, not unreadable");
        options.fileSampleRateHz = 44100.0;
        options.fileSampleCount = 7938000;
        options.waveforms = false;
        const auto gridOnly = writer.importAnalysis("9", analysisOf(180.0, 102.0, 3), options);
        check(gridOnly.grid.outcome == Outcome::RowNotAnalysed && !gridOnly.completedRow && gridOnly.analysedNothingStored,
              "13. grids only: left, not completed");
        BeatGridWriteOptions grid;
        grid.unanalysed = UnanalysedRowGrid::Fill;
        grid.fileSampleRateHz = 44100.0;
        grid.fileDurationMs = 180000.0;
        grid.keepKey = "k9";
        const auto fill = writer.writeBeatGrid("9", analysisOf(180.0, 102.0, 3).beats, grid);
        check(fill.outcome == Outcome::RowNotAnalysed && fill.analysedNothingStored,
              "13. a grid-only fill leaves it: a grid under the raised flag would pass for the player's");
        check(snapshot(stick, 9) == before, "13. left: the row is untouched");
    }
    // Anything of an analysis there: not this shape, unreadable as before.
    for (const std::string what : {"a record", "an overview file", "beat data that does not decode"}) {
        const Stick stick = freshStick("analysed-not-nothing");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        exec(stick.mdb, "UPDATE Track SET isAnalyzed = 1 WHERE id = 9");
        if (what == "a record") {
            exec(stick.mdb, "UPDATE PerformanceData SET trackData = (SELECT trackData FROM PerformanceData WHERE "
                            "trackId = 14) WHERE trackId = 9");
        } else if (what == "an overview file") {
            const fs::path file = stick.library / pathFromUtf8(overviewPath(9));
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << synthetic(3000, 4);
        } else {
            exec(stick.mdb, "UPDATE PerformanceData SET beatData = x'00010203' WHERE trackId = 9");
        }
        const EngineAnalysisColumns before = snapshot(stick, 9);
        AnalysisImportOptions options = keyed("k9");
        options.fileSampleRateHz = 44100.0;
        options.fileSampleCount = 7938000;
        const auto r = writer.importAnalysis("9", analysisOf(180.0, 102.0, 3), options);
        check(r.grid.outcome == Outcome::RowUnreadable && r.waveform == Waveform::RowUnreadable
                  && !r.analysedNothingStored,
              "13. " + what + ": still unreadable");
        check(snapshot(stick, 9) == before, "13. " + what + ": left alone");
    }
    // An MP3 carrying rekordbox's import mark: the cues and the mark are
    // handled exactly as on the same row the player never analysed.
    {
        std::vector<std::string> outcomes;
        for (const std::string flag : {"1", "0"}) {
            const Stick stick = freshStick("analysed-nothing-stored-mp3-" + flag);
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            exec(stick.mdb, "UPDATE Track SET isAnalyzed = " + flag + " WHERE id = 12");
            exec(stick.mdb, "UPDATE PerformanceData SET beatData = NULL, overviewWaveFormData = NULL, trackData = NULL,"
                            " thirdPartySourceId = 1 WHERE trackId = 12");
            AnalysisImportOptions options = keyed("k12");
            options.overwritePlayerWaveforms = false;
            options.fileSampleRateHz = 44100.0;
            options.fileSampleCount = 7938000;
            options.fileIsMp3 = true;
            const auto r = writer.importAnalysis("12", analysisOf(180.0, 108.0, 5), options);
            check(r.completedRow && r.analysedNothingStored == (flag == "1"), "13. the MP3 completed, flag " + flag);
            sqlite3 *db = nullptr;
            sqlite3_open_v2(stick.mdb.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
            sqlite3_stmt *stmt = nullptr;
            sqlite3_prepare_v2(db, "SELECT quote(thirdPartySourceId) FROM PerformanceData WHERE trackId = 12", -1, &stmt,
                               nullptr);
            std::string mark;
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                mark = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            }
            sqlite3_finalize(stmt);
            sqlite3_close(db);
            outcomes.push_back(cueColumns(stick.mdb, 12) + "|" + mark);
        }
        check(outcomes.size() == 2 && outcomes[0] == outcomes[1],
              "13. the marked MP3's cues and mark come out as on an unanalysed row");
    }

    // 14. #242. The player writes the tempo of the grid's first stretch
    //     over bpmAnalyzed when it loads the track: still the row Seabass
    //     left, for a restore and for Analyse again. Any other tempo, a bpm
    //     set by hand or a lock beside it is the DJ's. And a grid with the
    //     lead-in Seabass wrote before is the same grid, not an edit; only
    //     Analyse again writes the new one.
    const auto looseAnalysis = [](double beatMs) {
        RekordboxAnalysis a = analysisOf(240.0, 60000.0 / beatMs, 4);
        for (std::size_t i = 0; i < a.beats.size(); ++i) {
            a.beats[i].timeMs = 137.0 + beatMs * static_cast<double>(i) + (i == 1 ? -14.0 : i % 7 == 3 ? 9.0 : 0.0);
        }
        return a;
    };
    const auto beatDataOf = [](const Stick &stick) {
        const std::string bytes = snapshot(stick, 13).beatData.bytes;
        const auto *start = reinterpret_cast<const std::byte *>(bytes.data());
        return djinterop::engine::v3::beat_data_blob::from_blob(std::vector<std::byte>(start, start + bytes.size()));
    };
    const auto storeBeatData = [](const Stick &stick, const djinterop::engine::v3::beat_data_blob &blob) {
        const auto bytes = blob.to_blob();
        std::string hex;
        for (const std::byte b : bytes) {
            char two[3];
            std::snprintf(two, sizeof two, "%02x", static_cast<unsigned>(b));
            hex += two;
        }
        exec(stick.mdb, "UPDATE PerformanceData SET beatData = x'" + hex + "' WHERE trackId = 13");
    };
    const auto withOlderLeadIn = [&](const Stick &stick, const RekordboxAnalysis &a) {
        auto blob = beatDataOf(stick);
        const auto markers = domain::engineNumbered(
            domain::markersFromBeats(a.beats, blob.samples / blob.sample_rate * 1000.0, domain::LeadIn::FirstStretch).markers);
        blob.adjusted_beat_grid.clear();
        blob.is_beatgrid_set = 1;
        for (std::size_t i = 0; i < markers.size(); ++i) {
            blob.adjusted_beat_grid.push_back({markers[i].timeMs / 1000.0 * blob.sample_rate, markers[i].index,
                                               i + 1 < markers.size() ? markers[i + 1].index - markers[i].index : 0, 0});
        }
        return blob;
    };
    struct Since
    {
        std::string sql;
        bool playersOwn;
        std::string name;
        std::string original;  // the row before Seabass wrote it
        bool withTempo = true;
        bool completes = false;
    };
    for (const Since &since :
         {Since{"", true, "the player's tempo alone", ""}, Since{", bpm = 90", false, "and a bpm set by hand", ""},
          Since{", isBeatGridLocked = 1", false, "and a lock", ""},
          Since{", bpmAnalyzed = 99.5", false, "another bpmAnalyzed", ""},
          Since{", key = 7", false, "and a key set by hand where there was none", "key = NULL"},
          Since{", key = 7", false, "and another key set by hand", "key = 5"},
          Since{", key = NULL", false, "and the key cleared", "key = 5"},
          Since{"", true, "a completed row with the completion's key", "isAnalyzed = 0, key = 6", true, true},
          Since{", key = 7", false, "a completed row and a key set by hand", "isAnalyzed = 0, key = 6", true, true},
          Since{", key = NULL", false, "a completed row and the key cleared", "isAnalyzed = 0, key = 6", true, true},
          Since{"", true, "a grid copied without its tempo", "bpm = 51, bpmAnalyzed = 51.0", false}}) {
        const Stick stick = freshStick("players-tempo");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        if (!since.original.empty()) {
            exec(stick.mdb, "UPDATE Track SET " + since.original + " WHERE id = 13");
        }
        const EngineAnalysisColumns before = snapshot(stick, 13);
        AnalysisImportOptions options = keyed("k13");
        options.tempoWithGrid = since.withTempo;
        if (since.completes) {
            options.fileSampleRateHz = 48000.0;
            options.fileSampleCount = 11520000;
        }
        const auto written = writer.importAnalysis("13", looseAnalysis(585.0), options);
        check(written.completedRow == since.completes && written.keptEngineAnalysis, "14. completed and kept, " + since.name);
        check(!since.completes || snapshot(stick, 13).key.integer == 5, "14. the completion's key, " + since.name);
        check(written.grid.outcome == Outcome::Written && written.grid.markers > 3, "14. a followed grid written");
        const auto blob = beatDataOf(stick);
        const auto &grid = blob.adjusted_beat_grid;
        const double first = 60.0 * blob.sample_rate * static_cast<double>(grid[1].beat_number - grid[0].beat_number)
            / (grid[1].sample_offset - grid[0].sample_offset);
        check(std::abs(first - 60000.0 / 585.0) < 0.01, "14. its first stretch at the track's tempo: " + std::to_string(first));
        char tempo[64];
        std::snprintf(tempo, sizeof tempo, "%.9f", first);
        const bool other = since.sql.find("bpmAnalyzed") != std::string::npos;
        exec(stick.mdb, "UPDATE Track SET " + (other ? since.sql.substr(2) : "bpmAnalyzed = " + std::string(tempo) + since.sql)
                            + " WHERE id = 13");
        const auto restored = writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow());
        check(restored.outcome == (since.playersOwn ? Restore::Restored : Restore::ChangedSince),
              "14. restore, " + since.name + ": " + restored.reason);
        check((snapshot(stick, 13) == before) == since.playersOwn, "14. the row after it, " + since.name);
    }
    {
        // As on the stick the ticket is about: the lead-in from before, and
        // the player's tempo from that one's first stretch.
        const Stick stick = freshStick("older-lead-in");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const RekordboxAnalysis loose = looseAnalysis(585.0);
        AnalysisImportOptions again = keyed("k13");
        again.tempoWithGrid = true;
        writer.importAnalysis("13", loose, again);
        const EngineAnalysisColumns original = store.find("k13").entry.original;
        storeBeatData(stick, withOlderLeadIn(stick, loose));
        exec(stick.mdb, "UPDATE Track SET bpmAnalyzed = 105.104 WHERE id = 13");
        const EngineAnalysisColumns old = snapshot(stick, 13);
        AnalysisImportOptions copy = keyed("k13");
        copy.differingIsConflict = true;
        check(writer.importAnalysis("13", loose, copy).grid.outcome == Outcome::AlreadySame,
              "14. the same grid with the older lead-in is the same");
        check(snapshot(stick, 13).beatData == old.beatData, "14. and is not written");
        const auto renewed = writer.importAnalysis("13", loose, again);
        check(renewed.grid.outcome == Outcome::Written, "14. Analyse again writes the new lead-in");
        check(std::abs(snapshot(stick, 13).bpmAnalyzed.real - 60000.0 / 585.0) < 0.01, "14. and the tempo");
        check(store.find("k13").entry.original.trackData == original.trackData
                  && store.find("k13").entry.original.bpmAnalyzed == original.bpmAnalyzed,
              "14. what was kept is still the player's own analysis");
        check(writer.importAnalysis("13", loose, again).grid.outcome == Outcome::AlreadySame, "14. and then it is the same");
    }

    // 14. An overview file that cannot be looked at.
    for (const bool atRestore : {false, true}) {
        const std::string what = std::string("14. at the ") + (atRestore ? "restore" : "copy") + ": ";
        const Stick stick = freshStick(atRestore ? "unlookable-restore" : "unlookable-copy");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        if (atRestore) {
            check(writer.importAnalysis("13", first, keyed("k13")).keptEngineAnalysis, what + "kept first");
        }
        const auto columns = [&] {
            std::string error;
            const auto row = readEngineAnalysisRow(stick.mdb, 13, &error);
            if (!row) {
                throw std::runtime_error(error);
            }
            return row->columns;
        };
        const EngineAnalysisColumns columnsBefore = columns();
        const fs::path file = stick.library / pathFromUtf8(overviewPath(13));
        fs::create_directories(file.parent_path());
        if (!testing::makeUnlookable(file)) {
            continue;
        }
        std::string said;
        try {
            if (atRestore) {
                writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow());
            } else {
                writer.importAnalysis("13", first, keyed("k13"));
            }
        } catch (const std::runtime_error &e) {
            said = e.what();
        }
        check(said.find(overviewPath(13).substr(overviewPath(13).rfind('/') + 1)) != std::string::npos,
              what + "fails, naming the file: " + said);
        check(fs::is_symlink(file), what + "the file is left as it is");
        check(store.find("k13").status == (atRestore ? Status::Found : Status::None), what + "the entry as it was");
        check(columns() == columnsBefore, what + "the row as it was");
    }

    // 15. A kept entry that cannot be looked at, at Let the Player Analyse Again.
    {
        const Stick stick = freshStick("unlookable-entry");
        StickKeptEngineAnalysisStore store(stick.root);
        auto writer = writerFor(stick, store);
        const fs::path file = infrastructure::local::keptEngineAnalysisFile(stick.root, "k13");
        fs::create_directories(file.parent_path());
        if (testing::makeUnlookable(file)) {
            const EngineAnalysisColumns before = snapshot(stick, 13);
            const auto r = writer.letPlayerAnalyseAgain("13", "k13");
            check(r.outcome == LetPlayerAnalyseResult::Outcome::CannotKeep && !r.reason.empty() && !r.clearedDamagedEntry
                      && snapshot(stick, 13) == before,
                  "15. the row is left alone and said, nothing called cleared: " + r.reason);
            check(fs::is_symlink(file), "15. what is under the entry's name is left");
        }
    }

    // 16. Entries that are not damaged: a newer Seabass's, one too large to
    //     read, one that cannot be read now. Never cleared, never offered
    //     to be.
    for (const std::string what : {"newer format", "oversized", "unlookable"}) {
        for (const bool analysed : {true, false}) {
            const std::string tag = "16. " + what + (analysed ? ", analysed row: " : ", row with the flag down: ");
            const Stick stick = freshStick("not-damaged-" + std::to_string(what.size()) + (analysed ? "-a" : "-f"));
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            if (!analysed) {
                exec(stick.mdb, "UPDATE Track SET isAnalyzed = 0 WHERE id = 15");
            }
            const fs::path file = infrastructure::local::keptEngineAnalysisFile(stick.root, "k15");
            fs::create_directories(file.parent_path());
            if (what == "newer format") {
                std::ofstream(file, std::ios::binary) << "seabass-engine-analysis\t4\nsomething newer\n";
            } else if (what == "oversized") {
                std::ofstream(file, std::ios::binary) << "seabass-engine-analysis\t3\n";
                fs::resize_file(file, 17u * 1024u * 1024u);
            } else if (!testing::makeUnlookable(file)) {
                continue;
            }
            const auto facts = writer.engineAnalysisFacts("15", "k15");
            check(facts.kept
                      == (what == "unlookable" ? EngineAnalysisFacts::Kept::Unread : EngineAnalysisFacts::Kept::Foreign),
                  tag + "kept, not called damaged");
            for (const bool preview : {true, false}) {
                LetPlayerAnalyseOptions options;
                options.previewOnly = preview;
                const auto r = writer.letPlayerAnalyseAgain("15", "k15", options);
                check(!r.clearedDamagedEntry, tag + "nothing cleared" + (preview ? " (preview)" : ""));
                check(r.outcome
                          == (analysed ? LetPlayerAnalyseResult::Outcome::CannotKeep
                                       : LetPlayerAnalyseResult::Outcome::NotAnalysed),
                      tag + "an analysed row is left alone" + (preview ? " (preview)" : ""));
            }
            check(fs::exists(fs::symlink_status(file)), tag + "the file is still there");
        }
    }

    // 16. (#453) The player's grid back only where it moves no beat from
    // under a cue point set on today's grid.
    {
        using namespace testing::restore453;
        // The beats of a row's grid, in ms on Engine's timeline, from 0 to
        // its end.
        const auto beatsOf = [](const EngineAnalysisColumns &row) {
            const std::string &bytes = row.beatData.bytes;
            const auto *start = reinterpret_cast<const std::byte *>(bytes.data());
            const auto blob =
                djinterop::engine::v3::beat_data_blob::from_blob(std::vector<std::byte>(start, start + bytes.size()));
            std::vector<double> beats;
            const auto &grid = blob.adjusted_beat_grid;
            for (std::size_t i = 0; i + 1 < grid.size(); ++i) {
                const double samplesPerBeat = (grid[i + 1].sample_offset - grid[i].sample_offset)
                                              / static_cast<double>(grid[i + 1].beat_number - grid[i].beat_number);
                for (std::int64_t n = grid[i].beat_number; n < grid[i + 1].beat_number; ++n) {
                    const double ms = (grid[i].sample_offset + samplesPerBeat * static_cast<double>(n - grid[i].beat_number))
                                      / blob.sample_rate * 1000.0;
                    if (ms >= 0.0 && ms <= blob.samples / blob.sample_rate * 1000.0) {
                        beats.push_back(ms);
                    }
                }
            }
            return beats;
        };
        const auto nearest = [](const std::vector<double> &beats, double ms) {
            double best = 1e9;
            for (const double beat : beats) {
                best = std::min(best, std::abs(beat - ms));
            }
            return best;
        };
        struct Row
        {
            std::string what;
            double gridShiftMs;   // C is P this much later
            double cueFromCMs;    // the hot cue this far before C's beat
            bool cueOnP;          // or exactly on P's beat
            bool objects;
        };
        const double quarterBeat = 125.0;  // row 13 is a 120 BPM click
        const std::vector<Row> rows = {
            {"a cue an old copy stranded (on P's beat, a quarter beat off C)", quarterBeat, 0.0, true, false},
            {"a cue on C's beat, a quarter beat off P", quarterBeat, 0.0, false, true},
            {"a cue 19 ms beside C's beat, far off P", quarterBeat, 19.0, false, true},
            {"a cue 21 ms beside C's beat, far off P", quarterBeat, 21.0, false, false},
            {"a cue on C's beat, 4 ms further on P", 4.0, 0.0, false, false},
            {"a cue on C's beat, 6 ms further on P", 6.0, 0.0, false, true},
        };
        constexpr std::size_t CueBeat = 40;  // 20 s in
        int number = 0;
        for (const Row &row : rows) {
            const std::string tag = "16 (" + row.what + "): ";
            const Stick stick = freshStick("over-cues-" + std::to_string(++number));
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const EngineAnalysisColumns player = snapshot(stick, 13);
            const std::vector<double> p = beatsOf(player);
            if (p.size() <= CueBeat + 4 || writer.cueTimelineShiftMs("13") != 0.0) {
                check(false, tag + "row 13 is a grid of the player's with no lead-in");
                continue;
            }
            RekordboxAnalysis copy = analysisOf(240.0, 120.0, 3);
            copy.beats.clear();
            for (std::size_t i = 0; i < p.size(); ++i) {
                copy.beats.push_back({p[i] + row.gridShiftMs, static_cast<int>(i % 4 + 1)});
            }
            check(writer.importAnalysis("13", copy, keyed("k13")).grid.outcome == Outcome::Written,
                  tag + "the copy goes in");
            const std::vector<double> c = beatsOf(snapshot(stick, 13));
            const double cBeat = p[CueBeat] + row.gridShiftMs;
            if (nearest(c, cBeat) > 0.5) {
                check(false, tag + "C is P moved by the shift");
                continue;
            }
            const double cueMs = row.cueOnP ? p[CueBeat] : cBeat - row.cueFromCMs;
            domain::CuePoint cue;
            cue.kind = domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 1;
            cue.positionMs = cueMs;
            cue.color = "#FF0000";
            writer.writeHotCues("13", {cue});
            const EngineAnalysisColumns today = snapshot(stick, 13);
            const std::string cuesToday = cueColumns(stick.mdb, 13);
            const auto preview = writer.restoreEngineAnalysis("13", "k13", {false, true}, application::CuesToMeasure::rowsNow());
            const auto restored = writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow());
            check(preview.outcome == restored.outcome, tag + "the preview says what the restore does");
            if (row.objects) {
                check(restored.outcome != Restore::Restored, tag + "not restored: it would move the beat from under the cue");
                check(snapshot(stick, 13) == today && cueColumns(stick.mdb, 13) == cuesToday,
                      tag + "the row byte for byte as it was");
                check(store.find("k13").status == Status::Found, tag + "the kept entry stays");
#if SEABASS_HAS_RESTORE_OVER_CUES
                check(restored.outcome == CuesOffBeat && restored.reason.find(MovesBeatUnder) != std::string::npos
                          && restored.reason.find("1 cue point") != std::string::npos,
                      tag + "CuesOffBeat, naming one cue point: " + restored.reason);
                EngineAnalysisRestoreOptions anyway;
                setOverCues(anyway, true);
                check(writer.restoreEngineAnalysis("13", "k13", anyway, application::CuesToMeasure::rowsNow()).outcome == Restore::Restored
                          && snapshot(stick, 13).beatData == player.beatData,
                      tag + "restored with \"Restore the grid anyway\"");
#endif
            } else {
                check(restored.outcome == Restore::Restored, tag + "restored: " + restored.reason);
                check(snapshot(stick, 13).beatData == player.beatData, tag + "the player's grid is back");
                check(cueColumns(stick.mdb, 13) == cuesToday, tag + "the cue stays where it was set");
                if (row.cueOnP) {
                    check(nearest(beatsOf(snapshot(stick, 13)), cueMs) < 0.5, tag + "and is on its beat again");
                }
            }
        }
#if SEABASS_HAS_RESTORE_OVER_CUES
        // The cues to measure have no default: every caller says them.
        static_assert(!RestoresWithoutCuesToMeasure<LibdjinteropEngineCueWriter>,
                      "restoreEngineAnalysis() takes the cues to measure with no default");
        static_assert(RestoresWithCuesToMeasure<LibdjinteropEngineCueWriter>, "and takes them");
#endif
        std::cout << "case 16 (#453: the player's grid back only where no cue point set on today's grid moves off its beat) done\n";
    }

    // 17. (#633) Let the Player Analyse Again keeps what the row has first,
    //     and leaves the DJ's own grids alone.
    {
        using Mark = LetPlayerAnalyseResult::Outcome;
        const auto blobOf = [](const EngineAnalysisColumns &row) {
            const auto *start = reinterpret_cast<const std::byte *>(row.beatData.bytes.data());
            return djinterop::engine::v3::beat_data_blob::from_blob(
                std::vector<std::byte>(start, start + row.beatData.bytes.size()));
        };
        const auto moveGrid = [&](const Stick &stick) {
            EngineAnalysisColumns moved = snapshot(stick, 13);
            auto beat = blobOf(moved);
            for (auto &marker : beat.adjusted_beat_grid) {
                marker.sample_offset += 4000.0;
            }
            const auto encoded = beat.to_blob();
            moved.beatData = application::EngineSqlValue::ofBlob(
                std::string(reinterpret_cast<const char *>(encoded.data()), encoded.size()));
            std::string error;
            check(writeEngineAnalysisColumns(stick.mdb, 13, moved, &error), "17. the DJ's move: " + error);
        };
        const auto lockGrid = [](const Stick &stick) {
            exec(stick.mdb, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = 13");
        };
        const auto waits = [](const EngineAnalysisColumns &row) {
            return row.isAnalyzed.integer == 0 && row.trackData.isNull() && row.overviewWaveFormData.isNull()
                && row.beatData.isNull();
        };
        LetPlayerAnalyseOptions look;
        look.previewOnly = true;
        LetPlayerAnalyseOptions include;
        include.includeEditedGrids = true;

        // a. A row the player analysed, nothing kept of it: kept first, the
        //    cue columns (pads, loop, main cue) byte for byte.
        {
            const Stick stick = freshStick("let-player-keeps");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            domain::CuePoint pad;
            pad.kind = domain::CuePoint::Kind::Hot;
            pad.hotCueNumber = 1;
            pad.positionMs = 1000.0;
            domain::CuePoint loop = pad;
            loop.hotCueNumber = 2;
            loop.positionMs = 2000.0;
            loop.isLoop = true;
            loop.loopEndMs = 4000.0;
            domain::CuePoint mainCue;
            mainCue.kind = domain::CuePoint::Kind::Memory;
            mainCue.positionMs = 3000.0;
            writer.writeHotCues("13", {pad, loop, mainCue});
            const EngineAnalysisColumns before = snapshot(stick, 13);
            const std::string cues = cueColumns(stick.mdb, 13);
            check(writer.letPlayerAnalyseAgain("13", "k13", look).outcome == Mark::Marked && snapshot(stick, 13) == before
                      && store.find("k13").status == Status::None,
                  "17a. a preview changes and keeps nothing");
            const auto r = writer.letPlayerAnalyseAgain("13", "k13");
            check(r.outcome == Mark::Marked && r.keptEngineAnalysis && !r.needsAnswer(), "17a. marked, and kept: " + r.reason);
            check(waits(snapshot(stick, 13)), "17a. the row waits for the player's analysis");
            const auto kept = store.find("k13");
            check(kept.status == Status::Found && kept.entry.original == before, "17a. the kept analysis is the row's");
            check(cueColumns(stick.mdb, 13) == cues, "17a. the pads, the loop and the main cue stay");
            check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::rowsNow()).outcome
                          == Restore::Restored
                      && snapshot(stick, 13) == before,
                  "17a. and can be put back whole");
        }

        // b. Locked, and moved: left alone unless asked for.
        for (const bool lock : {true, false}) {
            const std::string tag = lock ? "17b (locked). " : "17b (moved). ";
            const Stick stick = freshStick(lock ? "let-player-locked" : "let-player-moved");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            lock ? lockGrid(stick) : moveGrid(stick);
            const EngineAnalysisColumns before = snapshot(stick, 13);
            for (const LetPlayerAnalyseOptions &options : {look, LetPlayerAnalyseOptions{}}) {
                const auto r = writer.letPlayerAnalyseAgain("13", "k13", options);
                check(r.outcome == Mark::GridSetOnPlayer && r.gridLocked == lock && r.gridMoved == !lock
                          && r.reason.find(lock ? "locked" : "moved") != std::string::npos,
                      tag + "left alone, saying why: " + r.reason);
                check(snapshot(stick, 13) == before && store.find("k13").status == Status::None, tag + "nothing written");
            }
            const auto r = writer.letPlayerAnalyseAgain("13", "k13", include);
            check(r.outcome == Mark::Marked && r.keptEngineAnalysis && r.needsAnswer(), tag + "asked for: marked, kept");
            check(r.notKept == LetPlayerAnalyseResult::NotKept::Nothing, tag + "nothing of it said not to be kept");
            check(waits(snapshot(stick, 13)) && store.find("k13").entry.original == before, tag + "the DJ's grid is kept");
            check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::notChecked("test")).outcome
                          == Restore::Restored
                      && snapshot(stick, 13) == before,
                  tag + "and comes back, lock and all");
        }

        // c. A grid that is Seabass's (the ledger), or rekordbox's already.
        for (const bool ledger : {true, false}) {
            const Stick stick = freshStick(ledger ? "let-player-ledger" : "let-player-same");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const std::string grid = writer.importAnalysis("13", first, keyed("k13")).grid.gridFingerprint;
            check(writer.letPlayerAnalyseAgain("13", "k13", look).outcome == Mark::GridSetOnPlayer,
                  "17c. unknown, it is taken for the DJ's");
            LetPlayerAnalyseOptions known;
            (ledger ? known.ownGridFingerprint : known.rekordboxGridFingerprint) = grid;
            const auto r = writer.letPlayerAnalyseAgain("13", "k13", known);
            check(r.outcome == Mark::Marked && !r.needsAnswer(), "17c. known, it is no edit");
        }

        // d. In a player between the check and the save.
        {
            const Stick stick = freshStick("let-player-locked-since");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            check(writer.letPlayerAnalyseAgain("13", "k13", look).outcome == Mark::Marked, "17d. free at the check");
            lockGrid(stick);
            const EngineAnalysisColumns before = snapshot(stick, 13);
            check(writer.letPlayerAnalyseAgain("13", "k13").outcome == Mark::GridSetOnPlayer && snapshot(stick, 13) == before,
                  "17d. locked since: left alone");
        }

        // e. No keep, no mark: the store refuses, or there is no key.
        {
            const Stick stick = freshStick("let-player-keep-fails");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const EngineAnalysisColumns before = snapshot(stick, 13);
            store.setBeforeChange([](const std::string &) { throw std::runtime_error("the stick refused"); });
            const auto refused = writer.letPlayerAnalyseAgain("13", "k13");
            check(refused.outcome == Mark::CannotKeep && refused.reason.find("the stick refused") != std::string::npos
                      && snapshot(stick, 13) == before,
                  "17e. the store refuses: left alone, saying so: " + refused.reason);
            store.setBeforeChange({});
            for (const std::string file : {"", "/music/N1.flac"}) {
                LetPlayerAnalyseOptions elsewhere;
                elsewhere.rekordboxFile = file;
                const auto noKey = writer.letPlayerAnalyseAgain("13", "", elsewhere);
                check(noKey.outcome == Mark::CannotKeep
                          && noKey.reason.starts_with(file.empty() ? "rekordbox names no file of it on this stick,"
                                                                   : "rekordbox's file of it is not on this stick but at "
                                                                     "/music/N1.flac,")
                          && noKey.obstacle == LetPlayerAnalyseResult::Obstacle::FileElsewhere
                          && snapshot(stick, 13) == before,
                      "17e. no key: left alone, saying so: " + noKey.reason);
            }
        }

        // f. The DJ moved the grid Seabass copied: the kept original, the
        //    player's analysis, takes the DJ's grid.
        {
            const Stick stick = freshStick("let-player-moved-copy");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const EngineAnalysisColumns player = snapshot(stick, 13);
            LetPlayerAnalyseOptions options = include;
            options.ownGridFingerprint = writer.importAnalysis("13", first, keyed("k13")).grid.gridFingerprint;
            moveGrid(stick);
            const auto dj = blobOf(snapshot(stick, 13));
            const auto r = writer.letPlayerAnalyseAgain("13", "k13", options);
            const auto kept = store.find("k13");
            check(r.outcome == Mark::Marked && r.gridMoved && r.keptEngineAnalysis && kept.status == Status::Found,
                  "17f. marked, the DJ's grid kept: " + r.reason);
            if (kept.status == Status::Found) {
                check(blobOf(kept.entry.original).adjusted_beat_grid == dj.adjusted_beat_grid
                          && kept.entry.original.trackData == player.trackData,
                      "17f. beside the player's own analysis");
            }
        }

        // g. A damaged entry is cleared, and what the row has now is kept.
        {
            const Stick stick = freshStick("let-player-damaged-kept");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const fs::path file = infrastructure::local::keptEngineAnalysisFile(stick.root, "k13");
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << "seabass-engine-analysis\t3\ndamaged";
            const EngineAnalysisColumns before = snapshot(stick, 13);
            check(writer.letPlayerAnalyseAgain("13", "k13", look).outcome == Mark::Marked, "17g. a preview would mark");
            const auto r = writer.letPlayerAnalyseAgain("13", "k13");
            check(r.outcome == Mark::Marked && r.clearedDamagedEntry && r.keptEngineAnalysis, "17g. cleared, then kept");
            const auto kept = store.find("k13");
            check(kept.status == Status::Found && kept.entry.original == before, "17g. the row's analysis in its place");
        }
        using NotKept = LetPlayerAnalyseResult::NotKept;
        LetPlayerAnalyseOptions lookIncluded = include;
        lookIncluded.previewOnly = true;

        // h. A grid Seabass copied, locked since: said not to be kept, in
        //    the preview as in the write; the original kept at the copy
        //    stays. Also where only the kept entry knows the grid.
        for (const bool ledger : {true, false}) {
            const std::string tag = ledger ? "17h. " : "17h (ledger lost). ";
            const Stick stick = freshStick(ledger ? "let-player-copied-locked" : "let-player-copied-locked-no-ledger");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const EngineAnalysisColumns player = snapshot(stick, 13);
            const std::string grid = writer.importAnalysis("13", first, keyed("k13")).grid.gridFingerprint;
            lockGrid(stick);
            LetPlayerAnalyseOptions options = lookIncluded;
            if (ledger) {
                options.ownGridFingerprint = grid;
            }
            const auto said = writer.letPlayerAnalyseAgain("13", "k13", options);
            check(said.outcome == Mark::Marked && said.gridLocked && said.notKept == NotKept::SeabassGrid,
                  tag + "the preview says the grid is not kept");
            options.previewOnly = false;
            const auto r = writer.letPlayerAnalyseAgain("13", "k13", options);
            check(r.outcome == Mark::Marked && !r.keptEngineAnalysis && r.notKept == NotKept::SeabassGrid,
                  tag + "and the write");
            const auto kept = store.find("k13");
            check(kept.status == Status::Found && kept.entry.original == player, tag + "the player's original stays");
        }

        // i. A row Seabass completed itself, locked since: nothing kept, and
        //    said.
        {
            const Stick stick = freshStick("let-player-completed-locked");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            AnalysisImportOptions complete = keyed("k9");
            complete.fileSampleRateHz = 44100.0;
            complete.fileSampleCount = 7938000;
            const auto done = writer.importAnalysis("9", analysisOf(180.0, 102.0, 3), complete);
            check(done.completedRow, "17i. row 9 is completed");
            exec(stick.mdb, "UPDATE Track SET isBeatGridLocked = 1 WHERE id = 9");
            LetPlayerAnalyseOptions options = lookIncluded;
            options.ownGridFingerprint = done.grid.gridFingerprint;
            const auto said = writer.letPlayerAnalyseAgain("9", "k9", options);
            check(said.outcome == Mark::Marked && said.notKept == NotKept::SeabassGrid, "17i. the preview says it");
            options.previewOnly = false;
            const auto r = writer.letPlayerAnalyseAgain("9", "k9", options);
            check(r.outcome == Mark::Marked && r.notKept == NotKept::SeabassGrid && !r.keptEngineAnalysis
                      && store.find("k9").status == Status::None,
                  "17i. nothing is kept, and that is said");
        }

        // j. Beat data that cannot be read, no lock: asked about. With
        //    nothing kept before it is kept as it is; with an original kept,
        //    that one stays and the unreadable data is said not to be kept.
        for (const bool keptBefore : {false, true}) {
            const std::string tag = keptBefore ? "17j (kept before). " : "17j. ";
            const Stick stick = freshStick(keptBefore ? "let-player-unreadable-kept" : "let-player-unreadable");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const EngineAnalysisColumns player = snapshot(stick, 13);
            if (keptBefore) {
                writer.importAnalysis("13", first, keyed("k13"));
            }
            exec(stick.mdb, "UPDATE PerformanceData SET beatData = x'0102030405' WHERE trackId = 13");
            const EngineAnalysisColumns before = snapshot(stick, 13);
            const auto left = writer.letPlayerAnalyseAgain("13", "k13");
            check(left.outcome == Mark::GridSetOnPlayer && left.gridUnreadable
                      && left.reason.find("cannot be read") != std::string::npos && snapshot(stick, 13) == before,
                  tag + "left alone, saying why: " + left.reason);
            const auto r = writer.letPlayerAnalyseAgain("13", "k13", include);
            check(r.outcome == Mark::Marked && r.keptEngineAnalysis == !keptBefore
                      && r.notKept == (keptBefore ? NotKept::UnreadableData : NotKept::Nothing),
                  tag + "asked for, it is marked: " + r.reason);
            const auto kept = store.find("k13");
            check(kept.status == Status::Found && kept.entry.original == (keptBefore ? player : before),
                  tag + "what is kept");
        }
        // k. Copied, moved on the player, then a copy that leaves the grid and
        //    writes the waveform: the kept original has the DJ's grid by then.
        //    `recordedAsOurs`: the entry as Seabass wrote it before the fix,
        //    the row with the DJ's grid in it recorded as Seabass's own.
        //    `gridsOff`: the first copy wrote the waveform alone, so that the
        //    entry names no grid of Seabass's at all.
        AnalysisImportOptions copyAgain = keyed("k13");
        const auto movedThenWaveform = [&](const Stick &stick, StickKeptEngineAnalysisStore &store,
                                           LibdjinteropEngineCueWriter &writer, bool recordedAsOurs,
                                           const std::string &tag, bool gridsOff = false) {
            const EngineAnalysisColumns player = snapshot(stick, 13);
            AnalysisImportOptions firstCopy = keyed("k13");
            firstCopy.grids = !gridsOff;
            const std::string written = writer.importAnalysis("13", first, firstCopy).grid.gridFingerprint;
            copyAgain.ownGridFingerprint = gridsOff ? std::nullopt : std::optional<std::string>(written);
            check(store.find("k13").entry.seabassGrids.empty() == gridsOff, tag + "the grids Seabass wrote");
            moveGrid(stick);
            const EngineAnalysisColumns moved = snapshot(stick, 13);
            const auto r = writer.importAnalysis("13", second, copyAgain);
            check(r.grid.outcome == Outcome::RowEditedOnEngine && r.waveform == Waveform::Written && r.keptEngineAnalysis,
                  tag + "the waveform is written, the grid left and kept");
            check(snapshot(stick, 13).beatData == moved.beatData, tag + "the row's grid is untouched");
            auto entry = store.find("k13").entry;
            check(blobOf(entry.original).adjusted_beat_grid == blobOf(moved).adjusted_beat_grid
                      && blobOf(entry.original).default_beat_grid == blobOf(player).default_beat_grid
                      && entry.original.trackData == player.trackData
                      && entry.original.overviewWaveFormData == player.overviewWaveFormData
                      && entry.original.overviewFile == player.overviewFile,
                  tag + "the kept original has the DJ's grid, the rest as it was");
            const std::string dj = engineGridFingerprint(moved);
            check(std::find(entry.seabassGrids.begin(), entry.seabassGrids.end(), dj) == entry.seabassGrids.end(),
                  tag + "never recorded as a grid of Seabass's");
            if (recordedAsOurs) {
                entry.original = player;
                store.keep(entry);
            }
            return blobOf(moved).adjusted_beat_grid;
        };
        {
            const std::string tag = "17k (restore). ";
            const Stick stick = freshStick("waveform-only-restore");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const EngineAnalysisColumns player = snapshot(stick, 13);
            const auto dj = movedThenWaveform(stick, store, writer, false, tag);
            check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::notChecked("test")).outcome
                      == Restore::Restored,
                  tag + "it goes back");
            const EngineAnalysisColumns back = snapshot(stick, 13);
            check(blobOf(back).adjusted_beat_grid == dj && back.trackData == player.trackData
                      && back.overviewWaveFormData == player.overviewWaveFormData && back.overviewFile == player.overviewFile,
                  tag + "the player's analysis, with the grid the DJ moved");
        }
        for (const auto &[recordedAsOurs, gridsOff] :
             {std::pair{false, false}, std::pair{true, false}, std::pair{false, true}, std::pair{true, true}}) {
            const std::string tag = std::string("17k") + (recordedAsOurs ? " (recorded before the fix)" : "")
                + (gridsOff ? " (waveforms alone)" : "") + ". ";
            const Stick stick = freshStick(std::string("waveform-only") + (recordedAsOurs ? "-old-record" : "-analyse")
                                           + (gridsOff ? "-grids-off" : ""));
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            const auto dj = movedThenWaveform(stick, store, writer, recordedAsOurs, tag, gridsOff);
            if (recordedAsOurs) {
                // Restore does not take the DJ's grid for Seabass's either.
                const EngineAnalysisColumns before = snapshot(stick, 13);
                const auto entry = store.find("k13").entry;
                for (const bool preview : {true, false}) {
                    application::EngineAnalysisRestoreOptions restore;
                    restore.previewOnly = preview;
                    const auto left =
                        writer.restoreEngineAnalysis("13", "k13", restore, application::CuesToMeasure::notChecked("test"));
                    check(left.outcome == Restore::ChangedSince
                              && left.reason.find("changed on the player") != std::string::npos,
                          tag + "a restore leaves the row, saying why: " + left.reason);
                }
                check(snapshot(stick, 13) == before && store.find("k13").entry == entry, tag + "and changes nothing");
            }
            LetPlayerAnalyseOptions options = lookIncluded;
            options.ownGridFingerprint = copyAgain.ownGridFingerprint;
            const auto said = writer.letPlayerAnalyseAgain("13", "k13", options);
            check(said.outcome == Mark::Marked && said.gridMoved && said.notKept == NotKept::Nothing,
                  tag + "the preview says all of it is kept");
            options.previewOnly = false;
            const auto r = writer.letPlayerAnalyseAgain("13", "k13", options);
            check(r.outcome == Mark::Marked && r.notKept == NotKept::Nothing, tag + "and so does the write: " + r.reason);
            const auto kept = store.find("k13");
            check(kept.status == Status::Found && blobOf(kept.entry.original).adjusted_beat_grid == dj, tag + "and it is");
            check(writer.restoreEngineAnalysis("13", "k13", {}, application::CuesToMeasure::notChecked("test")).outcome
                          == Restore::Restored
                      && blobOf(snapshot(stick, 13)).adjusted_beat_grid == dj,
                  tag + "then it can be put back");
        }

        // l. The kept original has no beat data the DJ's grid fits: the
        //    waveform is not written, in a preview as in the write.
        {
            const Stick stick = freshStick("waveform-only-does-not-fit");
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            AnalysisImportOptions options = keyed("k13");
            options.ownGridFingerprint = writer.importAnalysis("13", first, keyed("k13")).grid.gridFingerprint;
            auto entry = store.find("k13").entry;
            auto beat = blobOf(entry.original);
            beat.sample_rate *= 2.0;
            const auto encoded = beat.to_blob();
            entry.original.beatData = application::EngineSqlValue::ofBlob(
                std::string(reinterpret_cast<const char *>(encoded.data()), encoded.size()));
            store.keep(entry);
            moveGrid(stick);
            const EngineAnalysisColumns before = snapshot(stick, 13);
            for (const bool preview : {true, false}) {
                options.previewOnly = preview;
                const auto r = writer.importAnalysis("13", second, options);
                check(r.waveform == Waveform::CannotKeepEngines && r.grid.outcome == Outcome::RowEditedOnEngine,
                      std::string("17l. ") + (preview ? "the preview" : "the write") + " leaves the waveform");
            }
            check(snapshot(stick, 13) == before && store.find("k13").entry == entry, "17l. nothing is written");
        }

        // m. The row's grid is rekordbox's, and neither the ledger nor the
        //    entry knows it, on a row changed since: the kept original, with
        //    a grid the DJ moved in it, does not give way to it. Also of an
        //    MP3, whose grid lies elsewhere on Engine's timeline.
        for (const auto &[grids, mp3] :
             {std::pair{true, false}, std::pair{false, false}, std::pair{true, true}, std::pair{false, true}}) {
            const std::string tag =
                std::string("17m") + (grids ? "" : " (waveforms alone)") + (mp3 ? " (MP3)" : "") + ". ";
            const Stick stick = freshStick(std::string("waveform-only-same-grid") + (grids ? "" : "-not-asked")
                                           + (mp3 ? "-mp3" : ""));
            StickKeptEngineAnalysisStore store(stick.root);
            auto writer = writerFor(stick, store);
            if (mp3) {
                exec(stick.mdb, "UPDATE Track SET path = '../Contents/N1.mp3' WHERE id = 13");
                domain::Mp3LeadIn leadIn;
                leadIn.infoFrame = true;
                leadIn.tag = domain::Mp3LeadIn::Tag::Lame;
                leadIn.lameCrcValid = true;
                leadIn.encoderDelay = 611;
                leadIn.infoFrameModeMatchesAudio = true;
                leadIn.sampleRate = 44100;
                leadIn.samplesPerFrame = 1152;
                writer.setLeadInSource([leadIn](const std::string &) { return std::optional<domain::Mp3LeadIn>(leadIn); });
                check(std::abs(writer.cueTimelineShiftMs("13")) > 10.0, tag + "the file has a shift");
            }
            moveGrid(stick);
            const EngineAnalysisColumns player = snapshot(stick, 13);
            AnalysisImportOptions options = keyed("k13");
            options.overwriteEngineEdits = true;
            writer.importAnalysis("13", first, options);
            auto entry = store.find("k13").entry;
            check(entry.original == player, tag + "the DJ's grid is kept");
            entry.seabassGrids = {std::string(64, 'a')};
            store.keep(entry);
            exec(stick.mdb, "UPDATE Track SET key = 11 WHERE id = 13");
            fs::remove(stick.library / pathFromUtf8(overviewPath(13)));
            options.overwriteEngineEdits = false;
            options.grids = grids;
            const auto r = writer.importAnalysis("13", first, options);
            check(r.waveform == Waveform::Written, tag + "the overview file is put right");
            check(store.find("k13").entry.original == player, tag + "the kept original stays");
        }
        std::cout << "case 17 (#633: Let the Player Analyse Again keeps first, and leaves the DJ's grids) done\n";
    }

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "engine_analysis_keep_test: all checks passed\n";
    return 0;
}
