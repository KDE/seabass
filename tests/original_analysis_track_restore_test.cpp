// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Restore original analysis of one track, from its row's menu, and the
// kept original read back for the zoomed waveform's "Original" side
// (OriginalAnalysisController::restoreOriginalAnalysisOfTrack,
// keptOriginalOf, cachedKeptWhose; gui/original_analysis_view.hpp), on a
// copy of the anonymised fixture stick with the real edit session, no real
// audio (synthetic WAVs) and no real stick. Set up as
// original_analysis_restore_test sets up its tracks: imported by Seabass,
// then made to stand for tracks rekordbox (and the player) analysed.
//
// "t one" and "t four" (playlist "Kept") have rekordbox's and the
// player's analysis kept by Analyse again, and t one a hot cue on a beat
// of rekordbox's grid that Analyse again moved; "t two" (playlist
// "Alone") rekordbox's alone by Analyse again, the player's kept beside it
// being Beat Grids & Waveforms' (its record says so); "t three" (in
// "Kept") is Seabass's alone, nothing kept; "t five" (playlist "Two
// files") has OneLibrary's row naming an analysis file of its own (B,
// beside DeviceLibrary's A, its grid 7 ms from A's), so two sets are kept,
// written back in the other order. "t six", "t seven" and "t eight"
// (playlist "Shared") have rekordbox's and the player's analysis kept, for
// the rows of another audio file naming a track's analysis file (#162).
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
// 2. What the menus say, from the names the warm listed: "both" for t one,
//    "rekordbox" for t two, nothing for t three; the playlist of t two
//    alone says rekordbox's, the mixed one does not.
// 2b. A record written again outside a save is read again by the next
//    warm (its size changed).
// 2c. What a stick's records said is forgotten when it goes, by its
//    identity or its root.
// 3. Refused while Analyse again of the track waits to be saved: left
//    alone with the reason, nothing staged.
// 4. t one alone restored: one change, staged and saved; its grid and
//    Engine's back, its kept entries gone; every other row of the three
//    databases, every column, and the other tracks' files untouched. The
//    menu's answer follows the save.
// 5. Undo Last Save: t one as before the restore, kept entries back.
// 6. t two, rekordbox's alone: rekordbox's grid back, Engine's left as it
//    was and its kept entry left for Beat Grids & Waveforms.
// 7. A track with nothing kept: refused, saying so (restoreRefused, which
//    the dialog shows), nothing staged.
// 8. t one restored with its cue switch on: the cue back on rekordbox's
//    beat in all three libraries.
// 9. A save with a track's restore that goes back (an import with a
//    folder in its way): every file and the kept store as before.
// 10. The audio file replaced (another size): the view says so and shows
//    nothing; the restore is refused at the save, nothing written.
// 11. A damaged kept entry: the view says so; the restore leaves the track
//    out with the reason, nothing staged.
// 12. t five, two kept sets in the other order: restored, each file gets
//    its own original grid back.
// 13. Two restores one after the other: the second's dialog reviews and
//    takes back its own alone, and Move all leaves the first's switch; the
//    first stays staged.
// 14. A restore of a track whose restore waits already (the same track
//    again, a track of a restored playlist, a playlist of a restored
//    track) leaves it as staged, its switch as chosen, and does not take it
//    back.
// 15. A refusal after two restores takes back neither; a save between two
//    restores leaves Take back the second's alone.
// 16. Beat Grids & Waveforms' changes of a track (Restore Engine's
//    Analysis, Copy Beat Grids) are never staged beside its restore, in
//    either order: they belong to another editor of the stick.
// 16b. t seven's export.pdb row made to name t six's .DAT: the restore of
//    t six is left alone, its reason naming t seven and the file, and so
//    is t seven's (its rows name a file its original was not kept from);
//    nothing staged, nothing of either changed.
// 16c. The same with t seven's exportLibrary.db row, then with both; then
//    the playlist: t eight restored, t six and t seven left as they were.
// 16d. A row of another file naming t eight's .DAT made after its restore
//    was staged (t seven's export.pdb row pointed at it; a row of t
//    seven's file added to exportLibrary.db, naming the .DAT, the .2EX or
//    the .DAT in small letters): refused at the save, nothing
//    written (its files, kept entries, grids, tempo, key, and every row of
//    the three databases), the summary naming both tracks once.
// 16e. More rows of t eight's own file naming its .DAT (a second export.pdb
//    row, a second OneLibrary row, one storing its path in other letters):
//    restored as before, the kept tempo in every row the restore writes.
// 16f. Analyse again of "Shared", then t seven's export.pdb row made to name t
//    eight's .DAT: t eight left alone at the save (files, tempo and key as
//    they were, the summary naming t seven), t seven's own files, tempo
//    and key as they were, t six analysed again in the same save.
// 16g. The same with t seven's OneLibrary row alone; 16h with that row
//    naming t eight's .EXT, its .2EX, and its .DAT in small letters. The
//    rows of 16f to 16h are made after staging: the save's own check.
// 16i. No row of another file: t eight, its rows of 16e included, analysed
//    again as before.
// 16l. A standing row of t seven naming t eight's .DAT, in export.pdb, in
//    exportLibrary.db, in both: Analyse again leaves t eight and t seven
//    out at its prepare, their audio not analysed, the reasons naming the
//    other; t six staged. With no such row all three are analysed (#176).
// 16j. A row of export.pdb whose analyze_path, then whose file_path,
//    cannot be read, then t seven's own analyze_path, made after t seven's
//    restore was staged: the save goes on and writes nothing (export.pdb
//    as damaged after it), the summary says, counted, that Seabass cannot
//    tell (#176).
// 16k. The same for Analyse again of "Shared" (the own row t six's): each
//    of its three tracks left alone, said once with their number.
// 18. Analyse again and Restore original analysis mirror the cue points
//     they move into every OneLibrary row naming the analysis files just
//     written, whatever spelling of the audio path the row stores (#166):
//     a second row in capitals beside the exact spelling, then two folded
//     spellings with no exact one. Each row's cue table holds what the
//     file holds after each save, not what it held before.
// 229. The path #229 was found on: a save lands, saveFinished starts the
//    warm of the kept counts, whose read holds Engine's catalog open, and
//    Undo Last Save right after replaces m.db only once that read has
//    closed it.
// 20. Library Health moved the analysis files (#551): the view shows the
//     kept original all the same.
// 17. A stick removed, told through the MediaController: its records and
//    names are forgotten by the controller.

#include <chrono>
#include <QCoreApplication>
#include <QSignalSpy>
#include <QThread>

#include <djinterop/engine/v3/beat_data_blob.hpp>

#include <cmath>
#include <condition_variable>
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
#include <mutex>
#include <set>
#include <optional>
#include <sstream>
#include <vector>

#include "application/path_key.hpp"
#include "application/prefetch_registry.hpp"
#include "gui/process_end.hpp"
#include "gui/beat_grid_display.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/changes/fix_analysis_folder_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/changes/restore_analysis_change.hpp"
#include "gui/edit/track_import_prepare.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/media_controller.hpp"
#include "gui/original_analysis_controller.hpp"
#include "gui/original_analysis_view.hpp"
#include "gui/track_import_analysis.hpp"
#include "gui/track_import_controller.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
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
#include "few_songs_fixture.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "onelibrary_rows_fixture.hpp"

// After sqlcipher_dyn.hpp, whose names its macros would shadow.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
namespace local = infrastructure::local;
using infrastructure::rekordbox::AnlzFile;

namespace
{

// A failed check leaves at once, as the app does when reads still run
// (endProcess()): std::exit would run the process's exit handlers and
// static destructors while a read on the pool (a warm of the kept counts)
// still writes the caches they destroy, and a failure became a crash in
// free() or memmove on that thread instead of this message (#182).
void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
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

// For what has no signal (the warm).
using seabass::tests::waitUntil;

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

// A file's bytes, or none where there is no file.
std::optional<std::string> fileBytes(const fs::path &file)
{
    return fs::exists(file) ? std::optional<std::string>(bytesOf(file)) : std::nullopt;
}

// What a restore of one track may change in the libraries, and nothing
// else: its own rows' analysis columns, and Engine's import counter (the
// save keeps it level with export.pdb, which the test asserts). Every
// other table, row and column of both SQLite databases, and every other
// column of the track's own rows, is compared before and after.
struct Masked
{
    const char *table;
    // The column naming the restored track's row ("" for every row).
    const char *keyColumn;
    // Its columns the restore writes.
    std::set<std::string> columns;
};
const std::vector<Masked> &engineMasked()
{
    // The player's analysis as Restore puts it back (application::
    // EngineAnalysisColumns): 2.x keeps the blobs in Track, 3.x in
    // PerformanceData. And the row's lastEditTime, which Engine's schema
    // stamps on every update of a Track row and of its PerformanceData
    // (trigger_after_update_only_Track_timestamp,
    // trigger_PerformanceData_after_update_Track_timestamp).
    static const std::vector<Masked> masked{
        {"Track", "id", {"isAnalyzed", "isBeatGridLocked", "bpm", "bpmAnalyzed", "key", "trackData",
                         "overviewWaveFormData", "beatData", "lastEditTime"}},
        {"PerformanceData", "trackId", {"isAnalyzed", "isBeatGridLocked", "trackData", "overviewWaveFormData", "beatData"}},
        {"Information", "", {"lastRekordBoxLibraryImportReadCounter"}},
    };
    return masked;
}
const std::vector<Masked> &oneLibraryMasked()
{
    // The tempo and key Restore puts back in the track's content row.
    static const std::vector<Masked> masked{{"content", "content_id", {"bpmx100", "key_id"}}};
    return masked;
}

// Every row of every table, each as the text of all its columns (a blob
// as hex, quote() gives X'..'), sorted; a masked column of the rows it
// names reads "*". `query` runs a statement of one text column and gives
// each row's text.
std::vector<std::string> everyRow(const std::function<std::vector<std::string>(const std::string &)> &query,
                                  const std::vector<Masked> &masked, const std::string &trackId)
{
    std::vector<std::string> rows;
    for (const std::string &table : query("SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name")) {
        const auto mask = std::find_if(masked.begin(), masked.end(), [&](const Masked &m) { return table == m.table; });
        std::string all = "'" + table + "'";
        for (const std::string &column : query("SELECT name FROM pragma_table_info('" + table + "')")) {
            std::string value = "quote(\"" + column + "\")";
            if (mask != masked.end() && mask->columns.count(column) > 0) {
                const std::string named = std::string(mask->keyColumn).empty()
                                              ? std::string("1")
                                              : "\"" + std::string(mask->keyColumn) + "\" IS " + trackId;
                value = "(CASE WHEN " + named + " THEN '*' ELSE " + value + " END)";
            }
            all += " || '|" + column + "=' || " + value;
        }
        std::vector<std::string> tableRows = query("SELECT " + all + " FROM \"" + table + "\"");
        std::sort(tableRows.begin(), tableRows.end());
        rows.insert(rows.end(), tableRows.begin(), tableRows.end());
    }
    return rows;
}

std::vector<std::string> sqliteQuery(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    std::vector<std::string> out;
    if (sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(handle);
        return {"cannot open"};
    }
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK) {
        while (sqlite3_step(statement) == SQLITE_ROW) {
            const unsigned char *text = sqlite3_column_text(statement, 0);
            out.emplace_back(text ? reinterpret_cast<const char *>(text) : "NULL");
        }
    } else {
        out.push_back(std::string("cannot run: ") + sqlite3_errmsg(handle));
    }
    sqlite3_finalize(statement);
    sqlite3_close(handle);
    return out;
}

// Where two rows of everyRow() differ: the table and each column whose
// value differs, before and after.
std::string differingColumns(const std::string &before, const std::string &after)
{
    const auto split = [](const std::string &row) {
        std::vector<std::string> parts;
        std::stringstream in(row);
        for (std::string part; std::getline(in, part, '|');) {
            parts.push_back(part.substr(0, 120));
        }
        return parts;
    };
    const auto a = split(before);
    const auto b = split(after);
    std::string out = a.empty() ? std::string() : a[0];
    for (std::size_t i = 1; i < std::max(a.size(), b.size()); ++i) {
        const std::string x = i < a.size() ? a[i] : "(none)";
        const std::string y = i < b.size() ? b[i] : "(none)";
        if (x != y) {
            out += "; " + x + " -> " + y;
        }
    }
    return out;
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
    seabass::tests::assumeNothingElseRunning();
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
    // Every case is about songs imported here, beside others enough to see
    // that those stay as they are.
    const testing::EngineChangeStick stick =
        testing::makeEngineChangeStick(testing::fewSongsFixture(fixture), "original_analysis_track_restore_stick");
    testing::levelImportCounter(stick);
    const QString pioneer = stick.pioneerPath();
    const QString engine = stick.enginePath();
    const fs::path onStick = stick.root / "Contents" / "UnknownArtist" / "original_analysis_track_restore_computer";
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
        return session->lastSummary();
    };
    const auto undoNow = [&]() {
        finished.clear();
        session->undoLastSave();
        require(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }), "undo ends");
        // An undo that failed leaves the stick as the save made it: every
        // check after it would then fail far from the cause.
        const QString error = finished.first().at(0).toMap().value("error").toString();
        require(error.isEmpty(), "the undo is done: " + error.toStdString());
    };
    const auto analyseAgain = [&](const QString &playlist) {
        require(importer.analyseAgain(pioneer, engine, playlist), "Analyse again starts");
        require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }),
                "Analyse again ends");
        require(importer.errorMessage().isEmpty(), "Analyse again: " + importer.errorMessage().toStdString());
        return importer.lastReanalysis();
    };
    const auto restoreTrack = [&](const std::string &name) {
        require(restorer.restoreOriginalAnalysisOfTrack(pioneer, engine, pathToQString(onStick / name)),
                "the restore starts: " + restorer.errorMessage().toStdString());
        require(waitFor(&restorer, &OriginalAnalysisController::busyChanged, [&] { return !restorer.busy(); }),
                "the restore is prepared");
        return restorer.lastRestore();
    };
    const auto keyOf = [](const std::string &name) {
        return application::normalizedPathKey("Contents/UnknownArtist/original_analysis_track_restore_computer/" + name);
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
    const auto logText = [&]() { return bytesOf(stick.root / "Seabass" / "seabass.log"); };
    const auto writeBytes = [](const fs::path &file, const std::string &bytes) {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << bytes;
    };
    // Every cue place of the track in each library, in order.
    const auto cuesOf = [&](const std::string &name) {
        std::vector<double> places;
        for (const auto &track : {pdbRow(name), oneLibraryRow(name), engineRow(name)}) {
            for (const auto &cue : track.cues) {
                places.push_back(cue.positionMs);
            }
            places.push_back(-1.0);
        }
        return places;
    };
    // Every row of the three databases, every column, but the analysis a
    // restore of `name` writes (engineMasked(), oneLibraryMasked(), and for
    // export.pdb its tempo and its .EXT's time): Engine's m.db and exportLibrary.db read on
    // copies, export.pdb through every field its reader gives (no raw row
    // of it is read: a column the reader does not give is not compared).
    const auto othersOf = [&](const std::string &name) {
        std::vector<std::string> rows;
        const fs::path copies = computer / "copies";
        fs::create_directories(copies);
        fs::copy_file(stick.engine / "Database2" / "m.db", copies / "m.db", fs::copy_options::overwrite_existing);
        const auto engineRows = everyRow([&](const std::string &sql) { return sqliteQuery(copies / "m.db", sql); },
                                         engineMasked(), engineRow(name).sourceId);
        rows.insert(rows.end(), engineRows.begin(), engineRows.end());
        const fs::path oneLibraryCopy = copies / "exportLibrary.db";
        fs::copy_file(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(stick.pioneer)), oneLibraryCopy,
                      fs::copy_options::overwrite_existing);
        const std::int64_t content = infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                                         .tempoAndKeyIdsForPath(pathToUtf8(onStick / name)).at(0).contentId;
        {
            infrastructure::onelibrary::SqlCipherLibrary lib;
            infrastructure::onelibrary::SqlCipherDb db(lib, pathToUtf8(oneLibraryCopy), false);
            db.exec("PRAGMA key = '" + infrastructure::onelibrary::deriveOneLibraryKey() + "';");
            const auto oneLibraryRows = everyRow(
                [&](const std::string &sql) {
                    std::vector<std::string> out;
                    infrastructure::onelibrary::SqlCipherStatement statement(db, sql);
                    while (statement.step()) {
                        out.push_back(statement.columnIsNull(0) ? "NULL" : statement.columnText(0));
                    }
                    return out;
                },
                oneLibraryMasked(), std::to_string(content));
            rows.insert(rows.end(), oneLibraryRows.begin(), oneLibraryRows.end());
        }
        for (const auto &track : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.pioneer)).readAll()) {
            const bool restored = pathToUtf8(pathFromUtf8(track.filePath).filename()) == name;
            std::ostringstream row;
            row.precision(17);
            row << "pdb|" << track.sourceId << '|' << track.format << '|' << track.isUnreferenced << '|' << track.title << '|'
                << track.artist << '|' << track.filename << '|' << track.filePath << '|' << track.artworkPath << '|'
                << track.analysisFile << '|' << static_cast<int>(track.cueLists) << '|' << track.streamingSource << '|'
                << track.fileSizeBytes << '|' << track.catalogFileBytes << '|' << track.bitrate << '|'
                << track.durationSeconds << '|' << track.durationIsEstimated << '|' << track.durationIsProbed << '|'
                << (restored ? std::string("*") : std::to_string(track.bpm)) << '|' << track.key << '|'
                << track.cueRateUnverified << '|' << track.cueTimelineShiftMs << '|'
                << track.engineCuesOnRekordboxTimeline << '|' << track.engineCueWriteShiftMs << '|'
                << track.storedEngineCueShiftMs.value_or(-1.0) << '|' << track.rating.value_or(-1) << '|' << track.comment
                << '|' << track.album << '|' << track.playCount.value_or(-1) << '|'
                << (track.lastPlayedAt ? track.lastPlayedAt->time_since_epoch().count() : -1) << '|'
                // The .EXT's mtime, which a restore of the track rewrites.
                << (restored ? std::string("*") : std::to_string(track.metadataModifiedAt));
            for (const auto &cue : track.cues) {
                row << "|cue " << static_cast<int>(cue.kind) << ' ' << cue.hotCueNumber << ' ' << cue.positionMs << ' '
                    << cue.isLoop << ' ' << cue.loopEndMs << ' ' << cue.color << ' ' << cue.comment;
            }
            for (const auto &catalogRow : track.catalogRows) {
                row << "|row " << catalogRow.format << ' ' << catalogRow.sourceId;
            }
            for (const auto &playlist : track.playlists) {
                row << "|in " << playlist.name << ' ' << playlist.position << ' ' << playlist.playlistId;
            }
            rows.push_back(row.str());
        }
        return rows;
    };
    // The cue switch of a staged restore, as the session holds it.
    const auto stagedMovesCues = [&](const QString &id) {
        for (const auto &change : session->pendingChanges()) {
            if (const auto restore = std::dynamic_pointer_cast<RestoreAnalysisChange>(change); restore && restore->id() == id) {
                return std::optional<bool>(restore->moveCues());
            }
        }
        return std::optional<bool>();
    };
    const auto restorePlaylist = [&](const QString &playlist) {
        require(restorer.restoreOriginalAnalysis(pioneer, engine, playlist),
                "the restore starts: " + restorer.errorMessage().toStdString());
        require(waitFor(&restorer, &OriginalAnalysisController::busyChanged, [&] { return !restorer.busy(); }),
                "the restore is prepared");
        return restorer.lastRestore();
    };
    const auto viewOf = [&](const std::string &name) {
        return readKeptOriginalView("rekordbox", pathToUtf8(stick.pioneer), pdbRow(name).sourceId,
                                    pathToUtf8(onStick / name));
    };

    // The import: three tracks into "Kept", one into "Alone".
    // Twenty-four seconds up: the cases read a cue on beat 8 and a grid of
    // more than twenty beats, which twelve seconds of kicks at 120 BPM
    // already gives; forty seconds of it only made the test slow.
    const std::map<std::string, int> lengths{{"t one.wav", 24},   {"t two.wav", 25},   {"t three.wav", 26},
                                             {"t four.wav", 27},  {"t five.wav", 28},  {"t six.wav", 29},
                                             {"t seven.wav", 30}, {"t eight.wav", 31}};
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
    require(importer.importFiles(pioneer, engine,
                                 QVariantList{pathToQString(computer / "t six.wav"), pathToQString(computer / "t seven.wav"),
                                              pathToQString(computer / "t eight.wav")},
                                 QStringLiteral("Shared"), true),
            "the import into Shared starts");
    require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }), "import ends");
    require(saveNow().value("error").toString().isEmpty(), "the import into Shared is saved");

    // t one, t two and t four made rekordbox's and the player's: their
    // audio 30 ms later at the same size, their waveforms and tempo
    // rekordbox's, Seabass's records of them taken out.
    for (const std::string name :
         {"t one.wav", "t two.wav", "t four.wav", "t five.wav", "t six.wav", "t seven.wav", "t eight.wav"}) {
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
    for (const std::string name : {"t one.wav", "t two.wav", "t four.wav", "t six.wav", "t seven.wav", "t eight.wav"}) {
        originalGrid[name] = datGrid(name);
        originalEngineGrid[name] = engineGrid(name);
    }

    // Analyse again, both playlists.
    require(analyseAgain(QStringLiteral("Kept")).value("analysed").toInt() == 3, "Kept analysed again");
    // t one's cue moves with the grid.
    importer.setMoveCuesForAll(true);
    require(analyseAgain(QStringLiteral("Alone")).value("analysed").toInt() == 1, "Alone analysed again");
    require(analyseAgain(QStringLiteral("Two files")).value("analysed").toInt() == 1, "Two files analysed again");
    require(analyseAgain(QStringLiteral("Shared")).value("analysed").toInt() == 3, "Shared analysed again");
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
        const auto preview = [&](bool overCues = false) {
            infrastructure::engine::LibdjinteropEngineCueWriter writer(stick.engineUtf8());
            local::StickKeptEngineAnalysisStore keptStore(stick.root);
            writer.setKeptAnalysisStore(&keptStore);
            application::EngineAnalysisRestoreOptions options;
            options.previewOnly = true;
            options.overCues = overCues;
            return writer.restoreEngineAnalysis(oneEngineId, keyOf("t one.wav"), options,
                                                application::CuesToMeasure::rowsNow());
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
        // Nothing changed since: only the cue point set on Analyse again's
        // grid holds it back (#453), and the answer "anyway" puts it back.
        previewed = preview();
        require(previewed.outcome == application::EngineAnalysisRestoreResult::Outcome::CuesOffBeat
                    && previewed.cuesOffBeat == 1,
                "1b: and the restore's preview names the cue point it would move the beat from: " + previewed.reason);
        previewed = preview(true);
        require(previewed.outcome == application::EngineAnalysisRestoreResult::Outcome::Restored,
                "1b: and, answered anyway, would put it back: " + previewed.reason);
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

    // 2. The menus' answers, from the warm.
    {
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return restorer.keptOriginalOf(pioneer, engine, fileOf("t one.wav")) == "both"; }),
                "2: t one has rekordbox's and the player's kept: " + restorer.keptOriginalOf(pioneer, engine, fileOf("t one.wav")).toStdString());
        require(restorer.keptOriginalOf(pioneer, engine, fileOf("t two.wav")) == QLatin1String("rekordbox"),
                "2: t two has rekordbox's alone");
        require(restorer.keptOriginalOf(pioneer, engine, fileOf("t three.wav")).isEmpty(), "2: t three has nothing");
        require(restorer.keptOriginalOf(QString(), engine, fileOf("t one.wav")).isEmpty(),
                "2: nothing of Analyse again's without rekordbox's libraries");
        require(waitUntil([&] { return restorer.cachedKeptCount(pioneer, engine, QStringLiteral("Alone")) == 1; }),
                "2: Alone's count is warm");
        require(restorer.cachedKeptWhose(pioneer, engine, QStringLiteral("Alone")) == QLatin1String("rekordbox"),
                "2: Alone gives back rekordbox's alone");
        // The warm notes one playlist after the other, in name order: Alone's
        // count being there says nothing of Kept's yet (#182).
        require(waitUntil([&] { return restorer.cachedKeptCount(pioneer, engine, QStringLiteral("Kept")) == 2; }),
                "2: Kept's count is warm: " + std::to_string(restorer.cachedKeptCount(pioneer, engine, QStringLiteral("Kept"))));
        require(restorer.cachedKeptWhose(pioneer, engine, QStringLiteral("Kept")).isEmpty(),
                "2: Kept has two, with the player's: plainly the original analysis");
        std::cout << "case 2 (the menus name whose original is kept) OK\n";
    }

    // 2b. A record written again outside a save (as by another Seabass):
    //     the next warm reads it again, as its size changed.
    {
        const fs::path recordFile = local::keptRekordboxRecordFile(stick.root, keyOf("t four.wav"));
        const std::string before = bytesOf(recordFile);
        local::StickKeptRekordboxAnalysisStore store(stick.root);
        auto record = store.findRecord(keyOf("t four.wav"));
        record.record.engineKept.clear();
        store.keepRecord(record.record);
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return restorer.keptOriginalOf(pioneer, engine, fileOf("t four.wav")) == "rekordbox"; }),
                "2b: the record read again");
        writeBytes(recordFile, before);
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return restorer.keptOriginalOf(pioneer, engine, fileOf("t four.wav")) == "both"; }),
                "2b: and again");
        std::cout << "case 2b (a record that changed is read again) OK\n";
    }

    // 2c. The stick goes: what its records said goes with it, by its
    //     identity and by its root.
    {
        require(keptRecordsCachedForTesting(stick.root) > 0, "2c: records remembered after the warm");
        forgetKeptAnalysisNames(registry->libraryIdForPath(pioneer).toStdString());
        require(keptRecordsCachedForTesting(stick.root) == 0, "2c: forgotten with the stick");
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return restorer.keptOriginalOf(pioneer, engine, fileOf("t one.wav")) == "both"; }),
                "2c: warmed again");
        // The answer may still be one that was given before they were forgotten.
        require(waitUntil([&] { return keptRecordsCachedForTesting(stick.root) > 0; }), "2c: remembered again");
        forgetKeptRecordsUnder(stick.root);
        require(keptRecordsCachedForTesting(stick.root) == 0, "2c: forgotten by its root");
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return keptRecordsCachedForTesting(stick.root) > 0; }), "2c: warmed again");
        std::cout << "case 2c (what a stick's records said goes with the stick) OK\n";
    }

    // 3. Analyse again of t two waits: its restore leaves it alone.
    {
        analyseAgain(QStringLiteral("Alone"));
        const int pending = session->pendingCount();
        const QVariantMap left = restoreTrack("t two.wav");
        require(restorer.errorMessage().isEmpty(), "3: " + restorer.errorMessage().toStdString());
        require(left.value("staged").toInt() == 0 && left.value("track").toString() == QLatin1String("t two.wav"),
                "3: nothing staged for t two");
        const QVariantList leftAlone = left.value("leftAlone").toList();
        require(leftAlone.size() == 1 && leftAlone[0].toMap().value("why").toString().contains("waits to be saved"),
                "3: left alone, saying Analyse again of it waits");
        require(session->pendingCount() == pending, "3: nothing added to what waits");
        importer.dropReanalysis(QStringLiteral("Alone"));
        require(session->pendingCount() == 0, "3: Analyse again taken back");
        std::cout << "case 3 (refused while Analyse again of the track waits) OK\n";
    }

    // 4. t one alone.
    const std::map<std::string, std::string> beforeRestore{{"dat", bytesOf(anlzOf("t one.wav", "DAT"))},
                                                           {"kept", bytesOf(keptFile("t one.wav"))},
                                                           {"keptEngine", bytesOf(keptEngineFile("t one.wav"))},
                                                           {"fourDat", bytesOf(anlzOf("t four.wav", "DAT"))},
                                                           {"fourExt", bytesOf(anlzOf("t four.wav", "EXT"))},
                                                           {"four2ex", bytesOf(anlzOf("t four.wav", "2EX"))},
                                                           {"fourKept", bytesOf(keptFile("t four.wav"))},
                                                           {"fourKeptEngine", bytesOf(keptEngineFile("t four.wav"))}};
    const std::vector<std::int64_t> fourTempoKeys = tempoAndKeys("t four.wav");
    const std::vector<double> fourCues = cuesOf("t four.wav");
    const std::vector<double> fiveCues = cuesOf("t five.wav");
    std::map<std::string, std::vector<std::optional<std::string>>> othersBefore;
    std::map<std::string, std::vector<std::int64_t>> othersTempo;
    std::map<std::string, std::vector<double>> othersCues;
    for (const std::string name : {"t two.wav", "t three.wav"}) {
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            othersBefore[name].push_back(fileBytes(anlzOf(name, extension)));
        }
        othersBefore[name].push_back(fileBytes(keptFile(name)));
        othersBefore[name].push_back(fileBytes(keptEngineFile(name)));
        othersBefore[name].push_back(engineGrid(name));
        othersTempo[name] = tempoAndKeys(name);
        othersCues[name] = cuesOf(name);
    }
    const std::vector<std::int64_t> oneTempoKeysNow = tempoAndKeys("t one.wav");
    const std::vector<std::string> otherRowsBefore = othersOf("t one.wav");
    const std::uint64_t sequenceBeforeRestore =
        infrastructure::engine::readRekordboxImportState(stick.engineUtf8(), pathToUtf8(stick.pioneer)).librarySequence;
    const std::string seabassEngineGrid = engineGrid("t one.wav");
    const std::string fourEngineGrid = engineGrid("t four.wav");
    {
        const QVariantMap staged = restoreTrack("t one.wav");
        require(restorer.errorMessage().isEmpty(), "4: " + restorer.errorMessage().toStdString());
        require(staged.value("staged").toInt() == 1 && staged.value("tracks").toInt() == 1
                    && staged.value("track").toString() == QLatin1String("t one.wav")
                    && staged.value("playlist").toString().isEmpty(),
                "4: one restore staged, of t one");
        require(session->pendingCount() == 1
                    && session->hasChange(RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t one.wav")),
                "4: the change is t one's");
        require(saveNow().value("error").toString().isEmpty(), "4: the restore is saved");
        invalidate();
        require(datGrid("t one.wav") == originalGrid["t one.wav"], "4: rekordbox's grid back");
        require(engineGrid("t one.wav") == originalEngineGrid["t one.wav"], "4: Engine's grid back");
        require(!fs::exists(keptFile("t one.wav")) && !fs::exists(keptEngineFile("t one.wav")), "4: t one's kept entries gone");
        require(ledger().count(keyOf("t one.wav")) == 0, "4: t one is no longer Seabass's in the ledger");
        require(bytesOf(anlzOf("t four.wav", "DAT")) == beforeRestore.at("fourDat")
                    && bytesOf(keptFile("t four.wav")) == beforeRestore.at("fourKept")
                    && engineGrid("t four.wav") == fourEngineGrid,
                "4: t four, in the same playlist, untouched");
        require(bytesOf(anlzOf("t four.wav", "EXT")) == beforeRestore.at("fourExt")
                    && bytesOf(anlzOf("t four.wav", "2EX")) == beforeRestore.at("four2ex")
                    && bytesOf(keptEngineFile("t four.wav")) == beforeRestore.at("fourKeptEngine"),
                "4: t four's .EXT, .2EX and kept Engine entry untouched");
        require(tempoAndKeys("t four.wav") == fourTempoKeys && cuesOf("t four.wav") == fourCues
                    && cuesOf("t five.wav") == fiveCues,
                "4: the other tracks' tempo, key and cues in export.pdb and exportLibrary.db, and their cues in Engine, "
                "untouched");
        {
            const std::vector<std::string> otherRowsAfter = othersOf("t one.wav");
            std::string first;
            for (std::size_t i = 0; i < std::max(otherRowsBefore.size(), otherRowsAfter.size()) && first.empty(); ++i) {
                if (i >= otherRowsBefore.size() || i >= otherRowsAfter.size() || otherRowsBefore[i] != otherRowsAfter[i]) {
                    first = differingColumns(i < otherRowsBefore.size() ? otherRowsBefore[i] : std::string("(none)"),
                                             i < otherRowsAfter.size() ? otherRowsAfter[i] : std::string("(none)"));
                }
            }
            for (const char *table : {"Track|", "PerformanceData|", "Information|", "content|", "pdb|"}) {
                require(std::any_of(otherRowsBefore.begin(), otherRowsBefore.end(),
                                    [&](const std::string &row) { return row.rfind(table, 0) == 0; }),
                        std::string("4: other rows of ") + table + " read");
            }
            require(first.empty(),
                    "4: every table, row and column of exportLibrary.db and Engine's m.db, and every field export.pdb's "
                    "reader gives, as it was but t one's analysis and Engine's import counter: " + first);
            // The import counter the save moves: level with export.pdb, or
            // the player offers its rekordbox import on the next insert.
            const auto import = infrastructure::engine::readRekordboxImportState(stick.engineUtf8(), pathToUtf8(stick.pioneer));
            require(import.error.empty() && import.engineCounter == import.librarySequence && !import.playerWillOfferImport(),
                    "4: Engine's import counter level with export.pdb's sequence");
            // And export.pdb's sequence moved on by the restore's rewrite of
            // it: a write that left it would leave a player on its old copy.
            require(import.librarySequence != sequenceBeforeRestore,
                    "4: export.pdb's sequence moved on: " + std::to_string(import.librarySequence));
        }
        for (const std::string name : {"t two.wav", "t three.wav"}) {
            std::vector<std::optional<std::string>> now;
            for (const char *extension : {"DAT", "EXT", "2EX"}) {
                now.push_back(fileBytes(anlzOf(name, extension)));
            }
            now.push_back(fileBytes(keptFile(name)));
            now.push_back(fileBytes(keptEngineFile(name)));
            now.push_back(engineGrid(name));
            require(now == othersBefore[name] && tempoAndKeys(name) == othersTempo[name] && cuesOf(name) == othersCues[name],
                    "4: " + name + " untouched: its files, kept entries, Engine grid, tempo, key and cues");
        }
        require(oneTempoKeysNow != oneTempoKeys && tempoAndKeys("t one.wav") == oneTempoKeys,
                "4: t one's tempo and key back in export.pdb and exportLibrary.db");
        require(std::abs(hotCueOf(pdbRow("t one.wav")) - seabassCue) < 1.0,
                "4: its cue left where Analyse again put it, its switch off");
        require(restorer.keptOriginalOf(pioneer, engine, fileOf("t one.wav")).isEmpty(),
                "4: the menu offers t one nothing any more, with no new warm");
        require(restorer.keptOriginalOf(pioneer, engine, fileOf("t four.wav")) == QLatin1String("both"),
                "4: and still offers t four");
        std::cout << "case 4 (one track of a playlist restored, the others untouched) OK\n";
    }

    // 5. Undo.
    {
        undoNow();
        invalidate();
        require(bytesOf(anlzOf("t one.wav", "DAT")) == beforeRestore.at("dat"), "5: t one's .DAT as before the restore");
        require(bytesOf(keptFile("t one.wav")) == beforeRestore.at("kept")
                    && bytesOf(keptEngineFile("t one.wav")) == beforeRestore.at("keptEngine"),
                "5: the kept entries back");
        require(engineGrid("t one.wav") == seabassEngineGrid, "5: Engine holds Seabass's grid again");
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return restorer.keptOriginalOf(pioneer, engine, fileOf("t one.wav")) == "both"; }),
                "5: offered again");
        std::cout << "case 5 (Undo Last Save of one track's restore) OK\n";
    }

    // 6. t two, rekordbox's alone.
    {
        const std::string engineBefore = engineGrid("t two.wav");
        const QVariantMap staged = restoreTrack("t two.wav");
        require(restorer.errorMessage().isEmpty() && staged.value("staged").toInt() == 1, "6: t two's restore staged");
        require(saveNow().value("error").toString().isEmpty(), "6: saved");
        invalidate();
        require(datGrid("t two.wav") == originalGrid["t two.wav"], "6: rekordbox's grid back");
        require(engineGrid("t two.wav") == engineBefore, "6: Engine's grid as it was");
        require(!fs::exists(keptFile("t two.wav")), "6: rekordbox's kept entry gone");
        require(fs::exists(keptEngineFile("t two.wav")), "6: the player's, Beat Grids & Waveforms', stays for that page");
        std::cout << "case 6 (rekordbox's alone restored, Engine left as it was) OK\n";
    }

    // 7. Nothing kept.
    {
        QSignalSpy refused(&restorer, &OriginalAnalysisController::restoreRefused);
        require(restorer.restoreOriginalAnalysisOfTrack(pioneer, engine, fileOf("t three.wav")), "7: the restore starts");
        require(waitFor(&restorer, &OriginalAnalysisController::busyChanged, [&] { return !restorer.busy(); }),
                "7: prepared");
        require(restorer.errorMessage() == QLatin1String("This track has no original analysis that Analyse again kept."),
                "7: refused, saying so: " + restorer.errorMessage().toStdString());
        require(session->pendingCount() == 0, "7: nothing staged");
        require(refused.size() == 1 && refused[0][0].toString() == restorer.errorMessage(),
                "7: the refusal is told, for the dialog to show");
        std::cout << "case 7 (a track with nothing kept is refused) OK\n";
    }

    // 8. t one with its cue switch on.
    // Also #453's interaction test: Restore original analysis puts Engine's
    // kept grid back through restoreEngineAnalysis() and moves Analyse
    // again's cue points back only after it. t one's hot cue sits on a
    // beat of Analyse again's grid, so a cue check that measured the cues
    // before the move-back would find it moved off its beat and leave the
    // grid (or fail the save). The restore passes the cues as they will be
    // after moving back: the grid goes back, the cue with it.
    {
        restoreTrack("t one.wav");
        const QString id = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t one.wav");
        require(restorer.cueReview().size() == 1, "8: t one's cues are asked about");
        require(restorer.setMoveCuesBack(id, true), "8: the switch is set");
        std::shared_ptr<PendingChange> restoring;
        for (const auto &change : session->pendingChanges()) {
            restoring = change->id() == id ? change : restoring;
        }
        require(saveNow().value("error").toString().isEmpty(), "8: saved");
        // What the record is told (#586): each cue, and where it was.
        const auto told = restoring ? restoring->rekordboxWrites() : std::vector<seabass::gui::RekordboxWrite>();
        require(told.size() == 1 && told[0].cuesMoved && told[0].cues && told[0].cuesBefore && !told[0].cues->empty()
                    && told[0].cues->size() == told[0].cuesBefore->size() && !told[0].engineMoved.empty(),
                "8: the write says that it moved the cues, in Engine too");
        invalidate();
        require(std::abs(hotCueOf(pdbRow("t one.wav")) - onBeat) < 1.0
                    && std::abs(hotCueOf(oneLibraryRow("t one.wav")) - onBeat) < 1.0
                    && std::abs(hotCueOf(engineRow("t one.wav")) - onBeat) < 1.5,
                "8: the cue back on rekordbox's beat in all three libraries");
        require(engineGrid("t one.wav") == originalEngineGrid["t one.wav"] && datGrid("t one.wav") == originalGrid["t one.wav"],
                "8 (#453): the grids back, not left over the cue that moves back with them");
        undoNow();
        invalidate();
        require(bytesOf(keptFile("t one.wav")) == beforeRestore.at("kept"), "8: undone");
        std::cout << "case 8 (one track's cue points move back with its grid) OK\n";
    }

    // 8b. The same with one of the row's cue blobs in Engine damaged since
    // (#276): its cues cannot move back with the grid, so the track is left
    // as it is in every library, its original still kept for after a
    // repair, and the rest of the save lands.
    for (const std::string blob : {"loops", "quickCues"}) {
        const std::string where = "8b, " + blob;
        const std::string ofRow = " WHERE trackId = " + engineRow("t one.wav").sourceId;
        const std::string select = "SELECT hex(" + blob + ") FROM PerformanceData" + ofRow;
        const auto blobNow = [&] {
            const fs::path copy = computer / "blob.db";
            fs::copy_file(stick.db, copy, fs::copy_options::overwrite_existing);
            return sqliteQuery(copy, select);
        };
        const auto healthy = blobNow();
        const auto gridsNow = [&] {
            return std::vector<std::string>{datGrid("t one.wav"), engineGrid("t one.wav"), datGrid("t four.wav"),
                                            engineGrid("t four.wav")};
        };
        const auto gridsBefore = gridsNow();
        // t one's files, rows and kept originals, the damaged blob apart.
        const auto oneNow = [&] {
            return std::vector<std::string>{bytesOf(anlzOf("t one.wav", "DAT")), bytesOf(anlzOf("t one.wav", "EXT")),
                                            bytesOf(keptFile("t one.wav")), bytesOf(keptEngineFile("t one.wav")),
                                            engineGrid("t one.wav"), std::to_string(hotCueOf(pdbRow("t one.wav"))),
                                            std::to_string(hotCueOf(oneLibraryRow("t one.wav")))};
        };
        const auto oneBefore = oneNow();
        // The warm after an undo reads m.db: over before the test writes it.
        const auto noReader = [&] {
            require(waitUntil([] {
                        auto &prefetches = application::PrefetchRegistry::instance();
                        return prefetches.liveTicketsForTesting() == 0 && prefetches.owedForTesting() == 0;
                    }),
                    where + ": no prefetch running");
        };
        noReader();
        // Cut in the middle of its stream, as a bad sector leaves it.
        require(testing::sqlExec(stick.db, "UPDATE PerformanceData SET " + blob + " = substr(" + blob + ", 1, 14)" + ofRow),
                where + ": the blob is damaged");
        invalidate();
        const auto damaged = blobNow();
        require(damaged != healthy, where + ": it is another blob now");
        restoreTrack("t one.wav");
        restoreTrack("t four.wav");
        const QString id = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t one.wav");
        require(session->pendingCount() == 2 && restorer.setMoveCuesBack(id, true), where + ": both staged, the switch set");
        const QVariantMap summary = saveNow();
        const QString notes = summary.value("notes").toString();
        require(summary.value("error").toString().isEmpty(),
                where + ": the save lands: " + summary.value("error").toString().toStdString());
        invalidate();
        require(datGrid("t four.wav") == originalGrid["t four.wav"], where + ": the other track's grid back");
        require(oneNow() == oneBefore, where + ": the track's grids, cue points and kept originals as they were");
        require(blobNow() == damaged, where + ": the damaged blob left as it is");
        require(notes.contains(QLatin1String("\"t one\" was not restored: its cue points in Engine are damaged. It "
                                             "keeps the analysis it has, and its original stays kept. Check its cue "
                                             "points in Engine DJ, then restore it again.")),
                where + ": the summary names the track: " + notes.toStdString());
        require(!notes.contains(QLatin1String("had changed since")) && !notes.contains(QLatin1String("in Engine moved back")),
                where + ": and says nothing else of its cue points in Engine: " + notes.toStdString());
        const auto undone = [&](const std::string &which) {
            undoNow();
            noReader();
            invalidate();
            require(gridsNow() == gridsBefore, where + which + ": undone, both tracks have the grids from before the save");
            require(blobNow() == damaged, where + which + ": and the blob is the damaged one");
        };
        undone("");

        // With the switch off no cue point was to move: the damage is in
        // nobody's way and is not spoken of.
        restoreTrack("t one.wav");
        const QVariantMap unasked = saveNow();
        require(unasked.value("error").toString().isEmpty(), where + ", switch off: the save lands");
        require(!unasked.value("notes").toString().contains(QLatin1String("damaged")),
                where + ", switch off: " + unasked.value("notes").toString().toStdString());
        undone(", switch off");
        require(testing::sqlExec(stick.db, "UPDATE PerformanceData SET " + blob + " = X'" + healthy.front() + "'" + ofRow),
                where + ": the blob is whole again");
        invalidate();
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return restorer.keptOriginalOf(pioneer, engine, fileOf("t one.wav")) == "both"; }),
                where + ": offered again");
        restoreTrack("t one.wav");
        require(session->pendingCount() == 1 && restorer.setMoveCuesBack(id, true), where + ", repaired: staged");
        require(saveNow().value("error").toString().isEmpty(), where + ", repaired: the save lands");
        invalidate();
        require(datGrid("t one.wav") == originalGrid["t one.wav"]
                    && engineGrid("t one.wav") == originalEngineGrid["t one.wav"]
                    && std::abs(hotCueOf(pdbRow("t one.wav")) - onBeat) < 1.0,
                where + ", repaired: its grids and cue points are back");
        undoNow();
        noReader();
        invalidate();
        require(oneNow() == oneBefore, where + ", repaired: undone");
        std::cout << "case " << where << " (damaged cue points in Engine: the track stays as it is, the rest lands) OK\n";
    }

    // 9. A save with t one's restore in it that goes back.
    {
        restoreTrack("t one.wav");
        writeBeatWav(computer / "t blocked.wav", 30, 120.0);
        ImportRequest request;
        request.offered = {pathToUtf8(computer / "t blocked.wav")};
        request.rekordboxPath = pioneer;
        request.enginePath = engine;
        request.date = "2026-11-29";
        const PreparedImport prepared = prepareTrackImport(request, application::CancellationToken{});
        require(prepared.refusal.empty() && !prepared.staged.changes.empty(), "9: the blocked import is prepared");
        require(session->stageAll(prepared.staged.changes), "9: the blocked import is staged");
        QStringList ids;
        fs::path destination;
        for (const auto &staged : prepared.staged.changes) {
            ids << staged->id();
            if (const auto import = std::dynamic_pointer_cast<ImportTrackChange>(staged)) {
                destination = pathFromUtf8(import->destinationFile());
            }
        }
        require(!destination.empty(), "9: the import has a destination");
        fs::create_directories(destination);  // in the way
        require(!saveNow().value("error").toString().isEmpty(), "9: the save goes back");
        require(bytesOf(anlzOf("t one.wav", "DAT")) == beforeRestore.at("dat")
                    && bytesOf(keptFile("t one.wav")) == beforeRestore.at("kept")
                    && bytesOf(keptEngineFile("t one.wav")) == beforeRestore.at("keptEngine")
                    && engineGrid("t one.wav") == seabassEngineGrid,
                "9: t one's files, its kept entries and Engine's grid as before");
        fs::remove_all(destination);
        session->unstageAll(ids);
        restorer.dropStaged();
        require(session->pendingCount() == 0, "9: nothing waits");
        std::cout << "case 9 (a save with one track's restore that goes back leaves everything as it was) OK\n";
    }

    // 10. t one's audio file replaced by one of another size.
    {
        const fs::path audio = onStick / "t one.wav";
        const auto size = fs::file_size(audio);
        {
            std::ofstream out(audio, std::ios::binary | std::ios::app);
            out << std::string(100, '\0');
        }
        const KeptOriginalView view = viewOf("t one.wav");
        require(!view.available && view.why == "kept of the audio file as it was before it changed",
                "10: the view shows nothing, saying why: " + view.why);
        restoreTrack("t one.wav");
        const std::size_t logBefore = logText().size();
        const QVariantMap saved = saveNow();
        require(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 0, "10: nothing written");
        require(logText().substr(logBefore).find("its audio file changed since its analysis was kept") != std::string::npos,
                "10: refused at the save, saying why");
        require(bytesOf(anlzOf("t one.wav", "DAT")) == beforeRestore.at("dat")
                    && bytesOf(keptFile("t one.wav")) == beforeRestore.at("kept"),
                "10: t one's files and kept entry as they were");
        fs::resize_file(audio, size);
        invalidate();
        require(viewOf("t one.wav").available, "10: the file as it was: shown again");
        std::cout << "case 10 (a replaced audio file: not shown, refused, nothing written) OK\n";
    }

    // 11. t four's kept entry damaged.
    {
        const fs::path file = keptFile("t four.wav");
        std::string damaged = beforeRestore.at("fourKept");
        damaged[damaged.size() / 2] = static_cast<char>(damaged[damaged.size() / 2] ^ 0x5a);
        writeBytes(file, damaged);
        const KeptOriginalView view = viewOf("t four.wav");
        require(!view.available && view.why == "what is kept cannot be read", "11: the view says so: " + view.why);
        const QVariantMap left = restoreTrack("t four.wav");
        const QVariantList leftAlone = left.value("leftAlone").toList();
        require(left.value("staged").toInt() == 0 && leftAlone.size() == 1
                    && leftAlone[0].toMap().value("why").toString().contains(QStringLiteral("cannot be read")),
                "11: left alone with the reason");
        require(session->pendingCount() == 0, "11: nothing staged");
        writeBytes(file, beforeRestore.at("fourKept"));
        std::cout << "case 11 (a damaged kept entry: not shown, left alone) OK\n";
    }

    // 12. t five: two files, kept in the other order.
    {
        const QVariantMap staged = restoreTrack("t five.wav");
        require(restorer.errorMessage().isEmpty() && staged.value("staged").toInt() == 1, "12: t five's restore staged");
        require(saveNow().value("error").toString().isEmpty(), "12: saved");
        invalidate();
        require(gridOfFile(fiveA) == fiveAGrid && gridOfFile(fiveB) == fiveBGrid,
                "12: each file its own original grid back");
        require(!fs::exists(keptFile("t five.wav")), "12: the kept entry gone");
        std::cout << "case 12 (a track whose rows name two files gets both back) OK\n";
    }

    // 13. Two restores, one after the other: Take back in the second's
    //     dialog takes back the second's alone.
    {
        const QString oneChange = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t one.wav");
        const QString fourChange = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t four.wav");
        require(restoreTrack("t one.wav").value("staged").toInt() == 1, "13: t one's restore staged");
        require(restorer.cueReview().size() == 1, "13: its dialog reviews t one's cue");
        require(restoreTrack("t four.wav").value("staged").toInt() == 1, "13: then t four's");
        require(session->hasChange(oneChange) && session->hasChange(fourChange), "13: both wait");
        require(restorer.cueReview().isEmpty(), "13: t four's dialog does not review t one's cue");
        require(stagedMovesCues(oneChange) == false, "13: t one's switch off, as its review set it");
        restorer.setMoveCuesBackForAll(true);
        require(stagedMovesCues(oneChange) == false, "13: Move all in t four's dialog leaves t one's switch");
        restorer.dropStaged();
        require(!session->hasChange(fourChange), "13: Take back took t four's back");
        require(session->hasChange(oneChange), "13: t one's, staged by the restore before, still waits");
        session->unstageAll({oneChange});
        require(session->pendingCount() == 0, "13: nothing waits");
        std::cout << "case 13 (Take back takes back the last restore's alone) OK\n";
    }

    // 14. A restore of a track whose restore waits already leaves it as it
    //     was staged, its switch as chosen, and its Take back has nothing
    //     of it: the same track again, a track of a playlist restored, a
    //     playlist of a track restored.
    {
        const QString oneChange = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t one.wav");
        const QString fourChange = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t four.wav");
        // The same track twice.
        restoreTrack("t one.wav");
        require(restorer.setMoveCuesBack(oneChange, true), "14: t one's switch set");
        QVariantMap again = restoreTrack("t one.wav");
        require(again.value("staged").toInt() == 0 && again.value("alreadyStaged").toInt() == 1,
                "14: t one again: nothing new staged, one waiting already");
        restorer.dropStaged();
        require(session->hasChange(oneChange) && stagedMovesCues(oneChange) == true,
                "14: t one's first restore still waits, its switch as chosen");
        session->unstageAll({oneChange});
        // A playlist, then a track of it.
        QVariantMap playlist = restorePlaylist(QStringLiteral("Kept"));
        require(playlist.value("staged").toInt() == 2, "14: Kept stages t one and t four");
        require(restorer.setMoveCuesBack(oneChange, true), "14: t one's switch set in Kept's dialog");
        again = restoreTrack("t one.wav");
        require(again.value("staged").toInt() == 0 && again.value("alreadyStaged").toInt() == 1, "14: t one: waits already");
        restorer.dropStaged();
        require(session->hasChange(oneChange) && session->hasChange(fourChange) && stagedMovesCues(oneChange) == true,
                "14: Kept's restores still wait, t one's switch as chosen there");
        session->unstageAll({oneChange, fourChange});
        // A track, then its playlist.
        restoreTrack("t one.wav");
        playlist = restorePlaylist(QStringLiteral("Kept"));
        require(playlist.value("staged").toInt() == 1 && playlist.value("alreadyStaged").toInt() == 1,
                "14: Kept stages t four, t one waits already");
        require(restorer.cueReview().isEmpty(), "14: Kept's review has nothing of t one's");
        restorer.dropStaged();
        require(session->hasChange(oneChange) && !session->hasChange(fourChange),
                "14: Take back took t four's alone; t one's own restore still waits");
        session->unstageAll({oneChange});
        require(session->pendingCount() == 0, "14: nothing waits");
        std::cout << "case 14 (a restore leaves a track whose restore waits already as it was) OK\n";
    }

    // 15. A refusal after two restores takes back neither; a save between
    //     two restores leaves Take back the second's alone.
    {
        const QString oneChange = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t one.wav");
        const QString fourChange = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t four.wav");
        restoreTrack("t one.wav");
        restoreTrack("t four.wav");
        require(restorer.restoreOriginalAnalysisOfTrack(pioneer, engine, fileOf("t three.wav")), "15: the third starts");
        require(waitFor(&restorer, &OriginalAnalysisController::busyChanged, [&] { return !restorer.busy(); }),
                "15: prepared");
        require(!restorer.errorMessage().isEmpty(), "15: the third is refused");
        restorer.dropStaged();
        require(session->hasChange(oneChange) && session->hasChange(fourChange), "15: both earlier restores still wait");
        session->unstageAll({oneChange, fourChange});
        restoreTrack("t one.wav");
        require(saveNow().value("error").toString().isEmpty(), "15: t one's restore saved");
        invalidate();
        require(datGrid("t one.wav") == originalGrid["t one.wav"], "15: t one's grid back");
        restoreTrack("t four.wav");
        restorer.dropStaged();
        require(session->pendingCount() == 0, "15: Take back took t four's, nothing else waits");
        require(datGrid("t one.wav") == originalGrid["t one.wav"], "15: t one as saved");
        std::cout << "case 15 (a refusal takes nothing back; a save between restores) OK\n";
    }

    // 16. Beat Grids & Waveforms' changes of the same track beside this
    //     restore: they cannot be staged together. The page's changes
    //     belong to another editor of the stick, and its session takes one
    //     editor's changes at a time, either order; what waits is the one
    //     staged first, alone.
    {
        const QString fourChange = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t four.wav");
        application::BeatGridCopyItem item;
        item.rekordboxTrackId = pdbRow("t four.wav").sourceId;
        item.engineTrackId = engineRow("t four.wav").sourceId;
        item.stickRelativePath = "Contents/UnknownArtist/original_analysis_track_restore_computer/t four.wav";
        item.ledgerKey = keyOf("t four.wav");
        item.filePath = pathToUtf8(onStick / "t four.wav");
        const auto engineRestore = [&]() {
            return std::make_unique<EngineAnalysisChange>(EngineAnalysisChange::Kind::Restore, engine,
                                                          pathToUtf8(stick.root), item, std::string(), 1, true);
        };
        const auto copy = [&]() {
            return std::make_unique<CopyAnalysisChange>(engine, pioneer, pathToUtf8(stick.root), item, std::string("digest"),
                                                        application::AnalysisImportOptions{}, std::string(), 1, true);
        };
        require(restoreTrack("t four.wav").value("staged").toInt() == 1, "16: t four's restore staged");
        require(!session->stage(engineRestore()), "16: Restore Engine's Analysis of it is refused beside it");
        require(!session->stage(copy()), "16: so is Copy Beat Grids' change of it");
        require(session->pendingCount() == 1 && session->hasChange(fourChange), "16: the restore alone waits");
        restorer.dropStaged();
        require(session->stage(engineRestore()), "16: Restore Engine's Analysis staged first");
        QSignalSpy refused(&restorer, &OriginalAnalysisController::restoreRefused);
        require(restorer.restoreOriginalAnalysisOfTrack(pioneer, engine, fileOf("t four.wav")), "16: the restore starts");
        require(waitFor(&restorer, &OriginalAnalysisController::busyChanged, [&] { return !restorer.busy(); }),
                "16: prepared");
        require(refused.size() == 1 && !session->hasChange(fourChange) && session->pendingCount() == 1,
                "16: then the track's restore is refused, and says so; the page's change alone waits");
        session->discard();
        require(session->pendingCount() == 0, "16: nothing waits");
        std::cout << "case 16 (Beat Grids & Waveforms' changes of a track are never staged beside its restore) OK\n";
    }

    // 16b to 16f (#162): a row of another audio file naming a track's
    // analysis file. t six, t seven and t eight (playlist "Shared") each
    // have rekordbox's and the player's analysis kept; a row of t seven is
    // made to name t six's or t eight's .DAT, as a library already in a
    // wrong state holds it (no writer makes one: export.pdb's in its
    // bytes, the same length, exportLibrary.db's by its column).
    const std::string sixDat = pdbRow("t six.wav").analysisFile;
    const std::string sevenDat = pdbRow("t seven.wav").analysisFile;
    const std::string eightDat = pdbRow("t eight.wav").analysisFile;
    require(sixDat.size() == sevenDat.size() && sevenDat.size() == eightDat.size() && sixDat != sevenDat
                && sevenDat != eightDat,
            "16b: the three tracks name three analysis files, their paths the same length");
    const std::int64_t sevenContent = infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                                          .tempoAndKeyIdsForPath(pathToUtf8(onStick / "t seven.wav")).at(0).contentId;
    require(oneLibraryRow("t seven.wav").analysisFile == sevenDat, "16b: t seven's OneLibrary row names its own file");
    // The analysis files of a set, by its .DAT: what a restore would write.
    const auto filesOf = [&](const std::string &dat) {
        std::vector<std::optional<std::string>> out;
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            out.push_back(fileBytes(stick.root / pathFromUtf8(dat.substr(1, dat.size() - 4) + extension)));
        }
        return out;
    };
    const auto pointPdbRowOfSevenAt = [&](const std::string &dat) {
        std::string bytes = bytesOf(pathFromUtf8(pdbFile));
        const std::size_t at = bytes.find(sevenDat);
        require(at != std::string::npos && bytes.find(sevenDat, at + 1) == std::string::npos,
                "t seven's analyze_path is in export.pdb once");
        bytes.replace(at, sevenDat.size(), dat);
        writeBytes(pathFromUtf8(pdbFile), bytes);
        invalidate();
        require(pdbRow("t seven.wav").analysisFile == dat, "t seven's export.pdb row names " + dat);
    };
    const auto pointOneLibraryRowOfSevenAt = [&](const std::string &dat) {
        OneLibrarySql sql(stick.pioneer);
        sql.db.exec("UPDATE content SET analysisDataFilePath = '" + dat + "' WHERE content_id = "
                    + std::to_string(sevenContent));
        invalidate();
    };
    const auto notesOf = [](const QVariantMap &summary) {
        const QVariant notes = summary.value("notes");
        return notes.canConvert<QStringList>() ? notes.toStringList().join(QLatin1Char('\n')) : notes.toString();
    };
    // What a refused restore of t six or t seven must leave: their files,
    // kept entries, Engine grids, tempo and key.
    const auto sixAndSeven = [&]() {
        std::vector<std::optional<std::string>> out;
        for (const std::string &dat : {sixDat, sevenDat}) {
            const auto files = filesOf(dat);
            out.insert(out.end(), files.begin(), files.end());
        }
        for (const std::string name : {"t six.wav", "t seven.wav"}) {
            out.push_back(fileBytes(keptFile(name)));
            out.push_back(fileBytes(keptEngineFile(name)));
            out.push_back(engineGrid(name));
            std::string tempo;
            for (const std::int64_t value : tempoAndKeys(name)) {
                tempo += std::to_string(value) + " ";
            }
            out.push_back(tempo);
        }
        return out;
    };
    // Restore of t six, then of t seven: each left alone, nothing staged;
    // t six's reason names t seven.
    const auto bothLeftAlone = [&](const std::string &where) {
        const auto before = sixAndSeven();
        const QVariantMap six = restoreTrack("t six.wav");
        const QVariantList sixLeft = six.value("leftAlone").toList();
        require(six.value("staged").toInt() == 0 && sixLeft.size() == 1, where + ": t six left alone, nothing staged");
        const QString why = sixLeft[0].toMap().value("why").toString();
        require(why.contains(QStringLiteral("is also the analysis file of \"t seven"))
                    && why.contains(QString::fromStdString(sixDat)) && why.contains(QStringLiteral("t seven")),
                where + ": the reason names t seven and the file: " + why.toStdString());
        const QVariantMap seven = restoreTrack("t seven.wav");
        const QVariantList sevenLeft = seven.value("leftAlone").toList();
        require(seven.value("staged").toInt() == 0 && sevenLeft.size() == 1,
                where + ": t seven left alone, nothing staged");
        require(session->pendingCount() == 0, where + ": nothing waits");
        require(sixAndSeven() == before, where + ": nothing of either track changed");
    };

    // 16b. In export.pdb.
    const std::string pdbBeforePointing = bytesOf(pathFromUtf8(pdbFile));
    {
        pointPdbRowOfSevenAt(sixDat);
        bothLeftAlone("16b");
        writeBytes(pathFromUtf8(pdbFile), pdbBeforePointing);
        invalidate();
        std::cout << "case 16b (export.pdb: a row of another file names the track's analysis file: left alone, saying "
                     "which track) OK\n";
    }

    // 16c. In exportLibrary.db; then in both, with t eight in the same
    //      request: t eight restored, t six and t seven left as they are.
    {
        pointOneLibraryRowOfSevenAt(sixDat);
        bothLeftAlone("16c");
        pointPdbRowOfSevenAt(sixDat);
        bothLeftAlone("16c, both");
        const auto before = sixAndSeven();
        const QVariantMap staged = restorePlaylist(QStringLiteral("Shared"));
        require(staged.value("staged").toInt() == 1 && staged.value("leftAlone").toList().size() == 2,
                "16c: Shared stages t eight alone, t six and t seven left alone");
        require(session->hasChange(RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t eight.wav")),
                "16c: the change is t eight's");
        require(saveNow().value("error").toString().isEmpty(), "16c: saved");
        invalidate();
        require(gridOfFile(eightDat) == originalGrid["t eight.wav"], "16c: t eight's grid back");
        require(sixAndSeven() == before, "16c: t six and t seven as they were");
        undoNow();
        invalidate();
        require(fs::exists(keptFile("t eight.wav")), "16c: undone, t eight's kept entry back");
        writeBytes(pathFromUtf8(pdbFile), pdbBeforePointing);
        pointOneLibraryRowOfSevenAt(sevenDat);
        require(pdbRow("t seven.wav").analysisFile == sevenDat && oneLibraryRow("t seven.wav").analysisFile == sevenDat,
                "16c: t seven names its own file again");
        std::cout << "case 16c (exportLibrary.db, and both: left alone; the other tracks of the request restored) OK\n";
    }

    // 16d. A row of another file naming t eight's .DAT made after its
    //      restore was staged: refused at the save, nothing written, the
    //      summary naming both. In export.pdb (t seven's row pointed at
    //      it), then in exportLibrary.db (a row of t seven's file added).
    {
        const QString eightChange = RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t eight.wav");
        const auto eightNow = [&]() {
            std::vector<std::optional<std::string>> out = filesOf(eightDat);
            out.push_back(fileBytes(keptFile("t eight.wav")));
            out.push_back(fileBytes(keptEngineFile("t eight.wav")));
            out.push_back(engineGrid("t eight.wav"));
            std::string tempo;
            for (const std::int64_t value : tempoAndKeys("t eight.wav")) {
                tempo += std::to_string(value) + " ";
            }
            out.push_back(tempo);
            return out;
        };
        const auto refusedAtSave = [&](const std::string &where, const QString &library,
                                       const std::function<void()> &makeRow, const std::function<void()> &takeRow) {
            require(restoreTrack("t eight.wav").value("staged").toInt() == 1 && session->hasChange(eightChange),
                    where + ": t eight's restore staged");
            makeRow();
            const auto before = eightNow();
            const std::vector<std::string> rowsBefore = othersOf("t eight.wav");
            const std::size_t logBefore = logText().size();
            const QVariantMap saved = saveNow();
            require(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 0,
                    where + ": nothing written");
            invalidate();
            require(eightNow() == before, where + ": t eight's files, kept entries, grids, tempo and key as they were");
            require(othersOf("t eight.wav") == rowsBefore, where + ": every row of the three databases as it was");
            const QString notes = notesOf(saved);
            require(notes.contains(QStringLiteral("kept the analysis it has: another track, \"t seven.wav\", names "
                                                  "the same analysis file in %1")
                                       .arg(library))
                        && notes.contains(QStringLiteral("\"t eight")),
                    where + ": the summary names both tracks: " + notes.toStdString());
            require(!notes.contains(QStringLiteral("it changed since Seabass analysed it")),
                    where + ": and says it once, not in the note for other reasons");
            require(logText().substr(logBefore).find("of another audio file") != std::string::npos,
                    where + ": the log says why");
            takeRow();
            invalidate();
            require(session->pendingCount() == 0, where + ": nothing waits");
        };
        refusedAtSave("16d, export.pdb", QStringLiteral("DeviceLibrary"), [&] { pointPdbRowOfSevenAt(eightDat); },
                      [&] { writeBytes(pathFromUtf8(pdbFile), pdbBeforePointing); });
        // The added row naming the .DAT, then the .2EX, then the .DAT in
        // small letters ("/pioneer/..."): found at the save by the set's
        // keys (#176).
        std::string added;
        for (const std::string &named :
             {eightDat, eightDat.substr(0, eightDat.size() - 3) + "2EX",
              QString::fromStdString(eightDat).toLower().toStdString()}) {
            refusedAtSave(
                "16d, exportLibrary.db, " + named, QStringLiteral("Device Library Plus"),
                [&] {
                    added = testing::copyOneLibraryRow(pathToUtf8(stick.root), std::to_string(sevenContent));
                    testing::execOnOneLibrary(pathToUtf8(stick.root), "UPDATE content SET analysisDataFilePath = '"
                                                                          + named + "' WHERE content_id = " + added);
                    invalidate();
                },
                [&] {
                    testing::execOnOneLibrary(pathToUtf8(stick.root), "DELETE FROM cue WHERE content_id = " + added);
                    testing::execOnOneLibrary(pathToUtf8(stick.root), "DELETE FROM content WHERE content_id = " + added);
                });
        }
        std::cout << "case 16d (a row of another file made after staging: refused at the save, nothing written, the "
                     "summary naming both tracks) OK\n";
    }

    // 16e. More rows of t eight's own file naming its .DAT: a second
    //      export.pdb row, a second OneLibrary row, and a third OneLibrary
    //      row storing the path in other letters (the same file by its
    //      key; the keyed lookup takes the exact spelling alone): restored
    //      as before #162, the kept tempo in every row the restore writes.
    std::uint32_t eightSecondPdbRow = 0;
    {
        const std::int64_t eightContent = infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                                              .tempoAndKeyIdsForPath(pathToUtf8(onStick / "t eight.wav")).at(0).contentId;
        const auto second = testing::addOneLibraryRowSharingItsFile(pathToUtf8(stick.root), std::to_string(eightContent));
        require(second.has_value(), "16e: a second OneLibrary row of t eight names its file");
        const std::string folded = testing::copyOneLibraryRow(pathToUtf8(stick.root), std::to_string(eightContent));
        testing::execOnOneLibrary(pathToUtf8(stick.root), "UPDATE content SET path = '/Contents/UnknownArtist/original_analysis_track_restore_computer/"
                                                              "T EIGHT.WAV' WHERE content_id = " + folded);
        // export.pdb: addTrack() refuses a file or an analysis file a row
        // names, so the row is made for names of the same lengths and then
        // given t eight's, in its bytes.
        std::string tempDat = eightDat;
        char &digit = tempDat[tempDat.rfind('/') - 1];
        digit = digit == 'F' ? 'E' : 'F';
        const std::string tempName = "t eighX.wav";
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            infrastructure::rekordbox::PdbRowWriter::NewTrack track;
            track.pathOnStick = "/Contents/UnknownArtist/original_analysis_track_restore_computer/" + tempName;
            track.title = "t eight again";
            track.analyzePath = tempDat;
            track.bpm = 100.0;
            track.date = "2026-11-30";
            eightSecondPdbRow = rows.addTrack(track);
            require(rows.commit(), "16e: a second export.pdb row made");
        }
        {
            std::string bytes = bytesOf(pathFromUtf8(pdbFile));
            std::size_t at = bytes.find(tempDat);
            require(at != std::string::npos && bytes.find(tempDat, at + 1) == std::string::npos, "16e: its analyze_path once");
            bytes.replace(at, tempDat.size(), eightDat);
            int names = 0;
            for (at = bytes.find(tempName); at != std::string::npos; at = bytes.find(tempName, at + 1)) {
                bytes.replace(at, tempName.size(), "t eight.wav");
                ++names;
            }
            require(names == 2, "16e: its file_path and filename given t eight's");
            writeBytes(pathFromUtf8(pdbFile), bytes);
        }
        invalidate();
        require(infrastructure::rekordbox::PdbRowWriter(pdbFile).trackIdsNamingAnalysisFile(eightDat).size() == 2,
                "16e: two export.pdb rows of t eight name its .DAT");
        const QVariantMap staged = restoreTrack("t eight.wav");
        require(staged.value("staged").toInt() == 1 && staged.value("leftAlone").toList().isEmpty(),
                "16e: t eight's restore staged, nothing left alone");
        const QVariantMap saved = saveNow();
        require(saved.value("error").toString().isEmpty(), "16e: saved");
        invalidate();
        require(!notesOf(saved).contains(QStringLiteral("kept the analysis it has")),
                "16e: no note of a track left alone: " + notesOf(saved).toStdString());
        require(gridOfFile(eightDat) == originalGrid["t eight.wav"] && !fs::exists(keptFile("t eight.wav")),
                "16e: t eight's grid back, its kept entry gone");
        const std::vector<std::int64_t> tempo = tempoAndKeys("t eight.wav");
        require(tempo.size() == 6 && tempo[0] == 11950 && tempo[2] == 11950 && tempo[4] == 11950,
                "16e: the kept tempo in export.pdb and in both OneLibrary rows of the exact spelling");
        const auto secondRow = infrastructure::rekordbox::PdbRowWriter(pdbFile).trackTempoAndKeyId(eightSecondPdbRow);
        require(secondRow && secondRow->tempo == 11950, "16e: and in the second export.pdb row");
        std::cout << "case 16e (more rows of the track's own file on one analysis file, one in other letters: restored "
                     "as before) OK\n";
    }

    // 16f to 16i. Analyse again of "Shared" with a row of t seven naming
    // t eight's analysis file: t eight is left alone at the save, its files,
    // tempo and key as they were, the summary naming t seven; t seven's own
    // files, tempo and key stay; t six, which shares nothing, is analysed
    // in the same save, so a change that left every track alone could not
    // pass. Each save undone after.
    // The row is made after Analyse again staged its tracks (since #176
    // its prepare leaves out a track a standing row shares a file with:
    // 16l), so this is the save's own check.
    const auto analysedWithSharer = [&](const std::string &where, const QString &library,
                                        const std::function<void()> &makeRow, const std::function<void()> &takeRow) {
        require(session->pendingCount() == 0, where + ": nothing waits");
        const auto eightFiles = filesOf(eightDat);
        const auto sevenFiles = filesOf(sevenDat);
        const std::vector<std::int64_t> eightTempo = tempoAndKeys("t eight.wav");
        const std::vector<std::int64_t> sevenTempo = tempoAndKeys("t seven.wav");
        const std::string sixGrid = gridOfFile(sixDat);
        const int analysed = analyseAgain(QStringLiteral("Shared")).value("analysed").toInt();
        std::cerr << "  " << where << ": " << analysed << " of Shared staged for Analyse again\n";
        require(analysed == 3, where + ": every track of Shared staged for Analyse again");
        makeRow();
        const QVariantMap saved = saveNow();
        require(saved.value("error").toString().isEmpty(), where + ": saved");
        invalidate();
        require(filesOf(eightDat) == eightFiles && tempoAndKeys("t eight.wav") == eightTempo,
                where + ": t eight's analysis files, tempo and key as they were");
        require(filesOf(sevenDat) == sevenFiles && tempoAndKeys("t seven.wav") == sevenTempo,
                where + ": t seven's own files, tempo and key as they were");
        require(gridOfFile(sixDat) != sixGrid, where + ": t six analysed again in the same save");
        const QString notes = notesOf(saved);
        require(notes.contains(QStringLiteral("was not analysed again: another track, \"t seven.wav\", names the same "
                                              "analysis file in %1")
                                   .arg(library)),
                where + ": the summary names t seven: " + notes.toStdString());
        undoNow();
        takeRow();
        invalidate();
    };
    // t six given its original back first, so that its analysis again
    // shows (Seabass's grid is not the original).
    {
        require(restoreTrack("t six.wav").value("staged").toInt() == 1, "16f: t six's restore staged");
        require(saveNow().value("error").toString().isEmpty(), "16f: t six restored");
        invalidate();
        require(gridOfFile(sixDat) == originalGrid["t six.wav"], "16f: t six has its original grid");
    }

    // 16f. t seven's export.pdb row names t eight's .DAT.
    const std::string pdbBeforeSharing = bytesOf(pathFromUtf8(pdbFile));
    {
        // After 16e the .DAT of t eight is in export.pdb twice; t seven's
        // own once.
        analysedWithSharer("16f", QStringLiteral("DeviceLibrary"), [&] { pointPdbRowOfSevenAt(eightDat); },
                           [&] { writeBytes(pathFromUtf8(pdbFile), pdbBeforeSharing); });
        std::cout << "case 16f (Analyse again leaves a track an export.pdb row of another file shares an analysis file "
                     "with; the others analysed) OK\n";
    }

    // 16g. t seven's OneLibrary row alone names t eight's .DAT.
    {
        analysedWithSharer("16g", QStringLiteral("Device Library Plus"), [&] { pointOneLibraryRowOfSevenAt(eightDat); },
                           [&] { pointOneLibraryRowOfSevenAt(sevenDat); });
        std::cout << "case 16g (the same with a OneLibrary row alone) OK\n";
    }

    // 16h. t seven's OneLibrary row names t eight's .EXT, then its .2EX,
    //      then its .DAT in small letters ("/pioneer/..."): the save finds
    //      it by the set's keys (#176).
    for (const std::string &named :
         {eightDat.substr(0, eightDat.size() - 3) + "EXT", eightDat.substr(0, eightDat.size() - 3) + "2EX",
          QString::fromStdString(eightDat).toLower().toStdString()}) {
        analysedWithSharer("16h, " + named, QStringLiteral("Device Library Plus"),
                           [&] { pointOneLibraryRowOfSevenAt(named); }, [&] { pointOneLibraryRowOfSevenAt(sevenDat); });
        std::cout << "case 16h, " << named << " (the same with a OneLibrary row naming the set otherwise) OK\n";
    }

    // 16i. No row of another file: t eight, with its rows of 16e (one in
    //      other letters), is analysed again as before #162.
    {
        require(oneLibraryRow("t seven.wav").analysisFile == sevenDat && pdbRow("t seven.wav").analysisFile == sevenDat,
                "16i: t seven names its own file");
        const std::string eightGrid = gridOfFile(eightDat);
        require(analyseAgain(QStringLiteral("Shared")).value("analysed").toInt() == 3, "16i: Shared staged");
        const QVariantMap saved = saveNow();
        require(saved.value("error").toString().isEmpty(), "16i: saved");
        invalidate();
        require(gridOfFile(eightDat) != eightGrid, "16i: t eight analysed again");
        require(!notesOf(saved).contains(QStringLiteral("was not analysed again")),
                "16i: no track left alone: " + notesOf(saved).toStdString());
        undoNow();
        invalidate();
        std::cout << "case 16i (rows of the track's own file in other letters: analysed again as before) OK\n";
    }

    // 16l (#176). A standing row of t seven naming t eight's .DAT (in
    //      export.pdb, in exportLibrary.db, in both): Analyse again of
    //      "Shared" leaves t eight and t seven out before their audio is
    //      analysed (the analyser is asked for t six alone), the reasons
    //      naming the other track; t six is staged. Then no such row: all
    //      three analysed and staged, as before. Each staged run taken back.
    {
        std::mutex analysedLock;
        std::vector<std::string> analysedFiles;
        importer.setAnalyserForTesting([&](const std::string &file, const application::CancellationToken &cancel,
                                           std::string *whyNot) {
            {
                const std::lock_guard<std::mutex> lock(analysedLock);
                analysedFiles.push_back(pathToUtf8(pathFromUtf8(file).filename()));
            }
            return analyseForImport(file, cancel, {}, whyNot);
        });
        const auto run = [&]() {
            analysedFiles.clear();
            const QVariantMap outcome = analyseAgain(QStringLiteral("Shared"));
            std::sort(analysedFiles.begin(), analysedFiles.end());
            return outcome;
        };
        const auto whyOf = [](const QVariantMap &outcome, const QString &name) {
            for (const QVariant &left : outcome.value("leftAloneTracks").toList()) {
                if (left.toMap().value("name").toString() == name) {
                    return left.toMap().value("why").toString();
                }
            }
            return QString();
        };
        const std::string pdbStanding = bytesOf(pathFromUtf8(pdbFile));
        const std::vector<std::pair<std::string, std::function<void()>>> standing{
            {"export.pdb", [&] { pointPdbRowOfSevenAt(eightDat); }},
            {"exportLibrary.db", [&] { pointOneLibraryRowOfSevenAt(eightDat); }},
            {"both", [&] {
                 pointPdbRowOfSevenAt(eightDat);
                 pointOneLibraryRowOfSevenAt(eightDat);
             }}};
        for (const auto &[in, makeRow] : standing) {
            const std::string where = "16l, " + in;
            require(session->pendingCount() == 0, where + ": nothing waits");
            makeRow();
            const QVariantMap outcome = run();
            require(outcome.value("analysed").toInt() == 1 && outcome.value("leftAlone").toInt() == 2,
                    where + ": t six staged, two left alone");
            require(analysedFiles == std::vector<std::string>{"t six.wav"},
                    where + ": only t six's audio analysed, not the tracks left out");
            const QString eightWhy = whyOf(outcome, QStringLiteral("t eight.wav"));
            const QString sevenWhy = whyOf(outcome, QStringLiteral("t seven.wav"));
            require(eightWhy.contains(QStringLiteral("is also the analysis file of \"t seven"))
                        && eightWhy.contains(QStringLiteral("analysing it again would change that track's beat grid"))
                        && eightWhy.contains(QString::fromStdString(eightDat)),
                    where + ": t eight's reason names t seven and the file: " + eightWhy.toStdString());
            require(sevenWhy.contains(QStringLiteral("is also the analysis file of \"t eight")),
                    where + ": t seven's reason names t eight: " + sevenWhy.toStdString());
            importer.dropReanalysis(QStringLiteral("Shared"));
            require(session->pendingCount() == 0, where + ": taken back");
            writeBytes(pathFromUtf8(pdbFile), pdbStanding);
            pointOneLibraryRowOfSevenAt(sevenDat);
            std::cout << "case " << where << " (a standing row of another file: Analyse again leaves the track out "
                                             "before analysing it, saying which track) OK\n";
        }
        // A set whose .DAT is not on the stick, named by OneLibrary rows of
        // t seven and t eight: the save would make it (#362), for two tracks
        // at once, so both are left out as with one that is there (#162).
        {
            const std::string missing = "/PIONEER/USBANLZ/P0ZZ/0000ZZZZ/ANLZ0000.DAT";
            require(!fs::exists(stick.root / pathFromUtf8(missing.substr(1))), "16l: the set is not on the stick");
            const std::int64_t eightContent = infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                                                  .tempoAndKeyIdsForPath(pathToUtf8(onStick / "t eight.wav")).at(0).contentId;
            const auto pointEight = [&](const std::string &dat) {
                OneLibrarySql sql(stick.pioneer);
                sql.db.exec("UPDATE content SET analysisDataFilePath = '" + dat + "' WHERE content_id = "
                            + std::to_string(eightContent));
                invalidate();
            };
            pointOneLibraryRowOfSevenAt(missing);
            pointEight(missing);
            const QVariantMap outcome = run();
            require(outcome.value("analysed").toInt() == 1 && outcome.value("leftAlone").toInt() == 2,
                    "16l, a set not on the stick that two tracks name: both left out, t six staged");
            require(whyOf(outcome, QStringLiteral("t eight.wav")).contains(QStringLiteral("is also the analysis file of \"t seven"))
                        && whyOf(outcome, QStringLiteral("t seven.wav")).contains(QStringLiteral("is also the analysis file of \"t eight"))
                        && !fs::exists(stick.root / pathFromUtf8(missing.substr(1))),
                    "16l, a set not on the stick: each names the other, and it is not made");
            importer.dropReanalysis(QStringLiteral("Shared"));
            require(session->pendingCount() == 0, "16l, a set not on the stick: taken back");
            pointOneLibraryRowOfSevenAt(sevenDat);
            pointEight(eightDat);
            std::cout << "case 16l, a set not on the stick (two tracks name it: not made for either, and said) OK\n";
        }
        const QVariantMap ordinary = run();
        require(ordinary.value("analysed").toInt() == 3 && ordinary.value("leftAlone").toInt() == 0,
                "16l: with no such row, all three staged");
        require(analysedFiles == (std::vector<std::string>{"t eight.wav", "t seven.wav", "t six.wav"}),
                "16l: and all three analysed");
        importer.dropReanalysis(QStringLiteral("Shared"));
        require(session->pendingCount() == 0, "16l: taken back");
        importer.setAnalyserForTesting({});
        std::cout << "case 16l, none (an ordinary playlist: every track analysed and staged) OK\n";
    }

    // 16j and 16k (#176): a row of export.pdb whose analyze_path, then whose
    // file_path, cannot be read, made after staging: of t three (which
    // nothing here restores or analyses), then of the staged track's own
    // row. Seabass cannot tell which rows are a track's or name its
    // analysis files. The restore of t seven, and Analyse again of
    // "Shared", leave their tracks alone: the save goes on, writes nothing
    // (export.pdb's bytes after it are the damaged ones), and its summary
    // says, counted, that Seabass cannot tell. The row made unreadable as
    // pdb_row_index_test's case 6 makes one: a long ASCII string of length
    // 0 where its header is.
    const std::string threeDat = pdbRow("t three.wav").analysisFile;
    const std::string threeFile = "/Contents/UnknownArtist/original_analysis_track_restore_computer/t three.wav";
    require(!threeDat.empty(), "16j: t three names an analysis file");
    // The damaged bytes, written to the stick.
    const auto unreadable = [&](const std::string &string) {
        std::string bytes = bytesOf(pathFromUtf8(pdbFile));
        const std::size_t at = bytes.find(string);
        require(at != std::string::npos && at > 0 && bytes.find(string, at + 1) == std::string::npos,
                string + " is in export.pdb once");
        require(static_cast<unsigned char>(bytes[at - 1]) == (string.size() + 1) * 2 + 1,
                "it is a short ASCII string, its header before it");
        bytes[at - 1] = 0x40;
        bytes[at] = 0;
        bytes[at + 1] = 0;
        writeBytes(pathFromUtf8(pdbFile), bytes);
        invalidate();
        return bytes;
    };
    // What a track's restore or analysis would change, read while export.pdb
    // can be read.
    const auto stateOf = [&](const std::string &name, const std::string &dat) {
        std::vector<std::optional<std::string>> out = filesOf(dat);
        out.push_back(fileBytes(keptFile(name)));
        out.push_back(fileBytes(keptEngineFile(name)));
        out.push_back(engineGrid(name));
        std::string tempo;
        for (const std::int64_t value : tempoAndKeys(name)) {
            tempo += std::to_string(value) + " ";
        }
        out.push_back(tempo);
        return out;
    };
    const std::string pdbReadable = bytesOf(pathFromUtf8(pdbFile));
    // After the save, before the readable bytes go back: export.pdb as the
    // damage left it, so a stray write cannot hide behind the put back.
    const auto saveOnDamaged = [&](const std::string &where, const std::string &damaged) {
        const QVariantMap saved = saveNow();
        require(bytesOf(pathFromUtf8(pdbFile)) == damaged, where + ": export.pdb not written");
        writeBytes(pathFromUtf8(pdbFile), pdbReadable);
        invalidate();
        require(saved.value("error").toString().isEmpty(),
                where + ": the save goes on, not stopped by the row: " + saved.value("error").toString().toStdString());
        require(saved.value("written").toInt() == 0, where + ": nothing written");
        return saved;
    };

    // 16j. The restore of t seven.
    const std::vector<std::pair<std::string, std::string>> restoreRows{
        {"t three's analyze_path", threeDat}, {"t three's file_path", threeFile}, {"its own analyze_path", sevenDat}};
    for (const auto &[what, which] : restoreRows) {
        const std::string where = "16j, " + what;
        require(session->pendingCount() == 0, where + ": nothing waits");
        require(fs::exists(keptFile("t seven.wav")), where + ": t seven has its original kept");
        require(restoreTrack("t seven.wav").value("staged").toInt() == 1, where + ": t seven's restore staged");
        const auto before = stateOf("t seven.wav", sevenDat);
        const std::size_t logBefore = logText().size();
        const QVariantMap saved = saveOnDamaged(where, unreadable(which));
        require(stateOf("t seven.wav", sevenDat) == before, where + ": t seven's files, kept entries, grids, tempo and key "
                                                                    "as they were");
        const QString notes = notesOf(saved);
        require(notes.contains(QStringLiteral("One track kept the analysis it has: a row of rekordbox's libraries on "
                                              "the stick cannot be read, so Seabass cannot tell")),
                where + ": the summary says Seabass cannot tell: " + notes.toStdString());
        require(!notes.contains(QStringLiteral("it changed since Seabass analysed it")),
                where + ": and not that the track changed");
        require(logText().substr(logBefore).find("Seabass cannot tell which rows are its own") != std::string::npos,
                where + ": the log says why");
        require(session->pendingCount() == 0, where + ": nothing waits after");
        std::cout << "case " << where << " (a row that cannot be read at the save: the restore leaves the track "
                                         "alone, saying Seabass cannot tell) OK\n";
    }

    // 16k. Analyse again of "Shared".
    const std::vector<std::pair<std::string, std::string>> analysisRows{
        {"t three's analyze_path", threeDat}, {"t three's file_path", threeFile}, {"t six's own analyze_path", sixDat}};
    for (const auto &[what, which] : analysisRows) {
        const std::string where = "16k, " + what;
        require(session->pendingCount() == 0, where + ": nothing waits");
        require(analyseAgain(QStringLiteral("Shared")).value("analysed").toInt() == 3, where + ": Shared staged");
        const auto before = std::vector{stateOf("t six.wav", sixDat), stateOf("t seven.wav", sevenDat),
                                        stateOf("t eight.wav", eightDat)};
        const QVariantMap saved = saveOnDamaged(where, unreadable(which));
        const auto after = std::vector{stateOf("t six.wav", sixDat), stateOf("t seven.wav", sevenDat),
                                       stateOf("t eight.wav", eightDat)};
        require(after == before, where + ": the three tracks' files, kept entries, grids, tempo and key as they were");
        const QString notes = notesOf(saved);
        require(notes.count(QStringLiteral("3 tracks were not analysed again: a row of rekordbox's libraries on the "
                                           "stick cannot be read, so Seabass cannot tell"))
                        == 1
                    && !notes.contains(QStringLiteral("One track was not analysed again: a row of rekordbox's")),
                where + ": the summary says it once, counted: " + notes.toStdString());
        require(session->pendingCount() == 0, where + ": nothing waits after");
        std::cout << "case " << where << " (a row that cannot be read at the save: Analyse again leaves each track "
                                         "alone, saying it once, counted) OK\n";
    }

    // 18. Analyse again and Restore original analysis mirror the cue
    //     points they move into every OneLibrary row naming the analysis
    //     files just written, whatever spelling of the audio path the row
    //     stores (#166). A track of the case's own: imported, made
    //     rekordbox's, one hot cue on a beat of its grid, a second
    //     OneLibrary row naming the same analysis file.
    {
        writeBeatWav(computer / "y one.wav", 43, 120.0);
        require(importer.importFiles(pioneer, engine, QVariantList{pathToQString(computer / "y one.wav")},
                                     QStringLiteral("Spell"), true),
                "18: the import starts");
        require(waitFor(&importer, &TrackImportController::busyChanged, [&] { return !importer.busy(); }),
                "18: import ends");
        require(saveNow().value("error").toString().isEmpty(), "18: the import is saved");
        writeBeatWav(onStick / "y one.wav", 43, 120.0, 0.28);
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            if (fs::exists(anlzOf("y one.wav", extension))) {
                AnlzFile file = AnlzFile::readRaw(pathToUtf8(anlzOf("y one.wav", extension)));
                touchWaveforms(file);
                file.writeRaw(pathToUtf8(anlzOf("y one.wav", extension)));
            }
        }
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            rows.setTrackTempoAndKey(static_cast<std::uint32_t>(std::stoul(pdbRow("y one.wav").sourceId)), 119.5, "");
            require(rows.commit(), "18: export.pdb takes rekordbox's tempo");
        }
        infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
            .setTempoAndKeyForPath(pathToUtf8(onStick / "y one.wav"), 119.5, "");
        {
            local::AnalysisLedger without = ledger();
            without.erase(keyOf("y one.wav"));
            std::string error;
            require(local::writeAnalysisLedger(stick.root, without, [](const std::string &) {}, &error), error);
            local::BeatGridLedger lines = gridLedger();
            lines.erase(keyOf("y one.wav"));
            require(local::writeBeatGridLedger(stick.root, lines, &error), error);
        }
        invalidate();
        const auto yGrid =
            infrastructure::rekordbox::readTrackAnalysis(pathToUtf8(stick.pioneer), pdbRow("y one.wav").sourceId).beats;
        require(yGrid.size() > 20, "18: y one has a grid");
        const double yBeat = std::round(yGrid[8].timeMs);
        require(session->stage(std::make_unique<AddCueChange>(QStringLiteral("rekordbox"), pioneer,
                                                              QString::fromStdString(pdbRow("y one.wav").sourceId),
                                                              yBeat, QStringLiteral("hot"), 1,
                                                              QStringLiteral("#00FF00"), QStringLiteral("drop"), false,
                                                              0.0, QStringLiteral("y one"))),
                "18: the cue is staged");
        require(saveNow().value("error").toString().isEmpty(), "18: the cue is saved");
        invalidate();
        require(std::abs(hotCueOf(pdbRow("y one.wav")) - yBeat) < 1.0, "18: the cue is on the beat");
        const std::string yContent = std::to_string(
            infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                .tempoAndKeyIdsForPath(pathToUtf8(onStick / "y one.wav"))
                .at(0)
                .contentId);
        const auto second = testing::addOneLibraryRowSharingItsFile(pathToUtf8(stick.root), yContent);
        require(second.has_value(), "18: a second OneLibrary row naming the same analysis file");
        // The hot cue 1 the row's cue table holds.
        const auto tableCueOf = [&](const std::string &contentId) {
            for (const domain::CueTableEntry &entry :
                 infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                     .cueTableOf(std::stoll(contentId))) {
                if (entry.understood() && entry.cue.kind == domain::CuePoint::Kind::Hot && entry.cue.hotCueNumber == 1
                    && !entry.cue.isLoop) {
                    return entry.cue.positionMs;
                }
            }
            return -1.0;
        };
        // First spelling: the second row's path in capitals beside the
        // exact one. Analyse again moves the cue with the grid, the restore
        // moves it back; both rows' cue tables follow the file at each save.
        {
            const std::string what = "18, a row in capitals beside the exact spelling";
            testing::execOnOneLibrary(pathToUtf8(stick.root),
                                      "UPDATE content SET path = upper(path) WHERE content_id = " + *second);
            invalidate();
            require(analyseAgain(QStringLiteral("Spell")).value("analysed").toInt() == 1,
                    what + ": staged for Analyse again");
            require(importer.setMoveCuesForAll(true), what + ": the cue switch set");
            require(saveNow().value("error").toString().isEmpty(), what + ": Analyse again saved");
            invalidate();
            const double movedAt = hotCueOf(pdbRow("y one.wav"));
            require(std::abs(movedAt - yBeat) > 10.0, what + ": the cue moved with the grid in DeviceLibrary");
            for (const std::string &row : {yContent, *second}) {
                require(std::abs(tableCueOf(row) - movedAt) < 1.0,
                        what + ": the row's cue table after Analyse again (content_id " + row + "): "
                            + std::to_string(tableCueOf(row)) + " against " + std::to_string(movedAt));
            }
            const QVariantMap staged = restoreTrack("y one.wav");
            require(staged.value("staged").toInt() == 1, what + ": the restore staged");
            require(restorer.setMoveCuesBack(RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/y one.wav"),
                                             true),
                    what + ": the cue switch set");
            require(saveNow().value("error").toString().isEmpty(), what + ": the restore saved");
            invalidate();
            require(std::abs(hotCueOf(pdbRow("y one.wav")) - yBeat) < 1.0, what + ": the cue back on the beat");
            for (const std::string &row : {yContent, *second}) {
                require(std::abs(tableCueOf(row) - yBeat) < 1.0,
                        what + ": the row's cue table after the restore (content_id " + row + "): "
                            + std::to_string(tableCueOf(row)) + " against " + std::to_string(yBeat));
            }
            std::cout << "case " << what << " OK\n";
        }
        // Second spelling: two folded spellings, no exact one, made after
        // Analyse again kept the original with the exact spelling still
        // there. The restore finds no row by the path at all; its rows'
        // cue tables must still follow the file.
        {
            const std::string what = "18, two folded spellings, no exact one";
            require(analyseAgain(QStringLiteral("Spell")).value("analysed").toInt() == 1,
                    what + ": staged for Analyse again");
            require(importer.setMoveCuesForAll(true), what + ": the cue switch set");
            require(saveNow().value("error").toString().isEmpty(), what + ": Analyse again saved");
            invalidate();
            const double movedAt = hotCueOf(pdbRow("y one.wav"));
            require(std::abs(movedAt - yBeat) > 10.0, what + ": the cue moved with the grid in DeviceLibrary");
            testing::execOnOneLibrary(pathToUtf8(stick.root),
                                      "UPDATE content SET path = upper(path) WHERE content_id = " + yContent);
            testing::execOnOneLibrary(pathToUtf8(stick.root),
                                      "UPDATE content SET path = lower(path) WHERE content_id = " + *second);
            invalidate();
            const QVariantMap staged = restoreTrack("y one.wav");
            require(staged.value("staged").toInt() == 1, what + ": the restore staged");
            require(restorer.setMoveCuesBack(RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/y one.wav"),
                                             true),
                    what + ": the cue switch set");
            require(saveNow().value("error").toString().isEmpty(), what + ": the restore saved");
            invalidate();
            require(std::abs(hotCueOf(pdbRow("y one.wav")) - yBeat) < 1.0, what + ": the cue back on the beat");
            for (const std::string &row : {yContent, *second}) {
                require(std::abs(tableCueOf(row) - yBeat) < 1.0,
                        what + ": the row's cue table after the restore (content_id " + row + "): "
                            + std::to_string(tableCueOf(row)) + " against " + std::to_string(yBeat));
            }
            std::cout << "case " << what << " OK\n";
        }
    }

    // 229. The reported path. The catalog cache the app reads through is
    //      a stand-in over the real reads here, which holds the first read
    //      of Engine's catalog after `hold` until the test lets it go: a
    //      load_database() that no token interrupts. Kept to the end of
    //      the process, as the warm's rerun reads through it too.
    {
        struct Hold
        {
            std::mutex mutex;
            std::condition_variable cv;
            bool hold = false;
            bool letGo = false;
            int opened = 0;
        };
        auto hold = std::make_shared<Hold>();
        auto *held = new LibraryCatalogCache(
            [hold, real = LibraryCatalogCache::realStageForTesting()](
                LibraryCatalogCache::Detail detail, const std::string &format, const std::string &path,
                std::vector<domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                application::ProgressReporter &progress, application::CancellationToken cancel) {
                std::unique_lock<std::mutex> lock(hold->mutex);
                if (hold->hold && format == "engine") {
                    hold->hold = false;
                    ++hold->opened;
                    hold->cv.notify_all();
                    hold->cv.wait(lock, [&] { return hold->letGo; });
                }
                lock.unlock();
                real(detail, format, path, tracks, notes, progress, cancel);
            },
            LibraryCatalogCache::realMtimeForTesting());
        LibraryCatalogCache::setInstanceForTesting(held);
        // The controller warms this stick after a save once it has warmed
        // it before, as Browse has.
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return keptRecordsCachedForTesting(stick.root) > 0; }), "229: warmed");
        // That warm, and any prefetch, over: one still running when the
        // save starts is stopped and run again as the save ends, before
        // the hold below is armed, and would leave the catalog cached.
        require(waitUntil([] {
                    auto &prefetches = application::PrefetchRegistry::instance();
                    return prefetches.liveTicketsForTesting() == 0 && prefetches.owedForTesting() == 0;
                }),
                "229: no prefetch running");
        // Armed once the save's own reads are over: when it stops writing,
        // which is before it says it finished, and so before the warm.
        bool sawWriting = false;
        bool armed = true;
        const QMetaObject::Connection arm = QObject::connect(session, &LibraryEditSession::stateChanged, [&] {
            if (session->writing()) {
                sawWriting = true;
            } else if (sawWriting && armed) {
                armed = false;
                std::lock_guard<std::mutex> lock(hold->mutex);
                hold->hold = true;
            }
        });
        require(session->stage(std::make_unique<AddCueChange>(QStringLiteral("engine"), engine,
                                                              QString::fromStdString(engineRow("t one.wav").sourceId),
                                                              onBeat, QStringLiteral("hot"), 6, QStringLiteral("#00FF00"),
                                                              QStringLiteral("229"), false, 0.0, QStringLiteral("t one"))),
                "229: a cue staged");
        require(saveNow().value("error").toString().isEmpty(), "229: saved");
        QObject::disconnect(arm);
        require(waitUntil([&] {
                    std::lock_guard<std::mutex> lock(hold->mutex);
                    return hold->opened == 1;
                }),
                "229: the warm saveFinished started holds Engine's catalog open");
        const std::string before = bytesOf(stick.db);
        finished.clear();
        session->undoLastSave();
        for (int i = 0; i < 60 && finished.isEmpty(); ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QThread::msleep(50);
        }
        const bool waited = finished.isEmpty() && bytesOf(stick.db) == before;
        if (!waited) {
            std::cerr << "229: the undo did not wait for the warm: finished " << finished.size() << ", m.db "
                      << (bytesOf(stick.db) == before ? "as it was" : "replaced") << ", label \""
                      << session->writeLabel().toStdString() << "\"\n";
        }
        {
            std::lock_guard<std::mutex> lock(hold->mutex);
            hold->letGo = true;
        }
        hold->cv.notify_all();
        require(waited, "229: m.db not replaced while the warm had it open");
        require(session->writeLabel().contains(QStringLiteral("Waiting for Seabass to finish reading")),
                "229: the page said what the undo waits for: " + session->writeLabel().toStdString());
        require(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }),
                "229: the undo ends once the warm let go");
        const QString error = finished.first().at(0).toMap().value("error").toString();
        require(error.isEmpty(), "229: the undo is done: " + error.toStdString());
        require(bytesOf(stick.db) != before, "229: m.db put back by the undo");
        invalidate();
        std::cout << "case 229 (the warm saveFinished starts gives way to the Undo right after it) OK\n";
    }

    // 18 (M1 of #453). t four: Analyse again moved none of its cue points,
    // so its restore has no cue switch, and "off" is the rule's default,
    // not the person's answer. A hot cue set in Engine on today's beat
    // since: the original grid would move the beat from under it. The
    // dialog lists the track with its own "Restore the beat grid anyway",
    // off; the save leaves both grids and says so; ticked, both go back and
    // the cue point stays where it is.
    const QString fourId =
        RestoreAnalysisChange::idFor("/Contents/UnknownArtist/original_analysis_track_restore_computer/t four.wav");
    {
        const std::string fourEngineId = engineRow("t four.wav").sourceId;
        // Closed again before the save: it keeps m.db open, and on Windows a
        // save waits for as long as anything does.
        const double todaysBeat = [&] {
            infrastructure::engine::LibdjinteropEngineCueWriter reader(stick.engineUtf8());
            const std::vector<double> played = reader.playedBeatsMs(fourEngineId);
            require(played.size() > 20, "18: t four has Engine's grid of today");
            return std::round(played[10] + reader.cueTimelineShiftMs(fourEngineId));
        }();
        require(session->stage(std::make_unique<AddCueChange>(QStringLiteral("engine"), engine,
                                                              QString::fromStdString(fourEngineId), todaysBeat,
                                                              QStringLiteral("hot"), 2, QStringLiteral("#00FF00"),
                                                              QStringLiteral("today"), false, 0.0, QStringLiteral("t four"))),
                "18: the Engine cue is staged");
        require(saveNow().value("error").toString().isEmpty(), "18: the cue is saved");
        invalidate();
        const auto fourEngineCue = [&] {
            for (const auto &cue : engineRow("t four.wav").cues) {
                if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == 2) {
                    return cue.positionMs;
                }
            }
            return -1.0;
        };
        const double cueBefore = fourEngineCue();
        require(std::abs(cueBefore - todaysBeat) < 1.5, "18: the cue sits on today's beat");
        const std::string fourDat = datGrid("t four.wav");
        const std::string fourEngine = engineGrid("t four.wav");
        require(fourEngine != originalEngineGrid["t four.wav"], "18: Analyse again's grid in Engine");

        const QVariantMap prepared = restoreTrack("t four.wav");
        require(restorer.cueReview().isEmpty(), "18: no cue point of t four to move back, no switch");
        const QVariantList listed = restorer.gridOverCuesReview();
        require(listed.size() == 1 && listed[0].toMap().value("changeId").toString() == fourId
                    && listed[0].toMap().value("offBeat").toInt() == 1
                    && !listed[0].toMap().value("anyway").toBool(),
                "18: the dialog lists t four, 1 cue point, unticked");
        require(prepared.value("gridOverCuesTracks").toInt() == 1, "18: and counts it");
        const QVariantMap left = saveNow();
        const QString notes = left.value("notes").toString();
        require(left.value("error").toString().isEmpty(), "18: the save lands");
        invalidate();
        require(engineGrid("t four.wav") == fourEngine && datGrid("t four.wav") == fourDat,
                "18 (M1): both grids left as they are");
        require(fs::exists(keptFile("t four.wav")) && fs::exists(keptEngineFile("t four.wav")),
                "18: its originals stay kept");
        require(notes.contains(QLatin1String("\"t four\"")) && notes.contains(QLatin1String("Restore the beat grid anyway")),
                "18: the summary names it and the tick: " + notes.toStdString());

        restoreTrack("t four.wav");
        require(restorer.setRestoreGridAnyway(fourId, true), "18: anyway ticked");
        require(restorer.gridOverCuesReview().value(0).toMap().value("anyway").toBool(), "18: and shown ticked");
        require(saveNow().value("error").toString().isEmpty(), "18: anyway: saved");
        invalidate();
        require(engineGrid("t four.wav") == originalEngineGrid["t four.wav"] && datGrid("t four.wav") == originalGrid["t four.wav"],
                "18: anyway: both grids back");
        require(std::abs(fourEngineCue() - cueBefore) < 1.0, "18: anyway: the cue point stays where it was");
        undoNow();
        invalidate();
        std::cout << "case 18 (no cue switch: today's cue points measured, the track listed with its own tick) OK\n";
    }

    // 19 (M2 of #453). t four again, its Engine original no longer named by
    // its record: the restore puts rekordbox's back alone, with no Engine
    // row to ask. A hot cue in rekordbox on today's beat: the kept .DAT
    // would move the beat from under it, and the track stays as it is.
    {
        const fs::path recordFile = local::keptRekordboxRecordFile(stick.root, keyOf("t four.wav"));
        const std::string recordBefore = bytesOf(recordFile);
        {
            local::StickKeptRekordboxAnalysisStore store(stick.root);
            auto record = store.findRecord(keyOf("t four.wav"));
            require(record.status == local::KeptRekordboxRecordLookup::Status::Found && !record.record.engineKept.empty(),
                    "19: t four's record names Engine's original");
            record.record.engineKept.clear();
            store.keepRecord(record.record);
        }
        const auto beats =
            infrastructure::rekordbox::readTrackAnalysis(pathToUtf8(stick.pioneer), pdbRow("t four.wav").sourceId).beats;
        require(beats.size() > 20, "19: t four has today's grid in rekordbox");
        const double todaysBeat = std::round(beats[12].timeMs);
        require(session->stage(std::make_unique<AddCueChange>(QStringLiteral("rekordbox"), pioneer,
                                                              QString::fromStdString(pdbRow("t four.wav").sourceId),
                                                              todaysBeat, QStringLiteral("hot"), 3, QStringLiteral("#00FF00"),
                                                              QStringLiteral("today"), false, 0.0, QStringLiteral("t four"))),
                "19: the rekordbox cue is staged");
        require(saveNow().value("error").toString().isEmpty(), "19: the cue is saved");
        invalidate();
        const std::string fourDat = datGrid("t four.wav");
        const std::string fourEngine = engineGrid("t four.wav");
        require(fourDat != originalGrid["t four.wav"], "19: Analyse again's grid in rekordbox");

        restoreTrack("t four.wav");
        const QVariantList listed = restorer.gridOverCuesReview();
        require(listed.size() == 1 && listed[0].toMap().value("offBeat").toInt() == 1,
                "19: the dialog lists t four, 1 cue point");
        const QVariantMap left = saveNow();
        const QString notes = left.value("notes").toString();
        require(left.value("error").toString().isEmpty(), "19: the save lands");
        invalidate();
        require(datGrid("t four.wav") == fourDat && engineGrid("t four.wav") == fourEngine,
                "19 (M2): the .DAT goes back measured, and stays as it is");
        require(fs::exists(keptFile("t four.wav")), "19: its original stays kept");
        require(notes.contains(QLatin1String("\"t four\"")) && notes.contains(QLatin1String("Restore the beat grid anyway")),
                "19: the summary names it: " + notes.toStdString());

        restoreTrack("t four.wav");
        require(restorer.setRestoreGridAnyway(fourId, true), "19: anyway ticked");
        require(saveNow().value("error").toString().isEmpty(), "19: anyway: saved");
        invalidate();
        require(datGrid("t four.wav") == originalGrid["t four.wav"] && engineGrid("t four.wav") == fourEngine,
                "19: anyway: rekordbox's grid back, Engine's as it was");
        undoNow();
        invalidate();
        writeBytes(recordFile, recordBefore);
        invalidate();
        std::cout << "case 19 (no Engine row to ask: the kept .DAT measured all the same) OK\n";
    }

    // 20. t four's analysis files, kept in another folder, moved by Library
    //     Health to the one its path gives.
    {
        const std::string name = "t four.wav";
        const KeptOriginalView before = viewOf(name);
        require(before.available && !before.beats.empty() && !before.detail.columns.empty(), "20: t four's original shows");
        const std::string rightDat = pdbRow(name).analysisFile;
        const std::string wrongDat = "/PIONEER/USBANLZ/P0TW/00000020/ANLZ0000.DAT";
        const fs::path right = anlzOf(name, "DAT").parent_path();
        const fs::path wrong = (stick.root / pathFromUtf8(wrongDat.substr(1))).parent_path();
        fs::create_directories(wrong);
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            if (fs::exists(anlzOf(name, extension))) {
                fs::copy_file(anlzOf(name, extension), wrong / ("ANLZ0000." + std::string(extension)));
            }
        }
        const std::int64_t content = infrastructure::onelibrary::OneLibraryCueWriter(pathToUtf8(stick.pioneer))
                                         .tempoAndKeyIdsForPath(pathToUtf8(onStick / name)).at(0).contentId;
        {
            infrastructure::rekordbox::PdbRowWriter rows(pdbFile);
            std::string refusal;
            require(rows.setTrackAnalyzePath(static_cast<std::uint32_t>(std::stoul(pdbRow(name).sourceId)), wrongDat, &refusal)
                        && rows.commit(),
                    "20: export.pdb names the other folder: " + refusal);
            OneLibrarySql sql(stick.pioneer);
            sql.db.exec("UPDATE content SET analysisDataFilePath = '" + wrongDat + "' WHERE content_id = " + std::to_string(content));
            local::StickKeptRekordboxAnalysisStore store(stick.root);
            auto kept = store.find(keyOf(name));
            require(kept.entry.files.size() == 1, "20: one set is kept");
            kept.entry.files[0].datPath = wrongDat;
            store.keep(kept.entry, store.findRecord(keyOf(name)).record);
        }
        fs::remove_all(right);
        invalidate();
        require(viewOf(name).available, "20: and from the other folder");
        AnalysisFolderFix fix;
        fix.trackPath = "/Contents/UnknownArtist/original_analysis_track_restore_computer/" + name;
        fix.oldDat = wrongDat;
        fix.rekordbox = true;
        fix.oneLibrary = true;
        fix.name = QStringLiteral("t four");
        require(session->stage(std::make_unique<FixAnalysisFolderChange>(pioneer, std::vector{fix})), "20: the move is staged");
        require(saveNow().value("error").toString().isEmpty(), "20: the move is saved");
        invalidate();
        require(pdbRow(name).analysisFile == rightDat && !fs::exists(wrong / "ANLZ0000.DAT"), "20: the files are moved");
        const KeptOriginalView after = viewOf(name);
        require(after.available && sameColumns(after.detail, before.detail) && sameBeats(after.beats, before.beats, 1e12)
                    && after.beats.size() == before.beats.size() && after.nowIsSeabass == before.nowIsSeabass,
                "20: the original as before the move: " + after.why);
        OriginalAnalysisView view;
        view.request(QStringLiteral("rekordbox"), pioneer, QString::fromStdString(pdbRow(name).sourceId), fileOf(name));
        require(waitFor(&view, &OriginalAnalysisView::changed, [&] { return view.available(); }), "20: the page's view shows it too");
        std::cout << "case 20 (the original shows after Library Health moved the analysis files) OK\n";
    }

    // 17. The stick goes, told by the registry's MediaController: the
    //     controller forgets its names and records and stops its warms.
    //     Last: the stick is then gone for the controller.
    {
        restorer.warmKeptCounts(pioneer, engine);
        require(waitUntil([&] { return keptRecordsCachedForTesting(stick.root) > 0
                                       && restorer.keptOriginalOf(pioneer, engine, fileOf("t four.wav")) == "both"; }),
                "17: warmed");
        seabass::gui::MediaController media;
        registry->setMediaController(&media);
        emit media.stickRemoved(registry->libraryIdForPath(pioneer), QStringLiteral("STICK"));
        require(keptRecordsCachedForTesting(stick.root) == 0, "17: its records forgotten");
        require(restorer.keptOriginalOf(pioneer, engine, fileOf("t four.wav")).isEmpty(), "17: and its names");
        registry->setMediaController(nullptr);
        std::cout << "case 17 (a stick that goes takes its records along) OK\n";
    }
    // Ended as the app ends (endProcess()): a warm a save started, a
    // prepare or a view's read could still run when main returned, and the
    // exit handlers and static destructors freed the caches under it
    // (#182: mekka's cores). Waited for within its two seconds, else _Exit.
    return seabass::gui::endProcess(0);
}
