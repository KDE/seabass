// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Metadata Backup keeps a track's beat grid and waveforms, per library,
// and puts them back (#149), on copies of a fixture stick:
//
//   metadata_analysis_backup_test <tests/fixtures/anonymized_library> [--scratch <dir>]
//   metadata_analysis_backup_test <tests/fixtures/cue-offsets/stick> --detailed [--scratch <dir>]
//
// The fixture is copied under <dir> (ctest passes one in the build
// folder), else under the test's scratch root; taken away after a run
// that passes.
//
// The first is the anonymised library (rekordbox/ and engine/, no audio);
// the second a whole small stick with rekordbox's own detailed and colour
// waveforms and the audio files, where every case must see a detailed
// waveform of real columns (--detailed), so the waveform checks compare
// something.
//
// For each of rekordbox (export.pdb's rows), OneLibrary (exportLibrary.db's
// rows) and Engine (m.db):
//
// 1. Backup: a track's analysis read off the stick and kept in the store
//    comes back, from a store opened afresh, as the stick holds it: the
//    same bytes, the same grid and overview decoded from them. Kept a
//    second time it adds no file (content addressed).
// 2. Round trip: the stick's analysis is then replaced by another track's
//    (rekordbox and OneLibrary as Analyse again replaces it, the cue lists
//    left as they were; Engine's columns and overview file), and put back
//    from the store: grid, overview waveform and detailed waveform are the
//    original's again, and the cue lists are the ones on the stick.
// 3. rekordbox only: the analysis files gone altogether, put back whole.
// 4. A second, different analysis of the same track kept beside the
//    first: the store gives the newer back, and the first is still there
//    to be asked for after it.
// 5. The review's cases (#149 review 1-17): the cue lists changed on the
//    stick after the backup stay; the stick's PPTH stays (put back onto
//    another track's set); a stick with an .EXT the backup has not is
//    refused, nothing written; a damaged part is reported and written
//    again; parts no record names are swept, and a failed record leaves
//    none; a store written as an older Seabass writes it (schema 4, no
//    analyses tables) gains the tables, its rows intact; the audio size
//    joins a record kept without one; Engine put back onto another row
//    (its own overview place), an overview file deleted on the stick put
//    back, and one the backup has not refused; the rekordbox-import mark
//    kept with the record; a OneLibrary row naming other analysis files
//    than export.pdb's gets its own record (backUpAnalyses()), the
//    detailed waveforms left out when switched off, and a second run skips
//    what did not change.
// 6. The second review's cases: a run skips a set only where its .DAT
//    reads as kept (the .DAT is read every run, its time not trusted) and
//    the record's parts are all on disk; an Engine row only where its
//    columns, mark and overview file are as kept; a damaged .EXT, or one
//    over the part limit, left out on purpose and kept as the stick has it
//    at a restore; a record whose row left the store is left out, the rest
//    kept; two store handles: a sweep never takes a part a run has found
//    and will name, and a run whose part a sweep took leaves its record
//    out; a restore's leftovers beside a set taken away, and one cut short
//    refused.
// 7. The third review's cases: two files of one song (one stored row)
//    each keep and get back their own analysis, nothing pending after one
//    Save; a damaged .EXT, or one over the limit, pends no Save; a file's
//    time reads its whole second; the time compared exactly; the audio
//    size decides a skip; a set that changed while it was read is not
//    kept; a sweep checks again under the lock; a file changed since a
//    restore read it, or one that does not read back, fails the write.
// 8. The history (the first analysis and the last two different ones, cue
//    edits not counted), tables of version 1 migrated with their records,
//    Seabass's own grids marked from the stick's analysis ledger, Engine
//    1.x said once, and two runs writing one part at one moment.

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <zlib.h>

#include <djinterop/engine/v3/beat_data_blob.hpp>

#include "application/ports/progress_reporter.hpp"
#include "application/prefetch_registry.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/track.hpp"
#include "domain/track_analysis.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/metadata_analysis_backup.hpp"
#include "infrastructure/local/metadata_analysis_restore.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#include "infrastructure/whole_file.hpp"

#include "fixture_copy.hpp"
#include "read_stops.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "restore_over_cues_453.hpp"
#include "scratch_path.hpp"

using namespace seabass;
namespace fs = std::filesystem;
namespace local = infrastructure::local;
using infrastructure::rekordbox::AnlzFile;

namespace
{

int failures = 0;
bool detailedRequired = false;
fs::path scratchDir;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        ++failures;
    }
}

// Ends the case: what follows needs it.
bool require(bool ok, const std::string &what)
{
    check(ok, what);
    return ok;
}

bool sameBeats(const std::vector<domain::Beat> &a, const std::vector<domain::Beat> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::abs(a[i].timeMs - b[i].timeMs) > 1e-6 || a[i].beatInBar != b[i].beatInBar) {
            return false;
        }
    }
    return true;
}

bool sameColumns(const std::vector<domain::WaveformColumn> &a, const std::vector<domain::WaveformColumn> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].low != b[i].low || a[i].mid != b[i].mid || a[i].high != b[i].high) {
            return false;
        }
    }
    return true;
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

int filesUnder(const fs::path &dir)
{
    int n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            ++n;
        }
    }
    return n;
}

struct Stick
{
    fs::path root, pioneer, engine;
};

Stick makeStick(const fs::path &fixture, const std::string &name)
{
    Stick s;
    s.root = (scratchDir.empty() ? seabass::testing::scratchRoot() : scratchDir) / name;
    fs::remove_all(s.root);
    s.pioneer = s.root / "PIONEER";
    s.engine = s.root / "Engine Library";
    std::error_code ec;
    // A whole stick (PIONEER, Engine Library, Contents) or the anonymised
    // library's two folders.
    const bool wholeStick = fs::exists(fixture / "PIONEER");
    seabass::testing::copyPioneerFixture(wholeStick ? fixture / "PIONEER" : fixture / "rekordbox", s.pioneer, ec);
    if (ec) {
        throw std::runtime_error("cannot copy the rekordbox fixture: " + ec.message());
    }
    fs::copy(wholeStick ? fixture / "Engine Library" : fixture / "engine", s.engine, fs::copy_options::recursive, ec);
    if (ec) {
        throw std::runtime_error("cannot copy the Engine fixture: " + ec.message());
    }
    if (wholeStick && fs::exists(fixture / "Contents")) {
        fs::copy(fixture / "Contents", s.root / "Contents", fs::copy_options::recursive, ec);
        if (ec) {
            throw std::runtime_error("cannot copy the audio of the fixture: " + ec.message());
        }
    }
    return s;
}

std::vector<domain::Track> rowsOf(application::LibraryReader &reader)
{
    return application::ScanLibrary(reader).execute();
}

// A store of its own, the track put in it, and its row id.
struct StoredRow
{
    fs::path databasePath;
    std::int64_t id = 0;
};

StoredRow storeTrack(const Stick &s, const domain::Track &track, const std::string &name)
{
    StoredRow row;
    row.databasePath = s.root / ("store-" + name) / "metadata.db";
    local::MetadataStore store(row.databasePath);
    local::MetadataSource source;
    source.stickRoot = s.root;
    source.libraryId = "library-149";
    source.stickLabel = "FIX149";
    source.catalogModifiedAt = 1'750'000'000;
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    const auto summary = store.store({track}, source, progress, cancel);
    const auto all = store.readAll();
    if (all.size() == 1) {
        row.id = std::stoll(all.front().sourceId);
    } else {
        std::cerr << name << ": stored " << all.size() << " rows of 1 track (added " << summary.tracksAdded
                  << ", without identity " << summary.tracksWithoutIdentity << "; title '" << track.title
                  << "', file '" << track.filePath << "')" << std::endl;
    }
    return row;
}

// The audio file's size on disk, as a backup run reads it; 0 where the
// fixture has no audio.
uint64_t audioBytesOf(const domain::Track &track)
{
    std::error_code ec;
    const auto size = fs::file_size(pathFromUtf8(track.filePath), ec);
    return ec ? 0 : size;
}

local::MetadataStore::AnalysisLookup::Status found()
{
    return local::MetadataStore::AnalysisLookup::Status::Found;
}

// ---- rekordbox and OneLibrary ------------------------------------------

const char *const AnlzExtensions[] = {"DAT", "EXT", "2EX"};

fs::path anlzFile(const Stick &s, const std::string &analyzePath, const std::string &extension)
{
    return s.pioneer
        / pathFromUtf8(infrastructure::rekordbox::anlzSiblingRelativePath(analyzePath, "." + extension));
}

constexpr std::uint32_t Ppth = 0x50505448;  // "PPTH"

// Writes `bytes` as a new file at `path`: the copied fixture's analysis
// files are hard links to the committed ones (fixture_copy.hpp), and a
// write in place would change those.
void replaceFile(const fs::path &path, const std::string &bytes)
{
    std::error_code ec;
    fs::remove(path, ec);
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

// The file's own copy, its link to the fixture broken, so its time can
// be set.
void ownCopy(const fs::path &path)
{
    replaceFile(path, readFile(path));
}

using seabass::testing::ReadStops;

std::string sectionBytes(const std::string &file, std::uint32_t fourcc)
{
    for (const auto &section : AnlzFile::fromBytes(file, "a file").sections) {
        if (section.fourcc == fourcc) {
            return section.rawBytes;
        }
    }
    return {};
}

std::map<std::string, std::optional<std::string>> setOnStick(const Stick &s, const std::string &analyzePath)
{
    std::map<std::string, std::optional<std::string>> files;
    for (const char *extension : AnlzExtensions) {
        const fs::path path = anlzFile(s, analyzePath, extension);
        files[extension] = fs::exists(path) ? std::optional<std::string>(readFile(path)) : std::nullopt;
    }
    return files;
}

// The DJ's edit since the backup: in each file, the cue lists of one kind
// (PCOB, PCO2: hot cues, then memory cues) swapped, so each list sits
// where the other was.
void changeCueLists(const Stick &s, const std::string &analyzePath)
{
    for (const char *extension : AnlzExtensions) {
        const fs::path target = anlzFile(s, analyzePath, extension);
        if (!fs::exists(target)) {
            continue;
        }
        AnlzFile file = AnlzFile::readRaw(pathToUtf8(target));
        std::map<std::uint32_t, std::vector<std::size_t>> at;
        for (std::size_t i = 0; i < file.sections.size(); ++i) {
            if (infrastructure::rekordbox::isCueListSection(file.sections[i].fourcc)) {
                at[file.sections[i].fourcc].push_back(i);
            }
        }
        for (const auto &[fourcc, places] : at) {
            if (places.size() >= 2) {
                std::swap(file.sections[places[0]].rawBytes, file.sections[places[1]].rawBytes);
            }
        }
        file.writeRaw(pathToUtf8(target));
    }
}

struct AnlzState
{
    std::vector<domain::Beat> beats;
    std::vector<domain::WaveformColumn> overview;
    domain::DetailWaveform detail;
    // Every cue list section of every file, in order: what a restore of
    // the analysis must leave as it is.
    std::vector<std::string> cueLists;
    std::map<std::string, std::string> bytes;
};

AnlzState anlzStateFrom(infrastructure::rekordbox::AnlzByteSource &source, const std::string &analyzePath,
                        const std::function<std::optional<std::string>(const std::string &)> &bytesOf)
{
    AnlzState state;
    const domain::TrackAnalysis analysis = infrastructure::rekordbox::readTrackAnalysis(source, analyzePath);
    state.beats = analysis.beats;
    state.overview = analysis.waveform;
    state.detail = infrastructure::rekordbox::readDetailWaveform(source, analyzePath);
    for (const char *extension : AnlzExtensions) {
        const auto bytes = bytesOf(extension);
        if (!bytes) {
            continue;
        }
        state.bytes[extension] = *bytes;
        const AnlzFile file = AnlzFile::fromBytes(*bytes, extension);
        for (const auto &section : file.sections) {
            if (infrastructure::rekordbox::isCueListSection(section.fourcc)) {
                state.cueLists.push_back(section.rawBytes);
            }
        }
    }
    return state;
}

AnlzState anlzStateOnStick(const Stick &s, const std::string &analyzePath)
{
    infrastructure::rekordbox::FilesystemAnlzSource source(pathToUtf8(s.pioneer));
    return anlzStateFrom(source, analyzePath, [&](const std::string &extension) -> std::optional<std::string> {
        const fs::path path = anlzFile(s, analyzePath, extension);
        if (!fs::exists(path)) {
            return std::nullopt;
        }
        return readFile(path);
    });
}

// The analysis as the store gave it back, decoded without the stick.
class BackupAnlzSource : public infrastructure::rekordbox::AnlzByteSource
{
public:
    BackupAnlzSource(const local::BackedUpAnalysis &analysis, std::string analyzePath)
        : m_analysis(analysis), m_analyzePath(std::move(analyzePath))
    {
    }
    std::optional<std::string> read(const std::string &relativePath, bool *damaged = nullptr) override
    {
        for (const auto &[extension, bytes] : m_analysis.anlzFiles) {
            if (infrastructure::rekordbox::anlzSiblingRelativePath(m_analyzePath, "." + extension) == relativePath) {
                return bytes;
            }
        }
        return std::nullopt;
    }

private:
    local::BackedUpAnalysis m_analysis;
    std::string m_analyzePath;
};

AnlzState anlzStateOfBackup(const local::BackedUpAnalysis &analysis, const std::string &analyzePath)
{
    BackupAnlzSource source(analysis, analyzePath);
    return anlzStateFrom(source, analyzePath, [&](const std::string &extension) -> std::optional<std::string> {
        const auto it = analysis.anlzFiles.find(extension);
        if (it == analysis.anlzFiles.end()) {
            return std::nullopt;
        }
        return it->second;
    });
}

// Two rows of `library` with an analysis file each, a grid and an
// overview, and grids that differ.
struct TwoRows
{
    domain::Track track, other;
};

std::optional<TwoRows> twoAnalysedRows(const Stick &s, const std::vector<domain::Track> &rows)
{
    std::optional<domain::Track> first;
    std::vector<domain::Beat> firstBeats;
    for (const auto &row : rows) {
        if (row.analysisFile.empty() || row.title.empty() || !row.streamingSource.empty()) {
            continue;
        }
        const AnlzState state = anlzStateOnStick(s, row.analysisFile);
        if (state.beats.size() < 8 || state.overview.empty() || !state.bytes.count("EXT")
            || (detailedRequired && state.detail.columns.empty())) {
            continue;
        }
        if (!first) {
            first = row;
            firstBeats = state.beats;
        } else if (!sameBeats(state.beats, firstBeats) && row.analysisFile != first->analysisFile) {
            return TwoRows{*first, row};
        }
    }
    return std::nullopt;
}

// What Analyse again does to the stick's files: the grid and the
// waveforms of `from`'s files, the rest (the cue lists) left as they were.
void replaceAnlzAnalysis(const Stick &s, const std::string &analyzePath, const std::string &from)
{
    for (const char *extension : AnlzExtensions) {
        const fs::path target = anlzFile(s, analyzePath, extension);
        const fs::path source = anlzFile(s, from, extension);
        if (!fs::exists(target) || !fs::exists(source)) {
            continue;
        }
        const AnlzFile old = AnlzFile::readRaw(pathToUtf8(target));
        const AnlzFile built = AnlzFile::readRaw(pathToUtf8(source));
        infrastructure::rekordbox::mergeAnlzAnalysis(old, built, false).writeRaw(pathToUtf8(target));
    }
}

// ---- the review's cases (#149) -------------------------------------------

bool sqlExec(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        sqlite3_close(handle);
        return false;
    }
    char *message = nullptr;
    const bool ok = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &message) == SQLITE_OK;
    if (!ok) {
        std::cerr << sql << ": " << (message ? message : "") << std::endl;
    }
    sqlite3_free(message);
    sqlite3_close(handle);
    return ok;
}

std::string sqlText(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    std::string out;
    if (sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto *text = sqlite3_column_text(stmt, 0);
                out += (out.empty() ? "" : ",") + std::string(text ? reinterpret_cast<const char *>(text) : "<null>");
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(handle);
    return out;
}

void writeSet(const Stick &s, const std::string &analyzePath, const std::map<std::string, std::optional<std::string>> &set)
{
    for (const auto &[extension, bytes] : set) {
        const fs::path path = anlzFile(s, analyzePath, extension);
        if (bytes) {
            replaceFile(path, *bytes);
        } else {
            fs::remove(path);
        }
    }
}

std::map<std::string, std::optional<std::string>> setOf(const local::BackedUpAnalysis &analysis)
{
    std::map<std::string, std::optional<std::string>> set;
    for (const char *extension : AnlzExtensions) {
        const auto it = analysis.anlzFiles.find(extension);
        set[extension] = it == analysis.anlzFiles.end() ? std::nullopt : std::optional<std::string>(it->second);
    }
    return set;
}

void reviewAnlzCases(const Stick &s, const std::string &library, const TwoRows &pick, const StoredRow &,
                     const local::BackedUpAnalysis &kept)
{
    const std::string &path = pick.track.analysisFile;
    const std::string &otherPath = pick.other.analysisFile;
    const auto originalSet = setOnStick(s, path);
    const AnlzState keptState = anlzStateOfBackup(kept, path);
    std::string error;

    // 14. The DJ changed the cue lists after the backup: they stay.
    changeCueLists(s, path);
    replaceAnlzAnalysis(s, path, otherPath);
    const AnlzState changed = anlzStateOnStick(s, path);
    if (require(changed.cueLists != keptState.cueLists, library + ": the cue lists on the stick changed")) {
        const bool back = local::writeBackAnlzAnalysis(s.pioneer, path, kept, &error);
        const AnlzState restored = anlzStateOnStick(s, path);
        check(back && restored.cueLists == changed.cueLists,
              library + ": the cue lists changed since the backup stay as the DJ left them " + error);
        check(sameBeats(restored.beats, keptState.beats), library + ": with the kept grid under them");
    }
    writeSet(s, path, originalSet);

    // 4/G. The stick's PPTH stays: the record put back onto another
    // track's set keeps that set's audio path.
    {
        const auto otherSet = setOnStick(s, otherPath);
        const std::string otherPpth = sectionBytes(*otherSet.at("DAT"), Ppth);
        if (require(!otherPpth.empty() && otherPpth != sectionBytes(kept.anlzFiles.at("DAT"), Ppth),
                    library + ": the two tracks' PPTH differ")) {
            const bool back = local::writeBackAnlzAnalysis(s.pioneer, otherPath, kept, &error);
            if (require(back, library + ": put back onto the other set: " + error)) {
                const auto after = setOnStick(s, otherPath);
                for (const auto &[extension, bytes] : after) {
                    if (bytes) {
                        check(sectionBytes(*bytes, Ppth) == otherPpth,
                              library + ": the ." + extension + " keeps the stick's PPTH");
                    }
                }
                check(sameBeats(anlzStateOnStick(s, otherPath).beats, keptState.beats),
                      library + ": and has the kept grid");
            }
        }
        writeSet(s, otherPath, otherSet);
    }

    // 5/16. The stick has an .EXT the backup has not: refused, nothing
    // written.
    {
        local::BackedUpAnalysis datOnly = kept;
        datOnly.anlzFiles = {{"DAT", kept.anlzFiles.at("DAT")}};
        replaceAnlzAnalysis(s, path, otherPath);
        const auto before = setOnStick(s, path);
        const bool back = local::writeBackAnlzAnalysis(s.pioneer, path, datOnly, &error);
        check(!back && error.find(".EXT") != std::string::npos,
              library + ": a backup without the stick's .EXT is refused (" + error + ")");
        check(setOnStick(s, path) == before, library + ": and nothing is written");
        writeSet(s, path, originalSet);
    }

    // 5. A failure part way through the moves puts back what moved: the
    // .EXT cannot be moved aside (a folder where it would go).
    {
        replaceAnlzAnalysis(s, path, otherPath);
        const auto before = setOnStick(s, path);
        fs::path blocker = anlzFile(s, path, "EXT");
        blocker += ".seabass-old";
        fs::create_directories(blocker / "in-the-way");
        const bool back = local::writeBackAnlzAnalysis(s.pioneer, path, kept, &error);
        check(!back, library + ": a set that cannot be moved into place whole is refused");
        check(setOnStick(s, path) == before, library + ": and the files moved are put back (" + error + ")");
        fs::path staged = anlzFile(s, path, "DAT");
        staged += ".seabass-new";
        check(!fs::exists(staged), library + ": and nothing staged is left beside");
        fs::remove_all(blocker);
        // Staging fails (a folder where the .2EX's new file would go).
        fs::path stagedBlock = anlzFile(s, path, "2EX");
        stagedBlock += ".seabass-new";
        if (fs::exists(anlzFile(s, path, "2EX"))) {
            fs::create_directories(stagedBlock / "in-the-way");
            check(!local::writeBackAnlzAnalysis(s.pioneer, path, kept, &error) && setOnStick(s, path) == before,
                  library + ": a file that cannot be staged writes nothing (" + error + ")");
            fs::remove_all(stagedBlock);
        }
        writeSet(s, path, originalSet);
    }

    // Q6. Files gone, cue lists not asked for: planned without them.
    {
        for (const char *extension : AnlzExtensions) {
            fs::remove(anlzFile(s, path, extension));
        }
        const auto plan = local::planAnlzPutBack(s.pioneer, path, kept, false);
        bool cueLists = false;
        for (const auto &file : plan.files) {
            for (const auto &section : AnlzFile::fromBytes(file.bytes, "planned").sections) {
                cueLists = cueLists || infrastructure::rekordbox::isCueListSection(section.fourcc);
            }
        }
        check(plan.refusal.empty() && plan.files.size() == kept.anlzFiles.size() && !cueLists,
              library + ": a set put back where there is none comes without the kept cue lists");
        // Cues in the .DAT alone are left out as well, and said to be (#574);
        // not where the stick's own .DAT is there with its lists.
        if (kept.anlzFiles.count("EXT")) {
            auto inTheDat = kept;
            auto ext = AnlzFile::fromBytes(kept.anlzFiles.at("EXT"), "the kept .EXT");
            std::erase_if(ext.sections, [](const auto &section) {
                return infrastructure::rekordbox::isCueListSection(section.fourcc);
            });
            inTheDat.anlzFiles["EXT"] = ext.toBytes();
            inTheDat.anlzFiles["DAT"] = infrastructure::rekordbox::withLegacyCues(kept.anlzFiles.at("DAT"), {});
            check(!local::planAnlzPutBack(s.pioneer, path, inTheDat, false).extWithoutItsCues,
                  library + ": a backup without a cue leaves none out");
            domain::CuePoint cue;
            cue.kind = domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 1;
            cue.positionMs = 4000.0;
            inTheDat.anlzFiles["DAT"] = infrastructure::rekordbox::withLegacyCues(kept.anlzFiles.at("DAT"), {cue});
            check(local::planAnlzPutBack(s.pioneer, path, inTheDat, false).extWithoutItsCues,
                  library + ": cues in the backup's .DAT alone are said to stay out");
            replaceFile(anlzFile(s, path, "DAT"), *originalSet.at("DAT"));
            check(!local::planAnlzPutBack(s.pioneer, path, inTheDat, false).extWithoutItsCues,
                  library + ": not where the stick's .DAT keeps its own");
        }
        writeSet(s, path, originalSet);
    }

    // Two grids told apart by the .EXT's own: a beat moved in the middle
    // shows in PQT2's sum alone. A PQT2 of no beats says nothing.
    if (kept.anlzFiles.count("EXT")) {
        const auto changed = [](const std::string &bytes, std::uint32_t fourcc, const auto &change) {
            auto file = AnlzFile::fromBytes(bytes, "a kept file");
            bool found = false;
            for (auto &section : file.sections) {
                if (section.fourcc == fourcc) {
                    change(section.rawBytes);
                    found = true;
                }
            }
            return found ? file.toBytes() : std::string();
        };
        const std::string &dat = kept.anlzFiles.at("DAT");
        const std::string &ext = kept.anlzFiles.at("EXT");
        const std::string moved = changed(dat, 0x5051545a, [](auto &raw) { raw[24 + 8 + 7] ^= 1; });
        const std::string empty = changed(ext, 0x50515432, [](auto &raw) { std::fill(raw.begin() + 24, raw.begin() + 48, 0); });
        if (!empty.empty()) {
            check(!local::leavesTwoGrids(dat, ext, std::nullopt), library + ": a set's own .EXT is of its grid");
            check(local::leavesTwoGrids(moved, ext, std::nullopt), library + ": a beat moved in the middle is another grid");
            check(!local::leavesTwoGrids(dat, empty, dat) && local::leavesTwoGrids(dat, empty, moved),
                  library + ": a PQT2 of no beats is none, and the .DAT tells");
        }
    }

    // 9 (second review). A record that left the .EXT out on purpose (it
    // could not be read): put back under the stick's .EXT of the same grid,
    // that stays as it is; under one of another grid, refused.
    {
        local::BackedUpAnalysis withoutExt = kept;
        withoutExt.anlzFiles.erase("EXT");
        withoutExt.partsNotKept = {"EXT"};
        replaceAnlzAnalysis(s, path, otherPath);
        const auto refused = setOnStick(s, path);
        check(local::planAnlzPutBack(s.pioneer, path, withoutExt, true).refusal == local::TwoGridsRefusal
                  && !local::writeBackAnlzAnalysis(s.pioneer, path, withoutExt, &error) && setOnStick(s, path) == refused,
              library + ": two grids in one set are refused, nothing written");
        replaceFile(anlzFile(s, path, "EXT"), *originalSet.at("EXT"));
        const auto before = setOnStick(s, path);
        const auto plan = local::planAnlzPutBack(s.pioneer, path, withoutExt, true);
        check(plan.refusal.empty() && plan.keptAsTheyAre == std::vector<std::string>{"EXT"},
              library + ": an .EXT the record left out on purpose is planned to stay (" + plan.refusal + ")");
        const bool back = local::writeBackAnlzAnalysis(s.pioneer, path, withoutExt, &error);
        const auto after = setOnStick(s, path);
        check(back && after.at("EXT") == before.at("EXT"), library + ": and stays as the stick has it " + error);
        check(sameBeats(anlzStateOnStick(s, path).beats, keptState.beats), library + ": the kept grid under it");
        writeSet(s, path, originalSet);
    }

    // 7 (second review). Leftovers of an earlier restore beside the set are
    // taken away first; a set an earlier restore left cut short (a file
    // moved aside and its place empty) is refused, nothing written.
    {
        replaceAnlzAnalysis(s, path, otherPath);
        fs::path strayNew = anlzFile(s, path, "DAT");
        strayNew += ".seabass-new";
        fs::path strayOld = anlzFile(s, path, "EXT");
        strayOld += ".seabass-old";
        replaceFile(strayNew, "half a file");
        replaceFile(strayOld, "an old file");
        const bool back = local::writeBackAnlzAnalysis(s.pioneer, path, kept, &error);
        check(back && !fs::exists(strayNew) && !fs::exists(strayOld)
                  && sameBeats(anlzStateOnStick(s, path).beats, keptState.beats),
              library + ": leftovers of an earlier restore are taken away, and the set put back " + error);
        replaceAnlzAnalysis(s, path, otherPath);
        const fs::path dat = anlzFile(s, path, "DAT");
        fs::path aside = dat;
        aside += ".seabass-old";
        fs::rename(dat, aside);
        const auto before = setOnStick(s, path);
        const bool cutShort = local::writeBackAnlzAnalysis(s.pioneer, path, kept, &error);
        check(!cutShort && error.find("Undo Last Save") != std::string::npos && setOnStick(s, path) == before
                  && fs::exists(aside),
              library + ": a set an earlier restore left cut short is refused, nothing written (" + error + ")");
        fs::rename(aside, dat);
        writeSet(s, path, originalSet);
    }

    // R3 (third review). A file that changed since the restore read it is
    // refused before anything moves.
    {
        replaceAnlzAnalysis(s, path, otherPath);
        const auto plan = local::planAnlzPutBack(s.pioneer, path, kept, true);
        require(plan.refusal.empty() && !plan.files.empty(), library + ": planned");
        // The DJ's player writes the .DAT between the plan and the write.
        const fs::path dat = anlzFile(s, path, "DAT");
        std::string meanwhile = readFile(dat);
        meanwhile[meanwhile.size() - 1] = static_cast<char>(meanwhile[meanwhile.size() - 1] ^ 0x01);
        replaceFile(dat, meanwhile);
        const auto before = setOnStick(s, path);
        const bool wrote = local::writeAnlzFilesAllOrNothing(plan.files, &error);
        check(!wrote && error.find("changed since") != std::string::npos && setOnStick(s, path) == before,
              library + ": a file changed since the restore read it is refused, nothing written (" + error + ")");
        writeSet(s, path, originalSet);
    }

    // R2 (third review). A file that does not read back as written once in
    // place: the write fails and every file moved is put back.
    {
        replaceAnlzAnalysis(s, path, otherPath);
        const auto before = setOnStick(s, path);
        bool failing = false;
        bool flushed = false;
        local::setAnlzMovedIntoPlaceHookForTests([&](const fs::path &moved) {
            if (moved.extension() == ".EXT") {
                std::ofstream(moved, std::ios::binary | std::ios::app) << "written over";
                failing = true;
            }
        });
        infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
            fs::path aside = anlzFile(s, path, "DAT");
            aside += ".seabass-old";
            flushed = flushed || (failing && pathFromUtf8(folder) == aside.parent_path() && !fs::exists(aside));
            return std::error_code();
        });
        const bool back = local::writeBackAnlzAnalysis(s.pioneer, path, kept, &error);
        local::setAnlzMovedIntoPlaceHookForTests({});
        infrastructure::setDirectorySyncFailureForTests({});
        check(!back && error.find("does not read back") != std::string::npos,
              library + ": a file that does not read back as written fails the write (" + error + ")");
        check(setOnStick(s, path) == before, library + ": and the files moved are put back");
        check(flushed, library + ": and flushed under their old names (#542)");
        writeSet(s, path, originalSet);
    }

    // The new files are flushed under their names while the old ones are
    // still there, and their removal after it (#542).
    {
        replaceAnlzAnalysis(s, path, otherPath);
        fs::path old = anlzFile(s, path, "DAT");
        old += ".seabass-old";
        std::string flushes;
        infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
            fs::path staged = anlzFile(s, path, "DAT");
            staged += ".seabass-new";
            if (pathFromUtf8(folder) == old.parent_path() && fs::exists(anlzFile(s, path, "DAT")) && !fs::exists(staged)) {
                flushes += fs::exists(old) ? "both " : "new ";
            }
            return std::error_code();
        });
        const bool back = local::writeBackAnlzAnalysis(s.pioneer, path, kept, &error);
        infrastructure::setDirectorySyncFailureForTests({});
        check(back && flushes == "both new ",
              library + ": the new files are flushed before the old ones go, and again after (" + flushes + error + ")");
        writeSet(s, path, originalSet);
    }

    // 11. A path that is not a .DAT names no set.
    {
        bool threw = false;
        try {
            (void)local::anlzSetFile(s.pioneer, "/PIONEER/USBANLZ/P000/00000000/ANLZ0000.EXT", "EXT");
        } catch (const std::exception &) {
            threw = true;
        }
        check(threw, library + ": an .EXT path names no set (never the .DAT for its .EXT)");
    }
}

void storeCases(const Stick &s, const domain::Track &track, const local::BackedUpAnalysis &kept)
{
    const std::string name = "store";
    // 7/6. A damaged part is reported, and written again.
    {
        const StoredRow row = storeTrack(s, track, "damaged");
        local::MetadataStore store(row.databasePath);
        store.storeAnalysis(row.id, kept);
        const std::string sha = infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(kept.anlzFiles.at("DAT")));
        const fs::path part = store.analysisDir() / sha.substr(0, 2) / (sha + ".z");
        if (require(fs::exists(part), "store: the .DAT's part is where its name says")) {
            std::ofstream(part, std::ios::binary | std::ios::trunc) << "12\nnot zlib at all";
            const auto lookup = store.analysisFor(row.id, kept.library);
            check(lookup.status == local::MetadataStore::AnalysisLookup::Status::Damaged && !lookup.error.empty(),
                  "store: a damaged part makes the record Damaged, saying why: " + lookup.error);
            const auto history = store.analysisHistory(row.id, kept.library);
            check(history.size() == 1 && history[0].status == local::MetadataStore::AnalysisLookup::Status::Damaged,
                  "store: and the history says so too");
            const auto again = store.storeAnalysis(row.id, kept);
            check(again.filesRepaired == 1, "store: keeping it again writes the damaged part again");
            const auto repaired = store.analysisFor(row.id, kept.library);
            check(repaired.status == found() && repaired.analysis == kept, "store: and the record reads whole again");
            fs::remove(part);
            check(store.analysisFor(row.id, kept.library).status
                      == local::MetadataStore::AnalysisLookup::Status::Damaged,
                  "store: a missing part is Damaged too");
        }
    }
    // 13. The audio size: taken when first known, a record of its own when
    // it differs.
    {
        const StoredRow row = storeTrack(s, track, "audio-size");
        local::MetadataStore store(row.databasePath);
        local::BackedUpAnalysis unknown = kept;
        unknown.audioBytes = 0;
        check(store.storeAnalysis(row.id, unknown).added, "store: kept with the audio size not known");
        local::BackedUpAnalysis known = kept;
        known.audioBytes = 1234;
        check(!store.storeAnalysis(row.id, known).added, "store: the size known later is no record of its own");
        check(store.analysisFor(row.id, kept.library).analysis.audioBytes == 1234, "store: the record takes it");
        local::BackedUpAnalysis another = kept;
        another.audioBytes = 5678;
        check(store.storeAnalysis(row.id, another).added && store.analysisHistory(row.id, kept.library).size() == 2,
              "store: another size is another record");
        // A restore takes only the size on the stick: the newest of that
        // size comes first, and without one the newest.
        const auto sizeFor = [&](std::uint64_t onStick) {
            return store.analysisFor(row.id, kept.library, kept.stickFile, onStick, {}).analysis.audioBytes;
        };
        check(sizeFor(1234) == 1234 && sizeFor(5678) == 5678, "store: the record of the stick's audio size comes first");
        check(sizeFor(99) == 5678 && sizeFor(0) == 5678, "store: with none of that size, the newest");
        const auto found1234 = store.analysisRecordFor(row.id, kept.library, kept.stickFile, 1234, {});
        check(found1234.id != 0 && store.analysisRecord(found1234.id).analysis.anlzFiles == kept.anlzFiles
                  && store.analysisRecord(found1234.id).analysis.library == kept.library,
              "store: a record read by its id");
        check(store.analysisRecord(987654).status == local::MetadataStore::AnalysisLookup::Status::None,
              "store: a record not there is None");
        check(!found1234.contentSha.empty()
                  && store.analysisRecord(found1234.id, found1234.contentSha).status == found()
                  && store.analysisRecord(found1234.id, "another").status
                         == local::MetadataStore::AnalysisLookup::Status::None,
              "store: an id given out again is not the record it was");
        local::BackedUpAnalysis tempo = known;
        tempo.rowTempo = 12345;
        check(store.storeAnalysis(row.id, tempo).added, "store: another row tempo is another record");
    }
    // 8. Parts no record names are swept; a record that fails leaves none.
    {
        const StoredRow row = storeTrack(s, track, "sweep");
        local::MetadataStore store(row.databasePath);
        store.storeAnalysis(row.id, kept);
        const fs::path dir = store.analysisDir();
        const int named = filesUnder(dir);
        const auto old = fs::file_time_type::clock::now() - std::chrono::hours(2);
        const std::string strayOld(64, 'a');
        const std::string strayNew(64, 'b');
        fs::create_directories(dir / "aa");
        fs::create_directories(dir / "bb");
        std::ofstream(dir / "aa" / (strayOld + ".z")) << "x";
        std::ofstream(dir / "aa" / (strayOld + ".z.tmp-1-2")) << "x";
        std::ofstream(dir / "bb" / (strayNew + ".z")) << "x";
        fs::last_write_time(dir / "aa" / (strayOld + ".z"), old);
        fs::last_write_time(dir / "aa" / (strayOld + ".z.tmp-1-2"), old);
        check(store.sweepAnalysisParts() == 2, "store: the old part no record names and the leftover are swept");
        check(fs::exists(dir / "bb" / (strayNew + ".z")), "store: a new one is left for a run that may be writing it");
        check(store.sweepAnalysisParts(std::chrono::seconds(0)) == 1, "store: and swept once old enough");
        check(filesUnder(dir) == named && store.analysisFor(row.id, kept.library).status == found(),
              "store: every part a record names stays");
        local::BackedUpAnalysis fresh = kept;
        fresh.anlzFiles["DAT"] += "a part no store has";
        bool threw = false;
        local::MetadataStore::AnalysisIntake intake;
        try {
            // 8 (second review): a row taken out since the run read it.
            local::MetadataStore::AnalysisRun run(store);
            run.add(row.id + 1000, fresh);
            run.add(row.id, kept);
            intake = run.commit();
        } catch (const std::exception &) {
            threw = true;
        }
        check(!threw && intake.recordsLeftOut == 1 && intake.leftOut.size() == 1
                  && intake.leftOut[0].find(std::to_string(row.id + 1000)) != std::string::npos,
              "store: a record whose row is gone is left out and named, the run is not thrown away");
        check(filesUnder(dir) == named, "store: and leaves no part behind");
    }
    // 6 (second review). Two store handles: a sweep never takes a part a
    // run has found and will name; a run whose part a sweep took leaves its
    // record out; a run that fails leaves a part another run has found.
    {
        const StoredRow row = storeTrack(s, track, "two-handles");
        local::MetadataStore first(row.databasePath);
        local::MetadataStore second(row.databasePath);
        // A part on disk that no record names, old.
        local::BackedUpAnalysis orphan = kept;
        orphan.anlzFiles = {{"DAT", kept.anlzFiles.at("DAT") + "an orphan"}};
        {
            local::MetadataStore::AnalysisRun run(first);
            run.add(row.id, orphan);
            run.commit();
        }
        check(sqlExec(row.databasePath, "DELETE FROM analysis_parts; DELETE FROM analyses"),
              "store: the record taken away, its part left");
        const std::string sha =
            infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(orphan.anlzFiles.at("DAT")));
        const fs::path part = first.analysisDir() / sha.substr(0, 2) / (sha + ".z");
        const auto makeOld = [&]() { fs::last_write_time(part, fs::file_time_type::clock::now() - std::chrono::hours(2)); };
        if (require(fs::exists(part), "store: the orphan part is on disk")) {
            makeOld();
            {
                local::MetadataStore::AnalysisRun run(first);
                run.add(row.id, orphan);  // finds it there, and touches it
                check(second.sweepAnalysisParts() == 0 && fs::exists(part),
                      "store: a sweep in another handle leaves a part a run found and will name");
                const auto intake = run.commit();
                check(intake.recordsAdded == 1 && first.analysisFor(row.id, kept.library).status == found(),
                      "store: and the run's record reads whole");
            }
            check(sqlExec(row.databasePath, "DELETE FROM analysis_parts; DELETE FROM analyses"),
                  "store: the record taken away again");
            makeOld();
            {
                local::MetadataStore::AnalysisRun run(first);
                run.add(row.id, orphan);
                check(second.sweepAnalysisParts(std::chrono::seconds(0)) == 1 && !fs::exists(part),
                      "store: a sweep with no age to wait for takes it");
                const auto intake = run.commit();
                check(intake.recordsAdded == 0 && intake.recordsLeftOut == 1
                          && first.analysisFor(row.id, kept.library).status
                                 == local::MetadataStore::AnalysisLookup::Status::None,
                      "store: the run whose part a sweep took leaves its record out, never a damaged one");
            }
            // A run that wrote a part and fails leaves it where another run
            // has found it since.
            {
                auto writer = std::make_unique<local::MetadataStore::AnalysisRun>(first);
                writer->add(row.id, orphan);  // writes it
                check(fs::exists(part), "store: the part written again");
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                local::MetadataStore::AnalysisRun reader(second);
                reader.add(row.id, orphan);  // finds it, touches it
                writer.reset();              // never committed
                check(fs::exists(part), "store: a run that never commits leaves a part another run found");
                const auto intake = reader.commit();
                check(intake.recordsAdded == 1 && second.analysisFor(row.id, kept.library).status == found(),
                      "store: and that run's record reads whole");
            }
        }
    }
    // B4 (third review). A sweep that listed a part as unnamed, and then
    // waits for the write lock while another handle names it, checks
    // again under the lock and keeps it.
    {
        const StoredRow row = storeTrack(s, track, "sweep-recheck");
        local::MetadataStore store(row.databasePath);
        local::BackedUpAnalysis orphan = kept;
        orphan.anlzFiles = {{"DAT", kept.anlzFiles.at("DAT") + "named meanwhile"}};
        store.storeAnalysis(row.id, orphan);
        check(sqlExec(row.databasePath, "DELETE FROM analysis_parts; DELETE FROM analyses"),
              "store: the record taken away, its part left");
        const std::string sha =
            infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(orphan.anlzFiles.at("DAT")));
        const fs::path part = store.analysisDir() / sha.substr(0, 2) / (sha + ".z");
        if (require(fs::exists(part), "store: the unnamed part is on disk")) {
            fs::last_write_time(part, fs::file_time_type::clock::now() - std::chrono::hours(2));
            const auto size = fs::file_size(part);
            std::atomic<bool> holding{false};
            std::atomic<bool> ok{true};
            // Another process naming the part: inside its own write
            // transaction, committed only after the sweep has listed it.
            std::thread other([&]() {
                sqlite3 *db = nullptr;
                if (sqlite3_open_v2(pathToUtf8(row.databasePath).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
                    ok = false;
                    holding = true;
                    sqlite3_close(db);
                    return;
                }
                sqlite3_busy_timeout(db, 5000);
                const std::string insert =
                    "BEGIN IMMEDIATE; INSERT INTO analyses (track_id, library, content_sha, first_seen, last_seen, "
                    "seen_order) VALUES (" + std::to_string(row.id) + ", 'rekordbox', 'x', 'now', 'now', 1); "
                    "INSERT INTO analysis_parts (analysis_id, name, sha, file_bytes) VALUES (last_insert_rowid(), "
                    "'DAT', '" + sha + "', " + std::to_string(size) + ");";
                ok = sqlite3_exec(db, insert.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
                holding = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                ok = ok && sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
                sqlite3_close(db);
            });
            while (!holding) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            const int swept = store.sweepAnalysisParts();
            other.join();
            check(ok, "store: the other handle named the part");
            check(swept == 0 && fs::exists(part),
                  "store: a part named while the sweep waited for the lock is kept (" + std::to_string(swept)
                      + " swept)");
        }
    }

    // 1. A store as an older Seabass writes it (schema 4, no analyses
    // tables) gains the tables, its rows intact, its version kept.
    {
        const StoredRow row = storeTrack(s, track, "v4");
        check(sqlExec(row.databasePath, "DROP TABLE analysis_parts; DROP TABLE analyses;"),
              "store: the analyses tables taken away, as a store 1.0.x wrote");
        check(sqlText(row.databasePath, "SELECT version FROM schema_version") == "4", "store: the store is at 4");
        {
            local::MetadataStore store(row.databasePath);
            check(store.readAll().size() == 1, "store: its row is still there when opened");
            check(store.storeAnalysis(row.id, kept).added, "store: and an analysis can be kept for it");
        }
        check(sqlText(row.databasePath, "SELECT version FROM schema_version") == "4", "store: still at 4");
        check(sqlText(row.databasePath,
                      "SELECT name FROM sqlite_master WHERE type = 'table' AND name LIKE 'analys%' ORDER BY name")
                  == "analyses,analysis_parts",
              "store: with the tables added");
        int beside = 0;
        for (const auto &entry : fs::directory_iterator(row.databasePath.parent_path())) {
            const std::string file = pathToUtf8(entry.path().filename());
            beside += file.find("before-schema") != std::string::npos || file.find("superseded") != std::string::npos;
        }
        check(beside == 0, "store: nothing moved aside");
    }
    (void)name;
}

// ---- the history, the mark, the tables' version 2 -------------------------

// `kept` with the last byte of its grid (the last beat's time) raised by
// `n`: another analysis.
local::BackedUpAnalysis otherGrid(const local::BackedUpAnalysis &kept, int n)
{
    local::BackedUpAnalysis other = kept;
    AnlzFile dat = AnlzFile::fromBytes(kept.anlzFiles.at("DAT"), "the .DAT");
    for (auto &section : dat.sections) {
        if (section.fourcc == 0x5051545A) {  // "PQTZ"
            section.rawBytes.back() = static_cast<char>(section.rawBytes.back() + n);
        }
    }
    other.anlzFiles["DAT"] = dat.toBytes();
    return other;
}

// `kept` with `n` in a cue list of its .DAT: the DJ's edit, the same analysis.
local::BackedUpAnalysis otherCues(const local::BackedUpAnalysis &kept, int n)
{
    local::BackedUpAnalysis other = kept;
    AnlzFile dat = AnlzFile::fromBytes(kept.anlzFiles.at("DAT"), "the .DAT");
    for (auto &section : dat.sections) {
        if (infrastructure::rekordbox::isCueListSection(section.fourcc)) {
            section.rawBytes.back() = static_cast<char>(section.rawBytes.back() + n);
            break;
        }
    }
    other.anlzFiles["DAT"] = dat.toBytes();
    return other;
}

void historyCases(const Stick &s, const domain::Track &track, const local::BackedUpAnalysis &first)
{
    using List = std::vector<local::BackedUpAnalysis>;
    const auto history = [&](local::MetadataStore &store, const StoredRow &row) {
        List list;
        for (const auto &one : store.analysisHistory(row.id, first.library)) {
            check(one.status == found(), "history: every record kept reads back: " + one.error);
            list.push_back(one.analysis);
        }
        return list;
    };
    const auto b = otherGrid(first, 1), c = otherGrid(first, 2), d = otherGrid(first, 3);
    if (!require(!(b == first) && !(otherCues(first, 1) == first), "history: the variants differ")) {
        return;
    }
    {
        const StoredRow row = storeTrack(s, track, "history");
        local::MetadataStore store(row.databasePath);
        for (const auto &one : List{first, b, c}) {
            store.storeAnalysis(row.id, one);
        }
        check(history(store, row) == List{c, b, first}, "history: the first and two more are all kept");
        store.storeAnalysis(row.id, d);
        check(history(store, row) == List{d, c, first},
              "history: a fourth pushes out the oldest but the first (" + std::to_string(history(store, row).size())
                  + " kept)");
        store.storeAnalysis(row.id, c);
        check(history(store, row) == List{c, d, first}, "history: one that returns is the newest, not stored twice");
        check(!store.storeAnalysis(row.id, first).added && history(store, row) == List{first, c, d},
              "history: the first that returns too, and the two others stay");
        store.storeAnalysis(row.id, b);
        check(history(store, row) == List{b, first, c}, "history: and it stays the first");
        // The parts of the ones pushed out go with the sweep.
        const int before = filesUnder(store.analysisDir());
        const int swept = store.sweepAnalysisParts(std::chrono::seconds(0));
        check(swept == 1 && filesUnder(store.analysisDir()) == before - 1,
              "history: the part only the dropped record named is swept (" + std::to_string(swept) + ")");
        check(history(store, row).size() == 3, "history: the rest still reads back");
    }
    // Cue edits, a row tempo set by hand: the same analysis, its newest
    // state kept, nothing else pushed out.
    {
        const StoredRow row = storeTrack(s, track, "history-cues");
        local::MetadataStore store(row.databasePath);
        for (const auto &one : List{first, b, c}) {
            store.storeAnalysis(row.id, one);
        }
        auto last = c;
        for (int n = 1; n <= 4; ++n) {
            last = otherCues(c, n);
            last.rowTempo = 12000 + n;
            store.storeAnalysis(row.id, last);
        }
        check(history(store, row) == List{last, b, first},
              "history: four cue edits push no other analysis out (" + std::to_string(history(store, row).size())
                  + " kept)");
        const auto firstEdited = otherCues(first, 5);
        store.storeAnalysis(row.id, otherCues(first, 4));
        store.storeAnalysis(row.id, firstEdited);
        check(history(store, row) == List{firstEdited, last, b, first},
              "history: the first analysis with newer cues is kept beside the first record");
    }
    // Another audio size: a restore takes only its own, so each is kept.
    {
        const StoredRow row = storeTrack(s, track, "history-size");
        local::MetadataStore store(row.databasePath);
        List sizes;
        for (int n = 1; n <= 3; ++n) {
            sizes.push_back(first);
            sizes.back().audioBytes = 1000 + n;
            store.storeAnalysis(row.id, sizes.back());
        }
        check(history(store, row) == List{sizes[2], sizes[1], sizes[0]}, "history: one record per audio size");
    }
    // Each stick file, and each library, has a history of its own.
    {
        const StoredRow row = storeTrack(s, track, "history-files");
        local::MetadataStore store(row.databasePath);
        for (const char *file : {"contents/a.mp3", "contents/b.mp3"}) {
            for (auto one : List{first, b, c}) {
                one.stickFile = file;
                store.storeAnalysis(row.id, one);
            }
        }
        check(history(store, row).size() == 6, "history: two copies of a song keep three each");
    }
    // Tables of version 1 (as origin/master's 11803522 makes them) keep
    // their records, and a history longer than it may be is cut on the
    // next backup of that file, cue edits told apart there too.
    {
        const StoredRow row = storeTrack(s, track, "tables-1");
        fs::path dir;
        {
            local::MetadataStore store(row.databasePath);
            dir = store.analysisDir();
            store.storeAnalysis(row.id, first);
            store.storeAnalysis(row.id, b);
        }
        sqlExec(row.databasePath, "UPDATE beat_grid_tables_version SET version = 1;");
        // The tables as origin/master's 11803522 makes them.
        check(sqlExec(row.databasePath,
                      "CREATE TABLE analyses_1 (id INTEGER PRIMARY KEY, track_id INTEGER NOT NULL REFERENCES tracks(id) "
                      "ON DELETE CASCADE, library TEXT NOT NULL, content_sha TEXT NOT NULL, audio_bytes INTEGER NOT NULL "
                      "DEFAULT 0, row_tempo INTEGER, engine_rekordbox_timeline INTEGER NOT NULL DEFAULT 0, source_stamp "
                      "TEXT NOT NULL DEFAULT '', parts_not_kept TEXT NOT NULL DEFAULT '', stick_file TEXT NOT NULL "
                      "DEFAULT '', first_seen TEXT NOT NULL, last_seen TEXT NOT NULL, seen_order INTEGER NOT NULL, "
                      "UNIQUE (track_id, library, stick_file, content_sha, audio_bytes));"
                      "INSERT INTO analyses_1 SELECT id, track_id, library, content_sha, audio_bytes, row_tempo, "
                      "engine_rekordbox_timeline, source_stamp, parts_not_kept, stick_file, first_seen, last_seen, "
                      "seen_order FROM analyses; DROP TABLE analyses; ALTER TABLE analyses_1 RENAME TO analyses;"
                      "CREATE INDEX analyses_by_track ON analyses(track_id, library, seen_order);"),
              "tables 1: as they were");
        local::MetadataStore store(row.databasePath);
        check(sqlText(row.databasePath, "SELECT version FROM beat_grid_tables_version") == "2", "tables 1: now at 2");
        check(history(store, row) == List{b, first}, "tables 1: the records are still there");
        store.storeAnalysis(row.id, otherCues(b, 1));
        store.storeAnalysis(row.id, otherCues(b, 2));
        store.storeAnalysis(row.id, c);
        check(history(store, row) == List{c, otherCues(b, 2), first},
              "tables 1: a record from before is told by its analysis too ("
                  + std::to_string(history(store, row).size()) + " kept)");
        check(sqlText(row.databasePath, "SELECT COUNT(*) FROM analyses WHERE analysis_sha = ''") == "0",
              "tables 1: what was worked out for it is stored");
    }
    // A record of version 1 whose analysis was worked out once, damaged
    // later: still the same analysis, so nothing is pushed out for it.
    {
        const StoredRow row = storeTrack(s, track, "tables-1-damaged");
        local::MetadataStore store(row.databasePath);
        const auto edited = otherCues(first, 1);
        for (const auto &one : List{first, b, edited}) {
            store.storeAnalysis(row.id, one);
        }
        check(sqlExec(row.databasePath, "UPDATE analyses SET analysis_sha = '', seabass_grid = NULL;"),
              "tables 1, damaged: as version 1 kept them");
        store.storeAnalysis(row.id, c);
        const std::string sha = sqlText(row.databasePath,
                                        "SELECT sha FROM analysis_parts WHERE name = 'DAT' AND analysis_id = (SELECT id "
                                        "FROM analyses ORDER BY id LIMIT 1 OFFSET 2)");
        check(fs::remove(store.analysisDir() / sha.substr(0, 2) / (sha + ".z")), "tables 1, damaged: a part gone");
        store.storeAnalysis(row.id, otherCues(c, 1));
        check(sqlText(row.databasePath, "SELECT COUNT(*) FROM analyses") == "4"
                  && store.analysisHistory(row.id, first.library)[2].analysis == b,
              "tables 1, damaged: no other analysis pushed out ("
                  + sqlText(row.databasePath, "SELECT COUNT(*) FROM analyses") + " kept)");
    }
    // The same analysis with a file less (the detailed waveforms switched
    // off, an .EXT that cannot be read) is no analysis of its own: it
    // pushes none out, and the fuller record stays beside it.
    {
        const StoredRow row = storeTrack(s, track, "history-poorer");
        local::MetadataStore store(row.databasePath);
        for (const auto &one : List{first, b, c}) {
            store.storeAnalysis(row.id, one);
        }
        const auto without = [](local::BackedUpAnalysis one, bool onPurpose) {
            one.anlzFiles.erase("EXT");
            if (onPurpose) {
                one.anlzFiles.erase("2EX");
                one.partsNotKept = {"EXT", "2EX"};
            }
            return one;
        };
        check(c.anlzFiles.count("EXT") && c.anlzFiles.count("2EX"), "history: the set has its detailed waveforms");
        for (const bool onPurpose : {false, true}) {
            const auto poorer = without(c, onPurpose);
            store.storeAnalysis(row.id, poorer);
            check(history(store, row) == List{poorer, c, b, first},
                  "history: a poorer copy pushes no other grid out, the fuller one stays ("
                      + std::to_string(history(store, row).size()) + " kept)");
        }
        // A restore takes what a record lacks from a fuller one, of the
        // same analysis, audio size and stick only.
        {
            const auto completed = [&](const std::string &name, const local::BackedUpAnalysis &fuller) {
                const StoredRow stored = storeTrack(s, track, name);
                local::MetadataStore other(stored.databasePath);
                auto poor = without(otherCues(c, 1), true);
                poor.audioBytes = 1000;
                poor.stick = "A";
                other.storeAnalysis(stored.id, fuller);
                other.storeAnalysis(stored.id, poor);
                const auto record = other.analysisRecordFor(stored.id, poor.library, poor.stickFile, 1000, {});
                return record.completed && other.analysisRecord(record.id).analysis.anlzFiles.count("EXT") != 0;
            };
            auto fuller = c;
            fuller.audioBytes = 1000;
            fuller.stick = "A";
            check(completed("fuller-same", fuller), "fuller: the same analysis completes it");
            auto size = fuller;
            size.audioBytes = 1001;
            check(!completed("fuller-size", size), "fuller: not one of another audio size");
            auto stick = fuller;
            stick.stick = "B";
            check(!completed("fuller-stick", stick), "fuller: not another stick's");
            auto analysis = b;
            analysis.audioBytes = 1000;
            analysis.stick = "A";
            check(analysis.anlzFiles.count("EXT") && !completed("fuller-analysis", analysis),
                  "fuller: not another analysis");
        }
        const auto poorerEdited = without(otherCues(c, 1), true);
        store.storeAnalysis(row.id, poorerEdited);
        check(history(store, row) == List{poorerEdited, c, b, first}, "history: one poorer copy, the newest");
        const auto fullAgain = otherCues(c, 2);
        store.storeAnalysis(row.id, fullAgain);
        check(history(store, row) == List{fullAgain, b, first}, "history: the whole set again takes both their places");
    }
    // Each stick has a history of its own: B's grids for the same file
    // push none of A's out, and each stick's is found from any other.
    {
        const auto on = [](local::BackedUpAnalysis one, const std::string &stick) {
            one.stick = stick;
            one.stickLabel = "label " + stick;
            one.audioBytes = 1000;
            return one;
        };
        const StoredRow row = storeTrack(s, track, "history-sticks");
        local::MetadataStore store(row.databasePath);
        auto unlabelled = first;
        unlabelled.audioBytes = 1000;
        for (const auto &one : List{unlabelled, on(first, "A"), on(b, "A")}) {
            store.storeAnalysis(row.id, one);
        }
        const int parts = filesUnder(store.analysisDir());
        store.storeAnalysis(row.id, on(b, "B"));
        check(filesUnder(store.analysisDir()) == parts, "sticks: the same analysis of another stick takes no space");
        for (const auto &one : List{on(c, "B"), on(d, "B"), on(otherGrid(first, 4), "B")}) {
            store.storeAnalysis(row.id, one);
        }
        using From = local::MetadataStore::AnalysisFrom;
        const auto from = [&](const From &whose) {
            return store.analysisFor(row.id, first.library, first.stickFile, 1000, {}, whose).analysis;
        };
        check(from({"A", {}}) == on(b, "A"), "sticks: A's grid is still there, and A gets its own");
        check(history(store, row).size() == 6,
              "sticks: each history is its own (" + std::to_string(history(store, row).size()) + " kept)");
        check(from({"C", {}}) == on(otherGrid(first, 4), "B"), "sticks: a new stick gets the newest of any");
        check(from({"C", "A"}) == on(b, "A") && from({"B", "A"}) == on(b, "A"),
              "sticks: and a lost stick's when asked for it");
        check(from({"C", ""}) == unlabelled, "sticks: one kept before sticks were told apart is still there");
        store.storeAnalysis(row.id, on(first, "C"));
        check(from({"C", {}}) == on(first, "C") && from({"C", "A"}) == on(b, "A"),
              "sticks: the same once the new stick is backed up itself");
        auto otherSize = on(first, "D");
        otherSize.audioBytes = 1001;
        store.storeAnalysis(row.id, otherSize);
        check(from({"D", {}}) == on(first, "C"), "sticks: its own for another audio size does not stand in the way");
        const auto sticks = store.analysisSticks();
        check(sticks.size() == 5 && sticks.front().key == "D" && sticks.front().label == "label D"
                  && sticks.back().key.empty() && !sticks.back().lastSeen.empty(),
              "sticks: all of them listed, the last backed up first (" + std::to_string(sticks.size()) + ")");
        check(local::MetadataStore::stickKeyOf("uuid", "/media/X") == "uuid"
                  && !local::MetadataStore::stickKeyOf("", "/media/X").empty(),
              "sticks: one without an identity has a history too");
        // "/" stands for a Windows drive: a root without a file name.
        const auto unidentified = [](const char *root) { return local::MetadataStore::stickKeyOf("", root); };
        check(unidentified("/media/X/") == unidentified("/media/X") && unidentified("/") != "unidentified:"
                  && unidentified("/") != unidentified("/media/X"),
              "sticks: one at a drive's root goes by the drive: " + unidentified("/"));
    }
    // The audio file's path in the set (PPTH) is no part of the analysis.
    {
        auto moved = c;
        AnlzFile dat = AnlzFile::fromBytes(c.anlzFiles.at("DAT"), "the .DAT");
        for (auto &section : dat.sections) {
            if (section.fourcc == 0x50505448) {  // "PPTH"
                section.rawBytes.back() = static_cast<char>(section.rawBytes.back() + 1);
            }
        }
        moved.anlzFiles["DAT"] = dat.toBytes();
        const StoredRow row = storeTrack(s, track, "history-ppth");
        local::MetadataStore store(row.databasePath);
        for (const auto &one : List{first, b, c, moved}) {
            store.storeAnalysis(row.id, one);
        }
        check(!(moved == c) && history(store, row) == List{moved, b, first}, "history: another PPTH, the same analysis");
    }
    // Seabass's own grids go before any other; the first and the newest
    // always stay.
    {
        const auto seabass = [](local::BackedUpAnalysis one) {
            one.seabassGrid = true;
            return one;
        };
        const StoredRow row = storeTrack(s, track, "history-seabass");
        local::MetadataStore store(row.databasePath);
        const auto own1 = seabass(c), own2 = seabass(d), own3 = seabass(otherGrid(first, 4));
        for (const auto &one : List{first, b, own1, own2}) {
            store.storeAnalysis(row.id, one);
        }
        check(history(store, row) == List{own2, b, first},
              "history: two of Seabass's grids do not push out the DJ's");
        store.storeAnalysis(row.id, first);
        store.storeAnalysis(row.id, own3);
        check(history(store, row) == List{own3, first, b}, "history: the newest stays though it is Seabass's");
        // A true mark stays with the grid: on the same record seen again
        // without one, and on the grid's next record.
        auto unmarked = own3;
        unmarked.seabassGrid = false;
        store.storeAnalysis(row.id, unmarked);
        check(history(store, row).front().seabassGrid == true, "history: the record seen again keeps its mark");
        auto edited = otherCues(own3, 1);
        for (const std::optional<bool> mark : {std::optional<bool>(false), std::optional<bool>()}) {
            edited = otherCues(edited, 1);
            edited.seabassGrid = mark;
            store.storeAnalysis(row.id, edited);
            check(history(store, row).size() == 3 && history(store, row).front().seabassGrid == true,
                  "history: a cue edit takes the grid's mark over");
        }
    }
    // Engine's rows.
    {
        const auto blob = [](const std::string &bytes, int level) {
            uLongf size = compressBound(static_cast<uLong>(bytes.size()));
            std::string packed(size, '\0');
            compress2(reinterpret_cast<Bytef *>(packed.data()), &size, reinterpret_cast<const Bytef *>(bytes.data()),
                      static_cast<uLong>(bytes.size()), level);
            packed.resize(size);
            const auto n = static_cast<std::uint32_t>(bytes.size());
            return application::EngineSqlValue::ofBlob(
                std::string{static_cast<char>(n >> 24), static_cast<char>(n >> 16), static_cast<char>(n >> 8),
                            static_cast<char>(n)}
                + packed);
        };
        const auto row = [&](char grid) {
            local::BackedUpAnalysis one;
            one.library = local::AnalysisLibraryEngine;
            one.audioBytes = 1000;
            one.engineColumns.emplace();
            one.engineColumns->beatData = blob(std::string(400, grid), 1);
            one.engineColumns->trackData = blob(std::string(28, 't'), 1);
            one.engineColumns->bpmAnalyzed = application::EngineSqlValue::ofReal(120.0);
            one.engineColumns->overviewFile = std::string(100, 'o');
            return one;
        };
        const auto after = [&](const std::string &name, const List &list) {
            const StoredRow stored = storeTrack(s, track, name);
            local::MetadataStore store(stored.databasePath);
            for (const auto &one : list) {
                store.storeAnalysis(stored.id, one);
            }
            List kept;
            for (const auto &one : store.analysisHistory(stored.id, local::AnalysisLibraryEngine)) {
                kept.push_back(one.analysis);
            }
            return kept;
        };
        const auto ea = row('a'), eb = row('b'), ec = row('c');
        auto marked = eb;
        marked.engineOnRekordboxTimeline = true;
        check(after("history-engine-mark", {ea, marked, eb}) == List{eb, marked, ea},
              "history, Engine: the same beats on another timeline are another analysis");
        auto poorer = ec;
        poorer.engineColumns->overviewFile.reset();
        check(after("history-engine-overview", {ea, eb, ec, poorer}) == List{poorer, ec, eb, ea},
              "history, Engine: without its overview file it pushes nothing out");
        {
            const StoredRow stored = storeTrack(s, track, "history-engine-completed");
            local::MetadataStore store(stored.databasePath);
            store.storeAnalysis(stored.id, ec);
            store.storeAnalysis(stored.id, poorer);
            const auto given = store.analysisFor(stored.id, local::AnalysisLibraryEngine);
            check(given.analysis.engineColumns
                      && given.analysis.engineColumns->overviewFile == ec.engineColumns->overviewFile,
                  "history, Engine: a restore takes the overview file from the fuller record");
        }
        auto djs = ec;
        djs.engineColumns->bpm = application::EngineSqlValue::ofReal(60.0);
        djs.engineColumns->key = application::EngineSqlValue::ofInteger(7);
        djs.engineColumns->isBeatGridLocked = application::EngineSqlValue::ofInteger(1);
        check(after("history-engine-dj", {ea, eb, ec, djs}) == List{djs, eb, ea},
              "history, Engine: the DJ's bpm, key and lock make no other analysis");
        auto packed = ec;
        packed.engineColumns->beatData = blob(std::string(400, 'c'), 0);
        check(!(packed == ec) && after("history-engine-packed", {ea, eb, ec, packed}) == List{packed, eb, ea},
              "history, Engine: the same beats packed another way are the same analysis");
        // #242: a Prime 4 writes its grid's first stretch tempo over
        // bpmAnalyzed when it loads the track. Analyse again twice with the
        // player between: the earlier analysis stays.
        const auto players = [](local::BackedUpAnalysis one) {
            one.engineColumns->bpmAnalyzed = application::EngineSqlValue::ofReal(105.104);
            return one;
        };
        check(after("history-engine-players-tempo", {ea, eb, players(eb), ec, players(ec)})
                  == List{players(ec), players(eb), ea},
              "history, Engine: the player's bpmAnalyzed makes no other analysis");
        {
            // Records an older Seabass kept, their analysis worked out its
            // way (bpmAnalyzed in it): worked out again, so a poorer copy of
            // one still pushes nothing out.
            const StoredRow stored = storeTrack(s, track, "history-engine-older-sha");
            {
                local::MetadataStore store(stored.databasePath);
                store.storeAnalysis(stored.id, ea);
                store.storeAnalysis(stored.id, eb);
            }
            check(sqlExec(stored.databasePath, "UPDATE analyses SET analysis_sha = 'older ' || id"),
                  "history, Engine: shas as an older Seabass worked them out");
            List kept;
            {
                local::MetadataStore store(stored.databasePath);
                auto poorerB = eb;
                poorerB.engineColumns->overviewFile.reset();
                store.storeAnalysis(stored.id, ec);
                store.storeAnalysis(stored.id, poorerB);
                for (const auto &one : store.analysisHistory(stored.id, local::AnalysisLibraryEngine)) {
                    kept.push_back(one.analysis);
                }
                check(kept.size() == 4 && kept[2] == eb,
                      "history, Engine: an older record's analysis is worked out again, its fuller copy kept ("
                          + std::to_string(kept.size()) + " kept)");
            }
        }
        // The same older records, one of them unreadable: it is still told
        // by the analysis its readable twin is, and pushes nothing out.
        {
            const StoredRow stored = storeTrack(s, track, "history-engine-older-damaged");
            local::MetadataStore store(stored.databasePath);
            auto poorerB = eb;
            poorerB.engineColumns->overviewFile.reset();
            for (const auto &one : List{ea, eb, poorerB}) {
                store.storeAnalysis(stored.id, one);
            }
            check(sqlExec(stored.databasePath, "UPDATE analyses SET analysis_sha = CASE WHEN id = (SELECT MIN(id) FROM "
                                               "analyses) THEN 'older a' ELSE 'older b' END"),
                  "history, Engine, damaged: shas as an older Seabass worked them out");
            const std::string sha = sqlText(stored.databasePath, "SELECT sha FROM analysis_parts WHERE analysis_id = "
                                                                 "(SELECT MAX(id) FROM analyses)");
            check(fs::remove(store.analysisDir() / sha.substr(0, 2) / (sha + ".z")),
                  "history, Engine, damaged: the poorer copy's part gone");
            store.storeAnalysis(stored.id, ec);
            const auto history = store.analysisHistory(stored.id, local::AnalysisLibraryEngine);
            const bool fullerKept = std::any_of(history.begin(), history.end(), [&](const auto &one) {
                return one.status == found() && one.analysis == eb;
            });
            check(fullerKept && history.size() == 4,
                  "history, Engine, damaged: an unreadable older record pushes no readable one out ("
                      + std::to_string(history.size()) + " kept)");
        }
        // The unreadable older record the newest of its analysis, a copy as
        // full as the readable one: the readable one is what stays.
        {
            const StoredRow stored = storeTrack(s, track, "history-engine-older-damaged-newest");
            local::MetadataStore store(stored.databasePath);
            for (const auto &one : List{ea, eb}) {
                store.storeAnalysis(stored.id, one);
            }
            // Kept beside eb as an older Seabass kept it: no cut of this
            // build has made one of the two yet.
            auto elsewhere = players(eb);
            elsewhere.stickFile = "elsewhere";
            store.storeAnalysis(stored.id, elsewhere);
            check(sqlExec(stored.databasePath, "UPDATE analyses SET stick_file = (SELECT stick_file FROM analyses WHERE id "
                                               "= (SELECT MIN(id) FROM analyses)) WHERE id = (SELECT MAX(id) FROM analyses)")
                      && sqlText(stored.databasePath, "SELECT COUNT(*) FROM analyses") == "3",
                  "history, Engine, damaged newest: the two copies side by side");
            check(sqlExec(stored.databasePath, "UPDATE analyses SET analysis_sha = CASE WHEN id = (SELECT MIN(id) FROM "
                                               "analyses) THEN 'older a' ELSE 'older b' END"),
                  "history, Engine, damaged newest: shas as an older Seabass worked them out");
            const std::string sha = sqlText(stored.databasePath, "SELECT sha FROM analysis_parts WHERE analysis_id = "
                                                                 "(SELECT MAX(id) FROM analyses)");
            check(fs::remove(store.analysisDir() / sha.substr(0, 2) / (sha + ".z")),
                  "history, Engine, damaged newest: the newest copy's part gone");
            store.storeAnalysis(stored.id, ec);
            const auto history = store.analysisHistory(stored.id, local::AnalysisLibraryEngine);
            const bool readableKept = std::any_of(history.begin(), history.end(), [&](const auto &one) {
                return one.status == found() && one.analysis == eb;
            });
            check(readableKept && history.size() == 4,
                  "history, Engine, damaged newest: the readable copy stays, the unreadable one through this cut ("
                      + std::to_string(history.size()) + " kept)");
            // And at the next cut, when the unreadable copy has taken its
            // twin's sha: still the readable one.
            store.storeAnalysis(stored.id, players(ec));
            const auto next = store.analysisHistory(stored.id, local::AnalysisLibraryEngine);
            const bool stillKept = std::any_of(next.begin(), next.end(), [&](const auto &one) {
                return one.status == found() && one.analysis == eb;
            });
            check(stillKept, "history, Engine, damaged newest: the readable copy stays at the next cut too ("
                                 + std::to_string(next.size()) + " kept)");
        }
        // Seabass's grid, flagged on an older record only: the flag goes to
        // the record that is kept of its analysis, so the DJ's grid still
        // goes last.
        {
            const StoredRow stored = storeTrack(s, track, "history-engine-older-flag");
            local::MetadataStore store(stored.databasePath);
            auto seabass = ec;
            seabass.seabassGrid = true;
            for (const auto &one : List{ea, eb, seabass}) {
                store.storeAnalysis(stored.id, one);
            }
            check(sqlExec(stored.databasePath, "UPDATE analyses SET analysis_sha = 'older ' || id"),
                  "history, Engine, flag: shas as an older Seabass worked them out");
            auto loaded = players(ec);
            loaded.seabassGrid.reset();
            store.storeAnalysis(stored.id, loaded);
            check(sqlText(stored.databasePath, "SELECT seabass_grid FROM analyses WHERE id = (SELECT MAX(id) FROM analyses)")
                      == "1",
                  "history, Engine, flag: the record kept of Seabass's grid is still Seabass's ("
                      + sqlText(stored.databasePath, "SELECT COUNT(*) || ' kept, ' || IFNULL(GROUP_CONCAT(seabass_grid), '-') "
                                                     "FROM analyses")
                      + ")");
        }
        // Only two records, an older full one and a poorer copy: the copy
        // still finds the fuller record for a restore.
        {
            const StoredRow stored = storeTrack(s, track, "history-engine-older-two");
            local::MetadataStore store(stored.databasePath);
            store.storeAnalysis(stored.id, ec);
            check(sqlExec(stored.databasePath, "UPDATE analyses SET analysis_sha = 'older'"),
                  "history, Engine, two: the sha as an older Seabass worked it out");
            auto poorer = players(ec);
            poorer.engineColumns->overviewFile.reset();
            store.storeAnalysis(stored.id, poorer);
            const auto given = store.analysisFor(stored.id, local::AnalysisLibraryEngine);
            check(given.analysis.engineColumns && given.analysis.engineColumns->overviewFile == ec.engineColumns->overviewFile,
                  "history, Engine, two: the poorer copy takes the overview file from the older full record");
        }
    }
}

// Two runs writing one part at one moment: each takes away only its own.
void partTimeCases(const Stick &s, const domain::Track &track, const local::BackedUpAnalysis &kept)
{
    using Run = local::MetadataStore::AnalysisRun;
    const StoredRow row = storeTrack(s, track, "part-times");
    local::MetadataStore store(row.databasePath);
    local::MetadataStore another(row.databasePath);
    // Another run finds the part right after the rename and touches it: the
    // run that wrote it, given up, leaves it.
    {
        fs::path part;
        Run::setPartHookForTests([&](const fs::path &path, bool moved) {
            if (moved) {
                part = path;
                fs::last_write_time(path, fs::file_time_type::clock::now() + std::chrono::seconds(5));
            }
        });
        {
            Run run(store);
            run.add(row.id, kept);
        }
        Run::setPartHookForTests({});
        check(!part.empty() && fs::exists(part), "part times: a part another run touched after the rename stays");
        store.sweepAnalysisParts(std::chrono::seconds(-60));
    }
    // Two runs write the same new part in one tick of the filesystem's
    // clock; the second is given up, and leaves the first's.
    int taken = 0;
    // A file's own time is the kernel's last tick, up to milliseconds
    // behind the clock and the same for both; a part is given the clock's.
    int ticks = 0;
    for (int round = 0; round < 40; ++round) {
        local::BackedUpAnalysis small;
        small.library = kept.library;
        small.anlzFiles["DAT"] = "round " + std::to_string(round);
        Run first(store);
        std::optional<Run> second(std::in_place, another);
        fs::path part;
        Run::setPartHookForTests([&](const fs::path &path, bool moved) {
            if (!moved && part.empty()) {
                part = path;
                second->add(row.id, small);
            }
        });
        const auto before = fs::file_time_type::clock::now() - std::chrono::microseconds(1);
        first.add(row.id, small);
        std::error_code ec;
        ticks += infrastructure::lastWriteTime(part, ec) < before;
        Run::setPartHookForTests({});
        second.reset();
        // Not committed: 40 flushes of the disk would say nothing more.
        taken += part.empty() || !fs::exists(part);
    }
    check(taken == 0, "part times: a run given up never takes a part another wrote at the same moment ("
                          + std::to_string(taken) + " of 40 taken)");
    check(ticks == 0, "part times: a part has the clock's time, not the kernel's last tick (" + std::to_string(ticks)
                          + " of 40 have the tick)");
}

// A part folder and what is in it, gone. Not fs::remove_all(): a part's
// temporary runs past MAX_PATH where the folder does not.
void takeFolder(const fs::path &folder)
{
    {
        std::error_code ec;
        infrastructure::DirectoryReader reader(folder, ec);
        fs::path child;
        while (!ec && reader.next(child, ec)) {
            fs::remove(infrastructure::longPathSafe(child));
        }
    }
    fs::remove(folder);
}

// A part's folder is asked for once in a run, and made again where it goes
// away meanwhile.
void partFolderCases(const Stick &s, const domain::Track &track, const local::BackedUpAnalysis &kept)
{
    using Run = local::MetadataStore::AnalysisRun;
    std::map<fs::path, int> asked;
    Run::setFolderHookForTests([&](const fs::path &folder) { ++asked[folder]; });
    const auto small = [&](int n) {
        local::BackedUpAnalysis analysis;
        analysis.library = kept.library;
        analysis.anlzFiles["DAT"] = "folder case " + std::to_string(n);
        return analysis;
    };
    const auto shaOf = [](const local::BackedUpAnalysis &analysis) {
        return infrastructure::hashing::toHex(
            infrastructure::hashing::Sha256::of(analysis.anlzFiles.at("DAT")));
    };
    {
        const StoredRow row = storeTrack(s, track, "part-folders");
        local::MetadataStore store(row.databasePath);
        // More parts than there are folders: some share one.
        for (int runs = 1; runs <= 2; ++runs) {
            asked.clear();
            Run run(store);
            for (int n = 0; n < 300; ++n) {
                run.add(row.id, small(runs * 1000 + n));
            }
            int most = 0;
            for (const auto &[folder, times] : asked) {
                most = std::max(most, times);
            }
            check(most == 1, "part folders: each is asked for once in run " + std::to_string(runs) + " (one "
                                 + std::to_string(most) + " times)");
        }
    }
    // Two parts of one folder, which goes away after the first: before the
    // second is written, and between its write and its rename.
    int second = 1;
    while (shaOf(small(second)).substr(0, 2) != shaOf(small(0)).substr(0, 2)) {
        ++second;
    }
    for (const bool midWrite : {false, true}) {
        const std::string what = std::string("part folders, gone ") + (midWrite ? "before the rename: " : "before the write: ");
        const StoredRow row = storeTrack(s, track, midWrite ? "part-folder-mid" : "part-folder-gone");
        local::MetadataStore store(row.databasePath);
        asked.clear();
        fs::path first;
        fs::path away;
        Run::setPartHookForTests([&](const fs::path &path, bool moved) {
            if (moved && first.empty()) {
                first = path;
                away = first.parent_path().parent_path() / "away.z";
            } else if (!moved && midWrite && !first.empty() && !fs::exists(away)) {
                fs::rename(first, away);
                takeFolder(first.parent_path());
            }
        });
        std::string threw;
        std::size_t added = 0;
        std::size_t recordsLeftOut = 0;
        try {
            Run run(store);
            run.add(row.id, small(0));
            if (!midWrite) {
                fs::rename(first, away);
                takeFolder(first.parent_path());
            }
            run.add(row.id, small(second));
            fs::rename(away, first);
            const auto intake = run.commit();
            added = static_cast<std::size_t>(intake.filesAdded);
            recordsLeftOut = static_cast<std::size_t>(intake.recordsLeftOut);
        } catch (const std::exception &e) {
            threw = e.what();
        }
        Run::setPartHookForTests({});
        check(threw.empty(), what + "the run goes on: " + threw);
        check(added == 2 && recordsLeftOut == 0, what + "both parts counted, no record left out (" + std::to_string(added)
                                                     + ", " + std::to_string(recordsLeftOut) + ")");
        check(!first.empty() && asked[first.parent_path()] == 2, what + "the folder is made once more");
        for (const int n : {0, second}) {
            const std::string sha = shaOf(small(n));
            check(!first.empty() && fs::exists(first.parent_path() / (sha + ".z")), what + "part " + sha + " is there");
        }
        const auto given = store.analysisFor(row.id, kept.library);
        check(given.status == local::MetadataStore::AnalysisLookup::Status::Found
                  && given.analysis.anlzFiles.at("DAT") == small(second).anlzFiles.at("DAT"),
              what + "the record reads back: " + given.error);
    }
    // Gone each time: written once more and no further, then reported, and
    // nothing of it counted.
    {
        const StoredRow row = storeTrack(s, track, "part-folder-always");
        local::MetadataStore store(row.databasePath);
        asked.clear();
        fs::path folder;
        Run::setPartHookForTests([&](const fs::path &path, bool moved) {
            if (!moved) {
                folder = path.parent_path();
                takeFolder(folder);
            }
        });
        Run run(store);
        std::string threw;
        try {
            run.add(row.id, small(0));
        } catch (const std::exception &e) {
            threw = e.what();
        }
        Run::setPartHookForTests({});
        check(threw.find("cannot write") != std::string::npos, "part folders, gone each time: reported: " + threw);
        check(asked[folder] == 2, "part folders, gone each time: tried once more and no further ("
                                      + std::to_string(asked[folder]) + ")");
        const auto intake = run.commit();
        check(run.pending() == 0 && intake.filesAdded == 0 && intake.bytesAdded == 0,
              "part folders, gone each time: nothing counted");
    }
    Run::setFolderHookForTests({});
}

// Seabass's own grids, from the stick's analysis ledger.
void writeLedger(const Stick &s, const domain::Track &track, const std::string &rekordboxGrid,
                 const std::string &engineGrid)
{
    local::AnalysisLedgerEntry entry;
    entry.pathKey = local::MetadataStore::stickFileOf(track.filePath, s.root);
    entry.libraryVersion = "test";
    entry.tempoMin = "70.00";
    entry.tempoMax = "175.00";
    entry.rekordboxGrid = rekordboxGrid;
    entry.engineGrid = engineGrid;
    std::string error;
    check(local::writeAnalysisLedger(s.root, {{entry.pathKey, entry}}, [](const std::string &) {}, &error),
          "mark: the ledger written: " + error);
}

void markCases(const Stick &s, domain::Track track, const std::string &library, const std::string &grid)
{
    const std::string what = "mark, " + library + ": ";
    const bool engine = library == local::AnalysisLibraryEngine;
    const std::string other(64, 'a');
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    local::AnalysisBackupOptions options;
    const fs::path ledger = s.root / "Seabass" / "analysis.tsv.gz";
    const auto run = [&](local::MetadataStore &store, const StoredRow &row) {
        return local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    };
    const auto mark = [&](local::MetadataStore &store, const StoredRow &row) {
        return store.analysisFor(row.id, library).analysis.seabassGrid;
    };
    if (!require(grid.size() == 64, what + "the grid has a fingerprint")) {
        return;
    }
    const auto write = [&](const std::string &own) {
        // The other library's fingerprint is never this one's.
        writeLedger(s, track, engine ? other : own, engine ? own : other);
    };
    {
        const StoredRow row = storeTrack(s, track, "mark-" + library);
        local::MetadataStore store(row.databasePath);
        fs::remove(ledger);
        check(run(store, row).analysesAdded == 1 && !mark(store, row).has_value(),
              what + "no ledger on the stick: not known");
        write(other);
        check(run(store, row).analysesUnchanged == 1 && mark(store, row) != true, what + "another grid's fingerprint");
        write(grid);
        auto summary = run(store, row);
        check(summary.analysesRead == 1 && summary.analysesAdded == 0 && mark(store, row) == true,
              what + "the ledger names the grid: the record is marked, no new one");
        check(run(store, row).analysesUnchanged == 1, what + "and then skipped");
        fs::remove(ledger);
        check(run(store, row).analysesUnchanged == 1 && mark(store, row) == true,
              what + "the ledger gone: the same grid is still Seabass's, nothing pending");
    }
    {
        const StoredRow row = storeTrack(s, track, "mark-unknown-" + library);
        local::MetadataStore store(row.databasePath);
        std::string error;
        check(local::writeAnalysisLedger(s.root, {}, [](const std::string &) {}, &error, "20261127T140300Z"),
              what + "a ledger without the track, started after one was lost: " + error);
        run(store, row);
        check(store.analysisFor(row.id, library).status == found() && !mark(store, row),
              what + "a ledger that lists only part says nothing of a grid it does not name");
        std::ofstream(ledger, std::ios::binary | std::ios::trunc) << "not a ledger";
        auto summary = run(store, row);
        check(summary.analysesUnchanged == 1 && !mark(store, row), what + "nor does a damaged one");
        fs::remove(ledger);
        check(run(store, row).analysesUnchanged == 1, what + "an unknown mark alone pends nothing");
    }
    {
        const StoredRow row = storeTrack(s, track, "mark-other-" + library);
        local::MetadataStore store(row.databasePath);
        write(other);
        check(run(store, row).analysesAdded == 1 && mark(store, row) == false,
              what + "a ledger that names another grid: not Seabass's");
        check(run(store, row).analysesUnchanged == 1, what + "and nothing pending");
    }
    {
        const StoredRow row = storeTrack(s, track, "mark-new-" + library);
        local::MetadataStore store(row.databasePath);
        write(grid);
        check(run(store, row).analysesAdded == 1 && mark(store, row) == true, what + "kept with its mark at once");
    }
    fs::remove(ledger);
}

// A stick with an Engine 1.x library (m.db at the library folder's top, no
// Database2): nothing of it kept, said once, the rekordbox side kept.
void engine1xCases(const Stick &s, domain::Track track)
{
    track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, track.analysisFile, 120.0},
                         {local::AnalysisLibraryEngine, "1", {}, {}, 0.0}};
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    const local::AnalysisBackupOptions options;
    const fs::path engine2 = s.engine / "Database2";
    const fs::path aside = s.root / "Database2-aside";
    const fs::path m1 = s.engine / "m.db";
    const auto run = [&](const std::string &name) {
        const StoredRow row = storeTrack(s, track, name);
        local::MetadataStore store(row.databasePath);
        return local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    };
    const bool had = fs::exists(m1);
    fs::rename(engine2, aside);
    if (!had) {
        std::ofstream(m1) << "an Engine 1.x database";
    }
    auto summary = run("engine-1x");
    check(summary.engine1xNotKept, "engine 1.x: the run says nothing of it is kept");
    check(summary.analysesAdded == 1 && summary.problems.empty(), "engine 1.x: the rekordbox side is, with no problem");
    fs::remove(m1);
    check(!run("engine-none").engine1xNotKept, "engine 1.x: not said where there is no Engine library");
    fs::rename(aside, engine2);
    std::ofstream(m1) << "an Engine 1.x database";
    track.catalogRows.pop_back();
    check(!run("engine-both").engine1xNotKept, "engine 1.x: nor beside a Database2, which is the library read");
    fs::remove(m1);
}

// The third review's run cases (#149).
void thirdReviewRunCases(const Stick &s, const TwoRows &pick)
{
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    local::AnalysisBackupOptions options;
    local::AnalysisBackupOptions counting;
    counting.countOnly = true;
    const std::string &path = pick.track.analysisFile;

    // 1. Two files of one song (the same file in two folders) are one
    //    stored row, each with its own analysis files: one Save keeps both,
    //    nothing is pending after it, and each gets its own back.
    {
        domain::Track a = pick.track;
        a.filePath = pathToUtf8(s.root / "Contents" / "copy-a" / "song.mp3");
        a.catalogRows = {{local::AnalysisLibraryRekordbox, a.sourceId, {}, pick.track.analysisFile, 120.0}};
        domain::Track b = a;
        b.filePath = pathToUtf8(s.root / "Contents" / "copy-b" / "song.mp3");
        b.catalogRows = {{local::AnalysisLibraryRekordbox, pick.other.sourceId, {}, pick.other.analysisFile, 120.0}};
        const StoredRow row = storeTrack(s, a, "two-copies");
        local::MetadataStore store(row.databasePath);
        const std::vector<std::int64_t> ids{row.id, row.id};
        auto summary = local::backUpAnalyses(store, {a, b}, ids, s.root, options, progress, cancel);
        check(summary.analysesAdded == 2, "copies: one Save keeps both (" + std::to_string(summary.analysesAdded) + ")");
        for (int round = 2; round <= 4; ++round) {
            summary = local::backUpAnalyses(store, {a, b}, ids, s.root, counting, progress, cancel);
            check(summary.tracksToKeep == 0, "copies: round " + std::to_string(round) + ": nothing pending ("
                                                 + std::to_string(summary.tracksToKeep) + ")");
            summary = local::backUpAnalyses(store, {a, b}, ids, s.root, options, progress, cancel);
            check(summary.analysesRead == 0 && summary.analysesUnchanged == 2,
                  "copies: round " + std::to_string(round) + ": both skipped (" + std::to_string(summary.analysesRead)
                      + " read)");
        }
        const auto ofA = store.analysisFor(row.id, local::AnalysisLibraryRekordbox,
                                           local::MetadataStore::stickFileOf(a.filePath, s.root));
        const auto ofB = store.analysisFor(row.id, local::AnalysisLibraryRekordbox,
                                           local::MetadataStore::stickFileOf(b.filePath, s.root));
        check(ofA.status == found() && setOf(ofA.analysis) == setOnStick(s, pick.track.analysisFile),
              "copies: the first copy's restore gives its own analysis");
        check(ofB.status == found() && setOf(ofB.analysis) == setOnStick(s, pick.other.analysisFile),
              "copies: and the second copy's its own");
    }

    // 2. A damaged .EXT, and one over the part limit: left out and named
    //    on every run, and no Save pending after (three rounds).
    for (const bool overLimit : {false, true}) {
        const std::string what = overLimit ? "an .EXT over the limit" : "a damaged .EXT";
        const fs::path ext = anlzFile(s, path, "EXT");
        const std::string extBytes = readFile(ext);
        if (overLimit) {
            std::error_code ec;
            fs::remove(ext, ec);
            { std::ofstream(ext, std::ios::binary); }
            fs::resize_file(ext, local::AnalysisPartLimit + 1, ec);
        } else {
            replaceFile(ext, "not an analysis file");
        }
        domain::Track track = pick.track;
        track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, path, 120.0}};
        const StoredRow row = storeTrack(s, track, overLimit ? "ext-over-limit" : "ext-damaged");
        local::MetadataStore store(row.databasePath);
        auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
        check(summary.analysesAdded == 1 && summary.partsLeftOut == 1 && !summary.problems.empty(),
              "left out: " + what + " is left out and named, the rest kept");
        for (int round = 2; round <= 3; ++round) {
            summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, counting, progress, cancel);
            check(summary.tracksToKeep == 0, "left out: " + what + ", round " + std::to_string(round)
                                                 + ": the scan counts 0 (" + std::to_string(summary.tracksToKeep) + ")");
            summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
            check(summary.analysesRead == 0 && summary.analysesUnchanged == 1,
                  "left out: " + what + ", round " + std::to_string(round) + ": skipped");
            // Not read again while the set is unchanged, so named on every
            // run until it is (fourth review, item 5).
            bool named = false;
            for (const std::string &line : summary.problems) {
                named = named || line.find("EXT still left out") != std::string::npos;
            }
            check(summary.partsLeftOut == 1 && named,
                  "left out: " + what + ", round " + std::to_string(round) + ": named again as still left out");
        }
        replaceFile(ext, extBytes);
    }

    // 4. A file's time at a whole second T reads T, every time.
    {
        const fs::path ext = anlzFile(s, path, "EXT");
        ownCopy(ext);
        const std::int64_t t = 1'750'000'000;
        fs::last_write_time(ext, infrastructure::toFileClock(std::chrono::system_clock::time_point(std::chrono::seconds(t))));
        int wrong = 0;
        std::string seen;
        for (int i = 0; i < 1000; ++i) {
            seen = local::anlzSetStamp(s.pioneer, path, true);
            wrong += seen.find(" " + std::to_string(t) + " ") == std::string::npos ? 1 : 0;
        }
        check(wrong == 0, "stamp: a file written at second " + std::to_string(t) + " reads that second ("
                              + std::to_string(wrong) + " of 1000 did not: " + seen + ")");
    }

    // B11. The audio file another size than when kept: kept again.
    {
        domain::Track track = pick.track;
        track.filePath = pathToUtf8(s.root / "Contents" / "sized" / "song.mp3");
        track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, path, 120.0}};
        fs::create_directories(s.root / "Contents" / "sized");
        std::ofstream(pathFromUtf8(track.filePath), std::ios::binary | std::ios::trunc) << std::string(1000, 'a');
        const StoredRow row = storeTrack(s, track, "audio-size-run");
        local::MetadataStore store(row.databasePath);
        auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
        check(summary.analysesAdded == 1, "audio size: kept");
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, counting, progress, cancel);
        check(summary.tracksToKeep == 0, "audio size: unchanged, nothing to keep");
        std::ofstream(pathFromUtf8(track.filePath), std::ios::binary | std::ios::app) << std::string(500, 'b');
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, counting, progress, cancel);
        check(summary.tracksToKeep == 1, "audio size: the audio file grown since is counted to keep ("
                                             + std::to_string(summary.tracksToKeep) + ")");
        check(summary.analysesAt == std::vector<std::size_t>{0}, "audio size: and named by its place in the list");
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
        check(summary.analysesAdded == 1
                  && store.analysisFor(row.id, local::AnalysisLibraryRekordbox).analysis.audioBytes == 1500,
              "audio size: and kept again, for the new size");
    }

    // 6. A set that changes while it is read (a save writing it then) is
    //    not kept as a mix of before and after: named, kept next run.
    {
        domain::Track track = pick.track;
        track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, path, 120.0}};
        const StoredRow row = storeTrack(s, track, "changed-while-read");
        local::MetadataStore store(row.databasePath);
        const fs::path ext = anlzFile(s, path, "EXT");
        const std::string extBytes = readFile(ext);
        local::AnalysisBackupOptions racing = options;
        racing.afterSetRead = [&](const std::string &) {
            std::string other = extBytes;
            other += "a save wrote it";
            replaceFile(ext, other);
        };
        auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, racing, progress, cancel);
        check(summary.changedWhileRead == 1 && summary.analysesAdded == 0 && !summary.problems.empty()
                  && summary.problems.back().find("while it was read") != std::string::npos,
              "changed while read: not kept, named (" + std::to_string(summary.changedWhileRead) + ", "
                  + std::to_string(summary.analysesAdded) + " added)");
        replaceFile(ext, extBytes);
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
        check(summary.changedWhileRead == 0 && summary.analysesAdded == 1, "changed while read: kept on the next run");
    }

    // N6c (fourth review). Only the .DAT rewritten while the set is read:
    //    the stamp does not cover the .DAT, so its sha is checked again
    //    too, and the set is not kept as read.
    {
        domain::Track track = pick.track;
        track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, path, 120.0}};
        const StoredRow row = storeTrack(s, track, "dat-changed-while-read");
        local::MetadataStore store(row.databasePath);
        const fs::path dat = anlzFile(s, path, "DAT");
        const std::string datBytes = readFile(dat);
        const std::string otherDat = readFile(anlzFile(s, pick.other.analysisFile, "DAT"));
        if (require(otherDat != datBytes, "changed while read: the two .DAT files differ")) {
            local::AnalysisBackupOptions racing = options;
            racing.afterSetRead = [&](const std::string &) { replaceFile(dat, otherDat); };
            auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, racing, progress, cancel);
            check(summary.changedWhileRead == 1 && summary.analysesAdded == 0,
                  "changed while read: a .DAT rewritten alone is not kept (" + std::to_string(summary.changedWhileRead)
                      + " changed, " + std::to_string(summary.analysesAdded) + " added)");
            replaceFile(dat, datBytes);
            summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
            check(summary.changedWhileRead == 0 && summary.analysesAdded == 1,
                  "changed while read: the .DAT case kept on the next run");
        }
    }

    using Status = local::MetadataStore::AnalysisLookup::Status;
    // What the stick has, as a caller answers it: its files' keys.
    const auto onStick = [&](std::vector<std::string> files) {
        std::set<std::string> keys;
        for (const std::string &file : files) {
            keys.insert(local::MetadataStore::stickFileOf(pathToUtf8(s.root / file), s.root));
        }
        return local::MetadataStore::StickFilePresent(
            [keys](const std::string &key) { return keys.count(key) != 0; });
    };
    const std::string moved = "Contents/Moved/song.mp3";
    // Fourth review, item 2. A copy that moved, where the row has records
    // of another copy too: its own record by its audio size, else refused
    // as ambiguous; never the other copy's.
    {
        fs::create_directories(s.root / "Contents" / "size-a");
        fs::create_directories(s.root / "Contents" / "size-b");
        domain::Track a = pick.track;
        a.filePath = pathToUtf8(s.root / "Contents" / "size-a" / "song.mp3");
        a.catalogRows = {{local::AnalysisLibraryRekordbox, a.sourceId, {}, pick.track.analysisFile, 120.0}};
        domain::Track b = a;
        b.filePath = pathToUtf8(s.root / "Contents" / "size-b" / "song.mp3");
        b.catalogRows = {{local::AnalysisLibraryRekordbox, pick.other.sourceId, {}, pick.other.analysisFile, 120.0}};
        const StoredRow row = storeTrack(s, a, "moved-copies");
        local::MetadataStore store(row.databasePath);
        const std::vector<std::int64_t> ids{row.id, row.id};
        const auto ofSet = [&](const local::MetadataStore::AnalysisLookup &lookup, const std::string &analyzePath) {
            return lookup.status == found() && setOf(lookup.analysis) == setOnStick(s, analyzePath);
        };

        // Identical copies (no audio on the stick: both sizes unknown).
        auto summary = local::backUpAnalyses(store, {a, b}, ids, s.root, options, progress, cancel);
        check(summary.analysesAdded == 2, "moved: both copies kept");
        const auto identical = store.analysisFor(row.id, local::AnalysisLibraryRekordbox, "Contents/Moved/song.mp3");
        check(identical.status == Status::Ambiguous || ofSet(identical, pick.track.analysisFile),
              "moved: a moved copy beside an identical one is refused or gets its own, never the other's");
        check(identical.status == Status::Ambiguous && identical.error == "more than one copy; cannot tell which",
              "moved: refused as ambiguous (" + identical.error + ")");

        // Copies of different sizes.
        std::ofstream(pathFromUtf8(a.filePath), std::ios::binary | std::ios::trunc) << std::string(1000, 'a');
        std::ofstream(pathFromUtf8(b.filePath), std::ios::binary | std::ios::trunc) << std::string(2000, 'b');
        summary = local::backUpAnalyses(store, {a, b}, ids, s.root, options, progress, cancel);
        check(summary.analysesRead == 2, "moved: both copies read again, and take their sizes");
        // The first copy moved (gone from its place), the second still there.
        const auto aMoved = onStick({"Contents/size-b/song.mp3", moved});
        const auto bMoved = onStick({"Contents/size-a/song.mp3", moved});
        check(ofSet(store.analysisFor(row.id, local::AnalysisLibraryRekordbox, moved, 1000, aMoved),
                    pick.track.analysisFile),
              "moved: a moved copy gets its own record by its audio size");
        check(ofSet(store.analysisFor(row.id, local::AnalysisLibraryRekordbox, moved, 2000, bMoved),
                    pick.other.analysisFile),
              "moved: and the other copy its own");
        check(store.analysisFor(row.id, local::AnalysisLibraryRekordbox, moved, 3000, aMoved).status
                  == Status::Ambiguous,
              "moved: a size neither copy has is refused");
        check(store.analysisFor(row.id, local::AnalysisLibraryRekordbox, moved, 2000, aMoved).status
                  == Status::Ambiguous,
              "moved: the size of a copy still on the stick is refused: that one is a copy of its own");
        check(store.analysisFor(row.id, local::AnalysisLibraryRekordbox, moved, 1000).status == Status::Ambiguous,
              "moved: not told what the stick has: refused");
        check(store.analysisFor(row.id, local::AnalysisLibraryRekordbox, "Contents/Moved/song.mp3").status
                  == Status::Ambiguous,
              "moved: no size given, two copies: not guessed");

        // A row whose records are all of one stick file: a move finds them.
        domain::Track only = a;
        only.filePath = pathToUtf8(s.root / "Contents" / "only" / "song.mp3");
        const StoredRow onlyRow = storeTrack(s, only, "moved-one-copy");
        local::MetadataStore onlyStore(onlyRow.databasePath);
        local::backUpAnalyses(onlyStore, {only}, {onlyRow.id}, s.root, options, progress, cancel);
        check(ofSet(onlyStore.analysisFor(onlyRow.id, local::AnalysisLibraryRekordbox, moved, 0, onStick({moved})),
                    pick.track.analysisFile),
              "moved: one copy only, gone from its place: its record");

        // Fifth review, item 1. A copy never backed up beside the one
        // that was (both on the stick): not given the other's analysis.
        domain::Track never = only;
        never.filePath = pathToUtf8(s.root / "Contents" / "never" / "song.mp3");
        const auto both = onStick({"Contents/only/song.mp3", "Contents/never/song.mp3"});
        const auto forNever = onlyStore.analysisFor(onlyRow.id, local::AnalysisLibraryRekordbox,
                                                    local::MetadataStore::stickFileOf(never.filePath, s.root), 0, both);
        check(forNever.status == Status::Ambiguous,
              "moved: a copy never backed up, the backed-up one still there: refused, not given its sibling's ("
                  + forNever.error + ")");
        check(onlyStore.analysisFor(onlyRow.id, local::AnalysisLibraryRekordbox,
                                    local::MetadataStore::stickFileOf(never.filePath, s.root))
                      .status
                  == Status::Ambiguous,
              "moved: and refused where the caller does not say what the stick has");
    }

    // Fifth review, item 3. A moved copy beside an identical copy, both
    // sizes known and equal: refused, whichever of the two is gone.
    {
        fs::create_directories(s.root / "Contents" / "f3-a");
        fs::create_directories(s.root / "Contents" / "f3-z");
        domain::Track a = pick.track;
        a.filePath = pathToUtf8(s.root / "Contents" / "f3-a" / "song.mp3");
        a.catalogRows = {{local::AnalysisLibraryRekordbox, a.sourceId, {}, pick.track.analysisFile, 120.0}};
        domain::Track z = a;
        z.filePath = pathToUtf8(s.root / "Contents" / "f3-z" / "song.mp3");
        z.catalogRows = {{local::AnalysisLibraryRekordbox, pick.other.sourceId, {}, pick.other.analysisFile, 120.0}};
        std::ofstream(pathFromUtf8(a.filePath), std::ios::binary | std::ios::trunc) << std::string(1000, 'a');
        std::ofstream(pathFromUtf8(z.filePath), std::ios::binary | std::ios::trunc) << std::string(1000, 'a');
        const StoredRow row = storeTrack(s, a, "identical-sizes");
        local::MetadataStore store(row.databasePath);
        const auto summary = local::backUpAnalyses(store, {a, z}, {row.id, row.id}, s.root, options, progress, cancel);
        check(summary.analysesAdded == 2, "identical: both copies kept, each 1000 bytes");
        for (const std::string &left : {std::string("Contents/f3-a/song.mp3"), std::string("Contents/f3-z/song.mp3")}) {
            const auto lookup =
                store.analysisFor(row.id, local::AnalysisLibraryRekordbox, moved, 1000, onStick({left, moved}));
            check(lookup.status == Status::Ambiguous,
                  "identical: a moved copy beside " + left + ", the same size: refused");
        }
    }

    // Fourth review, item 4. Another spelling of one file (its case) keeps
    // one history: skipped, nothing pending, no second stick file.
    {
        domain::Track track = pick.track;
        track.filePath = pathToUtf8(s.root / "Contents" / "Spelled" / "Song.mp3");
        track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, path, 120.0}};
        const StoredRow row = storeTrack(s, track, "spelling");
        local::MetadataStore store(row.databasePath);
        auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
        check(summary.analysesAdded == 1, "spelling: kept");
        domain::Track other = track;
        other.filePath = pathToUtf8(s.root / "contents" / "SPELLED" / "song.MP3");
        summary = local::backUpAnalyses(store, {other}, {row.id}, s.root, counting, progress, cancel);
        check(summary.tracksToKeep == 0, "spelling: another case of the same file: nothing pending");
        summary = local::backUpAnalyses(store, {other}, {row.id}, s.root, options, progress, cancel);
        check(summary.analysesRead == 0 && summary.analysesUnchanged == 1,
              "spelling: and skipped (" + std::to_string(summary.analysesRead) + " read)");
        check(sqlText(row.databasePath, "SELECT COUNT(DISTINCT stick_file) FROM analyses") == "1",
              "spelling: one stick file in the store");
    }

    // Fourth review, item 3. A store with the analyses tables an earlier
    // build of this branch made (no stick_file, no version of their own)
    // opens, has them rebuilt, and a backup runs.
    {
        domain::Track track = pick.track;
        track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, path, 120.0}};
        const StoredRow row = storeTrack(s, track, "old-analysis-tables");
        const std::string earlier = R"sql(
            DROP TABLE IF EXISTS analysis_parts;
            DROP TABLE IF EXISTS analyses;
            DROP TABLE IF EXISTS beat_grid_tables_version;
            CREATE TABLE analyses (
                id INTEGER PRIMARY KEY,
                track_id INTEGER NOT NULL REFERENCES tracks(id) ON DELETE CASCADE,
                library TEXT NOT NULL,
                content_sha TEXT NOT NULL,
                audio_bytes INTEGER NOT NULL DEFAULT 0,
                row_tempo INTEGER,
                engine_rekordbox_timeline INTEGER NOT NULL DEFAULT 0,
                source_stamp TEXT NOT NULL DEFAULT '',
                parts_not_kept TEXT NOT NULL DEFAULT '',
                first_seen TEXT NOT NULL,
                last_seen TEXT NOT NULL,
                seen_order INTEGER NOT NULL,
                UNIQUE (track_id, library, content_sha, audio_bytes)
            );
            CREATE TABLE analysis_parts (
                analysis_id INTEGER NOT NULL REFERENCES analyses(id) ON DELETE CASCADE,
                name TEXT NOT NULL,
                sha TEXT NOT NULL,
                file_bytes INTEGER NOT NULL DEFAULT 0,
                PRIMARY KEY (analysis_id, name)
            );
            CREATE INDEX analyses_by_track ON analyses(track_id, library, seen_order);
            CREATE INDEX analysis_parts_by_sha ON analysis_parts(sha);
        )sql";
        check(sqlExec(row.databasePath, earlier + "INSERT INTO analyses (track_id, library, content_sha, first_seen, "
                                                  "last_seen, seen_order) VALUES (" + std::to_string(row.id)
                                            + ", 'rekordbox', 'old', 'x', 'x', 1);"),
              "old tables: the store has the tables of 4ff906556");
        try {
            local::MetadataStore store(row.databasePath);
            auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
            check(summary.analysesAdded == 1, "old tables: a backup runs and keeps the analysis");
            summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
            check(summary.analysesUnchanged == 1, "old tables: and the next run skips it");
            check(store.analysisFor(row.id, local::AnalysisLibraryRekordbox).status == found(),
                  "old tables: it comes back");
        } catch (const std::exception &e) {
            check(false, std::string("old tables: the store does not open or run: ") + e.what());
        }
        check(sqlText(row.databasePath, "SELECT COUNT(*) FROM analyses WHERE content_sha = 'old'") == "0",
              "old tables: the earlier build's records went with them");
        check(sqlText(row.databasePath, "SELECT version FROM beat_grid_tables_version") == "2",
              "old tables: the tables are at their version");
        check(sqlText(row.databasePath, "SELECT version FROM schema_version") == "4", "old tables: the store at 4");
    }

    // Fifth review, item 2. A store whose tables a newer Seabass made
    // (version 3) is left as it is: nothing dropped, read, written or
    // swept, the run says why, and the record is still there for the
    // newer Seabass.
    {
        domain::Track track = pick.track;
        track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, path, 120.0}};
        const StoredRow row = storeTrack(s, track, "newer-analysis-tables");
        fs::path analysisDir;
        {
            local::MetadataStore store(row.databasePath);
            analysisDir = store.analysisDir();
            check(local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel).analysesAdded == 1,
                  "newer tables: kept by this build first");
        }
        const auto partFiles = [&]() {
            std::vector<std::string> files;
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(analysisDir, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_regular_file()) {
                    files.push_back(pathToUtf8(it->path()));
                }
            }
            std::sort(files.begin(), files.end());
            return files;
        };
        const std::vector<std::string> partsBefore = partFiles();
        const std::string recordsBefore = sqlText(row.databasePath, "SELECT id, content_sha FROM analyses ORDER BY id");
        check(!partsBefore.empty() && !recordsBefore.empty()
                  && sqlExec(row.databasePath, "UPDATE beat_grid_tables_version SET version = 3"),
              "newer tables: the tables marked as a newer Seabass's");
        try {
            local::MetadataStore store(row.databasePath);
            check(store.analysisTablesFromNewerBuild(), "newer tables: seen as a newer Seabass's");
            check(local::backUpAnalyses(store, {track}, {row.id}, s.root, counting, progress, cancel).tracksToKeep == 0,
                  "newer tables: the scan counts nothing to keep");
            std::string said;
            try {
                local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
            } catch (const std::exception &e) {
                said = e.what();
            }
            check(said.find("made by a newer Seabass") != std::string::npos,
                  "newer tables: a run keeps nothing and says why (" + said + ")");
            check(store.sweepAnalysisParts(std::chrono::seconds(0)) == 0, "newer tables: the sweep takes nothing");
            const auto lookup = store.analysisFor(row.id, local::AnalysisLibraryRekordbox);
            check(lookup.status == Status::Unavailable && lookup.error.find("newer Seabass") != std::string::npos,
                  "newer tables: nothing is given back from them either");
        } catch (const std::exception &e) {
            check(false, std::string("newer tables: the store does not open: ") + e.what());
        }
        check(sqlText(row.databasePath, "SELECT version FROM beat_grid_tables_version") == "3",
              "newer tables: still at 3");
        check(sqlText(row.databasePath, "SELECT id, content_sha FROM analyses ORDER BY id") == recordsBefore,
              "newer tables: the records untouched");
        check(partFiles() == partsBefore, "newer tables: every part file still there");
        // As the newer Seabass reads it (the same shape here): Found.
        check(sqlExec(row.databasePath, "UPDATE beat_grid_tables_version SET version = 2"), "newer tables: read back");
        local::MetadataStore store(row.databasePath);
        check(store.analysisFor(row.id, local::AnalysisLibraryRekordbox).status == found(),
              "newer tables: the record is still Found");
    }

    // Sixth review, items 1 and 2. A newer Seabass's tables of another
    // shape than this build's (version 4: the parts table renamed, an
    // index dropped, a column dropped): opened without a table or index
    // made on them, nothing swept, and no part written by add() either.
    {
        domain::Track track = pick.track;
        track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, path, 120.0}};
        const StoredRow row = storeTrack(s, track, "newer-analysis-shape");
        fs::path analysisDir;
        {
            local::MetadataStore store(row.databasePath);
            analysisDir = store.analysisDir();
            check(local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel).analysesAdded == 1,
                  "newer shape: kept by this build first");
        }
        const auto partFiles = [&]() {
            std::vector<std::string> files;
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(analysisDir, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_regular_file()) {
                    files.push_back(pathToUtf8(it->path()));
                }
            }
            std::sort(files.begin(), files.end());
            return files;
        };
        check(sqlExec(row.databasePath, "ALTER TABLE analysis_parts RENAME TO analysis_parts_v3; "
                                        "DROP INDEX analyses_by_track; "
                                        "ALTER TABLE analyses DROP COLUMN parts_not_kept; "
                                        "UPDATE beat_grid_tables_version SET version = 4;"),
              "newer shape: the tables as a newer Seabass might have them");
        const std::string schema = "SELECT type || ' ' || name FROM sqlite_master ORDER BY type, name";
        const std::string schemaBefore = sqlText(row.databasePath, schema);
        const std::string partsRows = "SELECT analysis_id, name, sha FROM analysis_parts_v3 ORDER BY analysis_id, name";
        const std::string partRowsBefore = sqlText(row.databasePath, partsRows);
        const std::vector<std::string> partsBefore = partFiles();
        // Another set than the one kept: its parts would be new files.
        std::string error;
        const auto other = local::readAnlzAnalysisForBackup(s.pioneer, local::AnalysisLibraryRekordbox,
                                                            pick.other.analysisFile, 0, &error, true, nullptr);
        require(other.has_value(), "newer shape: another set read: " + error);
        try {
            local::MetadataStore store(row.databasePath);
            check(store.analysisTablesFromNewerBuild(), "newer shape: seen as a newer Seabass's");
            if (other) {
                std::string said;
                try {
                    store.storeAnalysis(row.id, *other);
                } catch (const std::exception &e) {
                    said = e.what();
                }
                check(said.find("made by a newer Seabass") != std::string::npos,
                      "newer shape: keeping an analysis is refused (" + said + ")");
            }
            check(partFiles() == partsBefore, "newer shape: and no part file is written for it");
            int swept = -1;
            try {
                swept = store.sweepAnalysisParts(std::chrono::seconds(0));
            } catch (const std::exception &e) {
                check(false, std::string("newer shape: the sweep ran on the tables: ") + e.what());
            }
            check(swept == 0, "newer shape: the sweep takes nothing");
        } catch (const std::exception &e) {
            check(false, std::string("newer shape: the store does not open: ") + e.what());
        }
        check(sqlText(row.databasePath, schema) == schemaBefore,
              "newer shape: no table or index made on them (" + sqlText(row.databasePath, schema) + ")");
        check(sqlText(row.databasePath, partsRows) == partRowsBefore && !partRowsBefore.empty(),
              "newer shape: the parts' rows untouched");
        check(partFiles() == partsBefore, "newer shape: every part file still there, none added");
        check(sqlText(row.databasePath, "SELECT version FROM beat_grid_tables_version") == "4",
              "newer shape: still at 4");
    }
}

// What Restore Metadata offers where a file of the set on the stick does
// not read whole (#296): nothing, and it says so. Part of a .DAT would pass
// for another grid, part of an .EXT says nothing of its own.
#if SEABASS_HAS_RESTORE_OVER_CUES
// #453, plan test 5.
#include "metadata_analysis_restore_offer_cases.inc"
#endif

void restoreReadCases(const Stick &s, const TwoRows &pick)
{
    domain::Track track = pick.track;
    track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, pick.track.analysisFile, 120.0}};
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    const StoredRow row = storeTrack(s, track, "restore-read");
    local::MetadataStore store(row.databasePath);
    local::AnalysisBackupOptions options;
    options.detailedWaveforms = false;  // the record leaves the .EXT to the stick
    const auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    if (!require(summary.analysesAdded == 1, "restore read: the .DAT is kept")) {
        return;
    }
    // Which file, why, and what to do.
    const auto unreadable = [](const std::string &refusal, const std::string &extension) {
        return refusal.find("its ." + extension + " analysis file on the stick cannot be read (40 of its ") == 0
               && refusal.find("plug it in again and try once more") != std::string::npos;
    };
    const auto offer = [&]() { return local::AnalysisRestorePlanner(store, {track}, s.root).offerFor(track, row.id); };
    using Kind = domain::RestoreAnalysisOffer::Kind;
    const fs::path dat = anlzFile(s, pick.track.analysisFile, "DAT");
    const fs::path ext = anlzFile(s, pick.track.analysisFile, "EXT");
    const std::string datBytes = readFile(dat);
    const auto time = fs::last_write_time(dat);

    check(offer().kind == Kind::Nothing, "restore read: the .DAT as kept, nothing to offer");
    {
        const ReadStops stops(dat, 40);
        const auto now = offer();
        check(now.kind == Kind::Refused && unreadable(now.refusal, "DAT"),
              "restore read: a .DAT cut short as it is read is refused, got \"" + now.refusal + "\"");
    }
    // The .DAT gone: the kept one fills the gap beside the stick's .EXT,
    // whose grid is read to see that the two go together.
    fs::remove(dat);
    const auto whole = offer();
    // The anonymised library has no audio, and nothing goes back without.
    const bool audio = audioBytesOf(track) > 0;
    check(audio ? whole.kind == Kind::FillsAGap
                : whole.kind == Kind::Refused && whole.refusal == "its audio file is not on the stick",
          std::string("restore read: a .DAT gone is ") + (audio ? "a gap to fill" : "refused for the audio alone")
              + ", got \"" + whole.refusal + "\"");
    {
        const ReadStops stops(ext, 40);
        const auto now = offer();
        check(now.kind == Kind::Refused && unreadable(now.refusal, "EXT"),
              "restore read: an .EXT cut short as it is read is refused, got \"" + now.refusal + "\"");
    }
    replaceFile(dat, datBytes);
    fs::last_write_time(dat, time);
}

// Two files whose names differ only in how an accent is stored share one
// history in the backup (#475). Of the same size, the backup cannot tell
// whose analysis it has: nothing is offered to either.
void restoreTwinFileCases(const Stick &s, const TwoRows &pick)
{
    const fs::path folder = s.root / "Contents" / "Twins";
    const fs::path composed = folder / pathFromUtf8("Song\xC3\xA9.mp3");
    const fs::path decomposed = folder / pathFromUtf8("Songe\xCC\x81.mp3");
    fs::create_directories(folder);
    replaceFile(composed, "the same song");
    if (fs::exists(decomposed)) {
        std::cout << "restore twins: SKIPPED on a disk that takes both forms of an accent for one name" << std::endl;
        return;
    }
    replaceFile(decomposed, "the same song");
    domain::Track track = pick.track;
    track.filePath = pathToUtf8(composed);
    track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, pick.track.analysisFile, 120.0}};
    domain::Track twin = track;
    twin.filePath = pathToUtf8(decomposed);
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    const StoredRow row = storeTrack(s, track, "restore-twins");
    local::MetadataStore store(row.databasePath);
    local::AnalysisBackupOptions options;
    options.detailedWaveforms = false;  // the record leaves the .EXT to the stick
    const auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    if (!require(summary.analysesAdded == 1, "restore twins: the analysis is kept")) {
        return;
    }
    const auto offerAmong = [&](const std::vector<domain::Track> &onStick, const domain::Track &wanted) {
        return local::AnalysisRestorePlanner(store, onStick, s.root).offerFor(wanted, row.id);
    };
    using Kind = domain::RestoreAnalysisOffer::Kind;
    const fs::path dat = anlzFile(s, pick.track.analysisFile, "DAT");
    const std::string datBytes = readFile(dat);
    const auto time = fs::last_write_time(dat);
    fs::remove(dat);

    check(offerAmong({track}, track).kind == Kind::FillsAGap, "restore twins: a file alone gets its analysis back");
    for (const domain::Track &wanted : {track, twin}) {
        const auto now = offerAmong({track, twin}, wanted);
        check(now.kind == Kind::Refused && now.refusal.find("two files of this name and size") != std::string::npos,
              "restore twins: beside another of the same size it is left alone, got \"" + now.refusal + "\"");
    }
    replaceFile(decomposed, "another song, and longer");
    check(offerAmong({track, twin}, track).kind == Kind::FillsAGap,
          "restore twins: beside one of another size the backup is its own");
    check(offerAmong({track, twin}, twin).kind == Kind::Refused, "restore twins: and not the other's");

    replaceFile(dat, datBytes);
    fs::last_write_time(dat, time);
}

// backUpAnalyses(): a track whose OneLibrary row names other analysis
// files than its export.pdb row gets a record of each; a second run skips
// them; a changed file is read again; the detailed waveforms switched off.
void runCases(const Stick &s, const TwoRows &pick)
{
    domain::Track track = pick.track;
    track.catalogRows = {{local::AnalysisLibraryRekordbox, track.sourceId, {}, pick.track.analysisFile, 120.0},
                         {local::AnalysisLibraryOneLibrary, "1", {}, pick.other.analysisFile, 121.0}};
    application::NullProgressReporter progress;
    application::CancellationToken cancel;
    const StoredRow row = storeTrack(s, track, "run");
    local::MetadataStore store(row.databasePath);
    local::AnalysisBackupOptions options;
    auto summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    check(summary.analysesRead == 2 && summary.analysesAdded == 2 && summary.unreadable == 0,
          "run: both libraries read and kept, " + std::to_string(summary.analysesRead));
    const auto rekordbox = store.analysisFor(row.id, local::AnalysisLibraryRekordbox);
    const auto oneLibrary = store.analysisFor(row.id, local::AnalysisLibraryOneLibrary);
    check(rekordbox.status == found() && setOf(rekordbox.analysis) == setOnStick(s, pick.track.analysisFile)
              && rekordbox.analysis.rowTempo == 12000,
          "run: export.pdb's row's files and tempo");
    check(oneLibrary.status == found() && setOf(oneLibrary.analysis) == setOnStick(s, pick.other.analysisFile)
              && oneLibrary.analysis.rowTempo == 12100,
          "run: exportLibrary.db's row's own files and tempo");
    check(rekordbox.analysis.audioBytes == audioBytesOf(track), "run: the audio's size on disk");

    summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    check(summary.analysesUnchanged == 2 && summary.analysesRead == 0 && summary.analysesAdded == 0
              && summary.tracksToKeep == 0,
          "run: a second run reads nothing that did not change");
    local::AnalysisBackupOptions counting = options;
    counting.countOnly = true;
    summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, counting, progress, cancel);
    check(summary.tracksToKeep == 0, "run: and a count finds nothing to keep");
    // The .EXT touched since: read again, no new record.
    const fs::path ext0 = anlzFile(s, pick.track.analysisFile, "EXT");
    ownCopy(ext0);
    fs::last_write_time(ext0, fs::last_write_time(ext0) + std::chrono::seconds(10));
    summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    check(summary.analysesRead == 1 && summary.analysesUnchanged == 1 && summary.analysesAdded == 0,
          "run: an .EXT touched since is read again, and is no new record");
    // 5 (third review). The time is compared exactly: an .EXT rewritten at
    // the same size a second later is another .EXT, read again.
    fs::last_write_time(ext0, fs::last_write_time(ext0) + std::chrono::seconds(1));
    summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    check(summary.analysesRead == 1 && summary.analysesUnchanged == 1,
          "run: an .EXT a second newer than the last run's is read again (" + std::to_string(summary.analysesUnchanged)
              + " unchanged, " + std::to_string(summary.analysesRead) + " read)");
    summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    check(summary.analysesUnchanged == 2 && summary.analysesRead == 0, "run: and the next run skips it");
    // 5b. The .DAT is read every run: one touched but the same is not read
    // again; one changed at the same size and time (a player without a
    // clock) is.
    const fs::path dat = anlzFile(s, pick.track.analysisFile, "DAT");
    ownCopy(dat);
    fs::last_write_time(dat, fs::last_write_time(dat) + std::chrono::seconds(10));
    summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    check(summary.analysesUnchanged == 2 && summary.analysesRead == 0,
          "run: a .DAT touched but the same is not read again");
    {
        const std::string datBefore = readFile(dat);
        const auto time = fs::last_write_time(dat);
        std::string changed = datBefore;
        changed[changed.size() - 1] = static_cast<char>(changed[changed.size() - 1] ^ 0x01);
        replaceFile(dat, changed);
        fs::last_write_time(dat, time);
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, counting, progress, cancel);
        check(summary.tracksToKeep == 1, "run: a .DAT changed at the same size and time is counted to keep");
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
        check(summary.analysesRead == 1 && summary.analysesAdded == 1,
              "run: and read again, a record of its own (" + std::to_string(summary.analysesRead) + " read, "
                  + std::to_string(summary.analysesAdded) + " added)");
        replaceFile(dat, datBefore);
        fs::last_write_time(dat, time);
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
    }
    // #296. A .DAT that does not read whole has no fingerprint: it is not
    // the kept one, nor the one just read.
    {
        const StoredRow fresh = storeTrack(s, track, "run-cut-short");
        local::MetadataStore freshStore(fresh.databasePath);
        {
            const ReadStops stops(dat, 40);
            summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
            check(summary.analysesUnchanged == 1 && summary.analysesAdded == 0 && summary.unreadable == 1
                      && !summary.problems.empty(),
                  "run: a .DAT cut short as it is read does not pass for the kept one ("
                      + std::to_string(summary.analysesUnchanged) + " unchanged, " + std::to_string(summary.unreadable)
                      + " unreadable)");
        }
        // Cut short only when it is checked once more after the set was read.
        {
            std::optional<ReadStops> stops;
            local::AnalysisBackupOptions late = options;
            late.afterSetRead = [&](const std::string &analyzePath) {
                if (analyzePath == pick.track.analysisFile) {
                    stops.emplace(dat, 40);
                }
            };
            summary = local::backUpAnalyses(freshStore, {track}, {fresh.id}, s.root, late, progress, cancel);
            check(summary.unreadable == 1 && summary.changedWhileRead == 0 && summary.analysesAdded == 1
                      && summary.problems.size() == 1
                      && summary.problems.front().find("could not be read again to check it (40 of its ")
                             != std::string::npos,
                  "run: nor is a set kept whose .DAT cannot be checked whole, and it is not called changed ("
                      + std::to_string(summary.analysesAdded) + " added, " + std::to_string(summary.unreadable)
                      + " unreadable, " + std::to_string(summary.changedWhileRead) + " changed)");
        }
        // One that grows while its fingerprint is taken.
        const std::string datBefore = readFile(dat);
        const auto time = fs::last_write_time(dat);
        infrastructure::readStopsAtForTesting() = [&](const std::string &read) -> std::optional<std::size_t> {
            std::error_code ec;
            if (fs::equivalent(seabass::pathFromUtf8(read), dat, ec)) {
                std::ofstream(dat, std::ios::binary | std::ios::app) << "more";
            }
            return std::nullopt;
        };
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
        infrastructure::readStopsAtForTesting() = nullptr;
        check(summary.analysesUnchanged == 1 && summary.analysesAdded == 0,
              "run: a .DAT that grows as it is read does not pass for the kept one ("
                  + std::to_string(summary.analysesUnchanged) + " unchanged)");
        replaceFile(dat, datBefore);
        fs::last_write_time(dat, time);
        summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
        check(summary.analysesUnchanged == 2 && summary.analysesAdded == 0, "run: read whole again, it is the kept one");
        summary = local::backUpAnalyses(freshStore, {track}, {fresh.id}, s.root, options, progress, cancel);
        check(summary.analysesUnchanged == 1 && summary.analysesAdded == 1, "run: and the set left out is kept");
    }
    // 5a. A part of the newest record gone from disk: read again and kept
    // anew, and said.
    {
        const std::string sha =
            infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(readFile(anlzFile(s, pick.track.analysisFile, "EXT"))));
        const fs::path part = store.analysisDir() / sha.substr(0, 2) / (sha + ".z");
        if (require(fs::exists(part), "run: the .EXT's part is on disk")) {
            fs::remove(part);
            summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
            check(summary.recordsDamaged == 1 && summary.analysesRead == 1 && fs::exists(part)
                      && !summary.problems.empty(),
                  "run: a record with a part gone is read again, the part written again, and named ("
                      + std::to_string(summary.recordsDamaged) + " damaged)");
            check(store.analysisFor(row.id, local::AnalysisLibraryRekordbox).status == found(),
                  "run: and reads whole again");
            // Cut short: the part's file another size than written.
            const std::string whole = readFile(part);
            replaceFile(part, whole.substr(0, whole.size() / 2));
            summary = local::backUpAnalyses(store, {track}, {row.id}, s.root, options, progress, cancel);
            check(summary.recordsDamaged == 1 && readFile(part) == whole, "run: a part cut short is written again");
        }
    }

    const StoredRow off = storeTrack(s, track, "run-off");
    local::MetadataStore offStore(off.databasePath);
    options.detailedWaveforms = false;
    summary = local::backUpAnalyses(offStore, {track}, {off.id}, s.root, options, progress, cancel);
    const auto datOnly = offStore.analysisFor(off.id, local::AnalysisLibraryRekordbox);
    check(datOnly.status == found() && datOnly.analysis.anlzFiles.size() == 1 && datOnly.analysis.anlzFiles.count("DAT")
              && datOnly.analysis.partsNotKept == std::vector<std::string>{"EXT", "2EX"},
          "run: the detailed waveforms switched off keep the .DAT alone, and the record says so");
    summary = local::backUpAnalyses(offStore, {track}, {off.id}, s.root, options, progress, cancel);
    check(summary.analysesUnchanged == 2 && summary.analysesRead == 0,
          "run: and a second run with them off skips what did not change");
    // Turned off over records that have them: nothing to keep again. Turned
    // on over one that has not: kept.
    {
        const StoredRow on = storeTrack(s, track, "run-on-off");
        local::MetadataStore store2(on.databasePath);
        local::AnalysisBackupOptions with;
        local::AnalysisBackupOptions without;
        without.detailedWaveforms = false;
        local::backUpAnalyses(store2, {track}, {on.id}, s.root, with, progress, cancel);
        summary = local::backUpAnalyses(store2, {track}, {on.id}, s.root, without, progress, cancel);
        check(summary.analysesUnchanged == 2 && summary.analysesRead == 0,
              "run: the detailed waveforms turned off over a record with them: nothing to keep again ("
                  + std::to_string(summary.analysesRead) + " read)");
        summary = local::backUpAnalyses(offStore, {track}, {off.id}, s.root, with, progress, cancel);
        check(summary.analysesAdded == 2, "run: turned on over a record without them: kept");
        // The cost, for tracks not stored yet too; two rows of one set once.
        with.countOnly = true;
        without.countOnly = true;
        domain::Track twice = track;
        twice.catalogRows.push_back(twice.catalogRows.front());
        std::uint64_t bytes = 0;
        for (const std::string &set : {pick.track.analysisFile, pick.other.analysisFile}) {
            for (const char *extension : {"EXT", "2EX"}) {
                std::error_code sizeEc;
                const auto size = fs::file_size(anlzFile(s, set, extension), sizeEc);
                bytes += sizeEc ? 0 : size;
            }
        }
        for (const auto &one : {with, without}) {
            summary = local::backUpAnalyses(store2, {twice}, {0}, s.root, one, progress, cancel);
            check(bytes > 0 && summary.detailedBytesOnStick == bytes,
                  "run: what the detailed waveforms take on the stick ("
                      + std::to_string(summary.detailedBytesOnStick) + " of " + std::to_string(bytes) + ")");
        }
    }
    options.analyses = false;
    summary = local::backUpAnalyses(offStore, {track}, {off.id}, s.root, options, progress, cancel);
    check(summary.analysesRead == 0 && summary.tracks == 0, "run: the analyses switched off read nothing");

    // 12. A damaged .EXT: the .DAT is still kept, the .EXT named.
    const fs::path ext = anlzFile(s, pick.track.analysisFile, "EXT");
    const std::string extBytes = readFile(ext);
    replaceFile(ext, "not an analysis file");
    std::vector<std::string> leftOut;
    std::string error;
    const auto read = local::readAnlzAnalysisForBackup(s.pioneer, "rekordbox", pick.track.analysisFile, 0, &error, true,
                                                       &leftOut);
    check(read && read->anlzFiles.count("DAT") && !read->anlzFiles.count("EXT") && leftOut.size() == 1
              && read->partsNotKept == std::vector<std::string>{"EXT"},
          "run: a damaged .EXT is left out and named, the .DAT kept, the record saying so");
    // 11. An .EXT over the part limit: refused at the backup, named.
    {
        std::error_code ec;
        fs::remove(ext, ec);
        { std::ofstream(ext, std::ios::binary); }
        fs::resize_file(ext, local::AnalysisPartLimit + 1, ec);
        leftOut.clear();
        const auto big = local::readAnlzAnalysisForBackup(s.pioneer, "rekordbox", pick.track.analysisFile, 0, &error,
                                                          true, &leftOut);
        check(!ec && big && !big->anlzFiles.count("EXT") && leftOut.size() == 1
                  && leftOut[0].find("more than") != std::string::npos,
              "run: an .EXT over the part limit is not kept, and named (" + (leftOut.empty() ? error : leftOut[0]) + ")");
    }
    replaceFile(ext, extBytes);
}

void anlzLibraryCases(const fs::path &fixture, const std::string &library)
{
    const std::string name = "seabass_149_" + library;
    const Stick s = makeStick(fixture, name);
    std::vector<domain::Track> rows;
    if (library == local::AnalysisLibraryRekordbox) {
        infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(s.pioneer));
        rows = rowsOf(reader);
    } else {
        infrastructure::onelibrary::OneLibraryReader reader(pathToUtf8(s.pioneer));
        rows = rowsOf(reader);
    }
    const auto pick = twoAnalysedRows(s, rows);
    if (!require(pick.has_value(), library + ": the fixture has two analysed rows with different grids")) {
        return;
    }
    const domain::Track &track = pick->track;
    const std::string &analyzePath = track.analysisFile;
    const AnlzState original = anlzStateOnStick(s, analyzePath);
    std::cout << library << ": track " << track.sourceId << " (" << analyzePath << "), " << original.beats.size()
              << " beats, " << original.overview.size() << " overview columns, " << original.detail.columns.size()
              << " detail columns, files";
    for (const auto &[extension, bytes] : original.bytes) {
        std::cout << " " << extension << " " << bytes.size();
    }
    std::cout << std::endl;

    // 1. Backup.
    const StoredRow row = storeTrack(s, track, library);
    if (!require(row.id != 0, library + ": the track is stored")) {
        return;
    }
    std::string error;
    const auto read = local::readAnlzAnalysisForBackup(s.pioneer, library, analyzePath, audioBytesOf(track), &error);
    if (!require(read.has_value(), library + ": the analysis is read off the stick: " + error)) {
        return;
    }
    check(read->library == library, library + ": the analysis says which library it is");
    check(read->anlzFiles == original.bytes, library + ": every analysis file read, byte for byte");
    fs::path analysisDir;
    {
        local::MetadataStore store(row.databasePath);
        analysisDir = store.analysisDir();
        const auto intake = store.storeAnalysis(row.id, *read);
        check(intake.added, library + ": the analysis is kept");
        check(intake.filesAdded == static_cast<int>(original.bytes.size()),
              library + ": one file kept per analysis file, " + std::to_string(intake.filesAdded));
    }
    const int filesKept = filesUnder(analysisDir);
    check(filesKept == static_cast<int>(original.bytes.size()), library + ": the files are in the analysis folder");
    {
        local::MetadataStore store(row.databasePath);
        const auto again = store.storeAnalysis(row.id, *read);
        check(!again.added && again.filesAdded == 0, library + ": keeping it again adds nothing");
        check(filesUnder(analysisDir) == filesKept, library + ": and writes no file");
    }
    std::optional<local::BackedUpAnalysis> kept;
    {
        local::MetadataStore store(row.databasePath);
        const auto lookup = store.analysisFor(row.id, library);
        if (lookup.status == found()) {
            kept = lookup.analysis;
        }
    }
    if (!require(kept.has_value(), library + ": a store opened afresh gives the analysis back")) {
        return;
    }
    if (detailedRequired) {
        check(!original.detail.columns.empty(), library + ": the fixture's track has a detailed waveform");
    }
    check(*kept == *read, library + ": as it was read");
    const AnlzState fromBackup = anlzStateOfBackup(*kept, analyzePath);
    check(sameBeats(fromBackup.beats, original.beats), library + ": the kept grid is the stick's");
    check(sameColumns(fromBackup.overview, original.overview), library + ": the kept overview is the stick's");
    check(sameColumns(fromBackup.detail.columns, original.detail.columns),
          library + ": the kept detailed waveform is the stick's");
    {
        local::MetadataStore store(row.databasePath);
        check(store.analysisFor(row.id, library == "rekordbox" ? "engine" : "rekordbox").status
                  == local::MetadataStore::AnalysisLookup::Status::None,
              library + ": nothing kept for another library");
    }

    // 2. Round trip: replaced as Analyse again replaces it, put back.
    replaceAnlzAnalysis(s, analyzePath, pick->other.analysisFile);
    const AnlzState replaced = anlzStateOnStick(s, analyzePath);
    if (!require(!sameBeats(replaced.beats, original.beats), library + ": the stick's grid was replaced")) {
        return;
    }
    check(replaced.cueLists == original.cueLists, library + ": the replacement left the cue lists alone");
    const bool putBack = local::writeBackAnlzAnalysis(s.pioneer, analyzePath, *kept, &error);
    if (!require(putBack, library + ": the analysis is put back: " + error)) {
        return;
    }
    const AnlzState restored = anlzStateOnStick(s, analyzePath);
    check(sameBeats(restored.beats, original.beats), library + ": the grid is the original's again");
    check(sameColumns(restored.overview, original.overview), library + ": the overview is the original's again");
    check(sameColumns(restored.detail.columns, original.detail.columns),
          library + ": the detailed waveform is the original's again");
    check(restored.cueLists == original.cueLists, library + ": the cue lists are the stick's");
    check(restored.bytes == original.bytes, library + ": every file byte for byte the original");

    // 3. The files gone altogether, put back whole.
    if (library == local::AnalysisLibraryRekordbox) {
        for (const char *extension : AnlzExtensions) {
            fs::remove(anlzFile(s, analyzePath, extension));
        }
        check(anlzStateOnStick(s, analyzePath).beats.empty(), library + ": the files are gone");
        const bool putBackWhole = local::writeBackAnlzAnalysis(s.pioneer, analyzePath, *kept, &error);
        if (require(putBackWhole, library + ": the analysis is put back where there was none: " + error)) {
            const AnlzState whole = anlzStateOnStick(s, analyzePath);
            check(whole.bytes == original.bytes, library + ": every file as it was kept");
            check(sameBeats(whole.beats, original.beats), library + ": with the original grid");
        }
    }

    // 4. A second, different analysis of the track kept beside the first.
    replaceAnlzAnalysis(s, analyzePath, pick->other.analysisFile);
    const auto second = local::readAnlzAnalysisForBackup(s.pioneer, library, analyzePath, audioBytesOf(track), &error);
    if (require(second.has_value() && !(*second == *kept), library + ": a different analysis read")) {
        local::MetadataStore store(row.databasePath);
        check(store.storeAnalysis(row.id, *second).added, library + ": the second analysis is kept");
        const auto newest = store.analysisFor(row.id, library);
        check(newest.status == found() && newest.analysis == *second, library + ": the store gives the newer one back");
        const auto history = store.analysisHistory(row.id, library);
        check(history.size() == 2 && history[1].status == found() && history[1].analysis == *kept,
              library + ": and still holds the first");
    }
    // Back to the original for what follows.
    check(local::writeBackAnlzAnalysis(s.pioneer, analyzePath, *kept, &error), library + ": back again: " + error);

    {
        domain::Track marked = track;
        marked.catalogRows = {{library, track.sourceId, {}, analyzePath, 120.0}};
        markCases(s, marked, library,
                  infrastructure::rekordbox::pqtzGridFingerprint(AnlzFile::fromBytes(kept->anlzFiles.at("DAT"), "")));
    }
    reviewAnlzCases(s, library, *pick, row, *kept);
    if (library == local::AnalysisLibraryRekordbox) {
        historyCases(s, track, *kept);
        partTimeCases(s, track, *kept);
        partFolderCases(s, track, *kept);
        engine1xCases(s, track);
        storeCases(s, track, *kept);
        restoreReadCases(s, *pick);
        restoreTwinFileCases(s, *pick);
#if SEABASS_HAS_RESTORE_OVER_CUES
        if (detailedRequired) {
            restoreOverCuesOfferCases(s, *pick);
        }
#endif
        runCases(s, *pick);
        thirdReviewRunCases(s, *pick);
    }
}

// ---- Engine ---------------------------------------------------------------

std::string engineDatabase(const Stick &s)
{
    return pathToUtf8(s.engine / "Database2" / "m.db");
}

struct EngineState
{
    domain::TrackAnalysis analysis;
    application::EngineAnalysisColumns columns;
};

EngineState engineStateOnStick(const Stick &s, std::int64_t id)
{
    EngineState state;
    state.analysis = infrastructure::engine::readTrackAnalysis(pathToUtf8(s.engine), std::to_string(id));
    std::string error;
    const auto row = infrastructure::engine::readEngineAnalysisRow(engineDatabase(s), id, &error);
    if (row) {
        state.columns = row->columns;
        state.columns.overviewFileRelativePath =
            infrastructure::engine::engineOverviewFileRelativePath(row->libraryUuid, id);
        state.columns.overviewFile = infrastructure::engine::readEngineOverviewFile(
            pathToUtf8(s.engine), state.columns.overviewFileRelativePath);
    }
    return state;
}

void reviewEngineCases(const Stick &s, std::int64_t id, std::int64_t otherId, const local::BackedUpAnalysis &kept,
                       const EngineState &original, const StoredRow &row)
{
    std::string error;
    const fs::path db = pathFromUtf8(engineDatabase(s));
    // 16. Onto another row: its own overview place.
    {
        const EngineState before = engineStateOnStick(s, otherId);
        const bool back = local::writeBackEngineAnalysis(s.engine, otherId, kept, &error);
        if (require(back, "engine: put back onto another row: " + error)) {
            const EngineState after = engineStateOnStick(s, otherId);
            check(after.columns.beatData == kept.engineColumns->beatData
                      && after.columns.overviewFile == kept.engineColumns->overviewFile
                      && after.columns.overviewFileRelativePath.find("/" + std::to_string(otherId) + ".rgb")
                             != std::string::npos,
                  "engine: the other row has the grid, and the overview file at its own place");
            check(engineStateOnStick(s, id).columns == original.columns, "engine: the first row is untouched");
        }
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(db), otherId, before.columns, &error),
              "engine: the other row as it was");
        replaceFile(s.engine / pathFromUtf8(before.columns.overviewFileRelativePath), *before.columns.overviewFile);
    }
    // 16. The overview file deleted on the stick: put back.
    {
        fs::remove(s.engine / pathFromUtf8(original.columns.overviewFileRelativePath));
        const bool back = local::writeBackEngineAnalysis(s.engine, id, kept, &error);
        check(back && engineStateOnStick(s, id).columns == original.columns,
              "engine: an overview file gone from the stick is put back " + error);
    }
    // 5/D. The backup has no overview file and the stick has one: refused.
    {
        local::BackedUpAnalysis none = kept;
        none.engineColumns->overviewFile.reset();
        const EngineState other = engineStateOnStick(s, otherId);
        check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(db), id, other.columns, &error), "engine: row replaced");
        const EngineState before = engineStateOnStick(s, id);
        const bool back = local::writeBackEngineAnalysis(s.engine, id, none, &error);
        check(!back && engineStateOnStick(s, id).columns == before.columns,
              "engine: a backup without the stick's overview file is refused, nothing written (" + error + ")");
        check(local::writeBackEngineAnalysis(s.engine, id, kept, &error), "engine: back again " + error);
    }
    // 2. The rekordbox-import mark is kept with the record, and decides.
    {
        check(sqlExec(db, "UPDATE PerformanceData SET thirdPartySourceId = 1 WHERE trackId = " + std::to_string(id)),
              "engine: the row marked as Engine's rekordbox import leaves it");
        const auto marked = local::readEngineAnalysisForBackup(s.engine, id, kept.audioBytes, &error);
        check(marked && marked->engineOnRekordboxTimeline, "engine: the mark is read with the analysis " + error);
        if (marked) {
            local::MetadataStore store(row.databasePath);
            check(store.storeAnalysis(row.id, *marked).added, "engine: a marked analysis is a record of its own");
            const auto lookup = store.analysisFor(row.id, local::AnalysisLibraryEngine);
            check(lookup.status == found() && lookup.analysis.engineOnRekordboxTimeline,
                  "engine: and comes back marked");
            // The player has loaded the row since (the mark gone): the grid
            // goes on as kept (a marked row's beatData is on Engine's
            // timeline already), the shift not asked for.
            const EngineState other = engineStateOnStick(s, otherId);
            check(sqlExec(db, "UPDATE PerformanceData SET thirdPartySourceId = NULL WHERE trackId = " + std::to_string(id)),
                  "engine: the mark taken off");
            check(infrastructure::engine::writeEngineAnalysisColumns(pathToUtf8(db), id, other.columns, &error), "engine: replaced");
            const bool back = local::writeBackEngineAnalysis(s.engine, id, lookup.analysis, &error);
            check(back && engineStateOnStick(s, id).columns.beatData == kept.engineColumns->beatData,
                  "engine: a grid kept from a marked row goes onto an unmarked one as kept, not moved " + error);
        }
    }
}

void engineCases(const fs::path &fixture)
{
    const Stick s = makeStick(fixture, "seabass_149_engine");
    infrastructure::engine::LibdjinteropEngineReader reader(pathToUtf8(s.engine));
    const auto rows = rowsOf(reader);
    std::optional<domain::Track> track;
    std::int64_t id = 0, otherId = 0;
    EngineState original;
    for (const auto &row : rows) {
        // One the store files: a streaming service's track names no file.
        if (row.title.empty() || !row.streamingSource.empty()) {
            continue;
        }
        const std::int64_t rowId = std::stoll(row.sourceId);
        // Rows on Engine's own timeline: the mark of Engine's rekordbox
        // import is set by the cases that ask about it.
        if (sqlText(engineDatabase(s), "SELECT quote(thirdPartySourceId) FROM PerformanceData WHERE trackId = "
                                           + std::to_string(rowId))
            != "NULL") {
            continue;
        }
        const EngineState state = engineStateOnStick(s, rowId);
        if (state.analysis.beats.size() < 8 || state.analysis.waveform.empty() || !state.columns.overviewFile) {
            continue;
        }
        if (!track) {
            track = row;
            id = rowId;
            original = state;
        } else if (!sameBeats(state.analysis.beats, original.analysis.beats)) {
            otherId = rowId;
            break;
        }
    }
    if (!require(track && otherId != 0, "engine: the fixture has two analysed rows with different grids")) {
        return;
    }
    std::cout << "engine: row " << id << ", " << original.analysis.beats.size() << " beats, "
              << original.analysis.waveform.size() << " overview columns, overview file "
              << original.columns.overviewFile->size() << " bytes" << std::endl;

    // 1. Backup.
    const StoredRow row = storeTrack(s, *track, "engine");
    if (!require(row.id != 0, "engine: the track is stored")) {
        return;
    }
    std::string error;
    const auto read = local::readEngineAnalysisForBackup(s.engine, id, audioBytesOf(*track), &error);
    if (!require(read.has_value() && read->engineColumns.has_value(),
                 "engine: the analysis is read off the stick: " + error)) {
        return;
    }
    check(read->library == local::AnalysisLibraryEngine, "engine: the analysis says which library it is");
    // #467: the same read on an m.db in WAL mode, from a copy: the same
    // analysis, and nothing left beside the stick's m.db (a -wal or -shm
    // there makes the catalog stamp say the library changed).
    {
        const fs::path mdb = pathFromUtf8(engineDatabase(s));
        const auto beside = [&mdb]() {
            std::string found;
            for (const char *suffix : {"-wal", "-shm", "-journal"}) {
                std::error_code ec;
                if (fs::exists(pathFromUtf8(pathToUtf8(mdb) + suffix), ec)) {
                    found += std::string(" m.db") + suffix;
                }
            }
            return found;
        };
        check(sqlExec(mdb, "PRAGMA journal_mode=WAL;") && beside().empty(),
              "engine wal: the m.db is in WAL mode, nothing beside it");
        std::string walError;
        const auto walRead = local::readEngineAnalysisForBackup(s.engine, id, audioBytesOf(*track), &walError);
        check(walRead && walRead->engineColumns && *walRead->engineColumns == *read->engineColumns
                  && walRead->engineOnRekordboxTimeline == read->engineOnRekordboxTimeline,
              "engine wal: the same analysis read from the copy: " + walError);
        check(beside().empty(), "engine wal: nothing beside m.db after the read:" + beside());
        check(sqlExec(mdb, "PRAGMA journal_mode=DELETE;") && beside().empty(),
              "engine wal: the m.db back out of WAL mode");
    }
    application::EngineAnalysisColumns originalKept = original.columns;
    originalKept.overviewFileRelativePath.clear();
    check(*read->engineColumns == originalKept,
          "engine: the columns and the overview file as stored, the row's place for the file not kept");
    {
        local::MetadataStore store(row.databasePath);
        const auto intake = store.storeAnalysis(row.id, *read);
        check(intake.added && intake.filesAdded == 1, "engine: the analysis is kept, as one file");
        check(!store.storeAnalysis(row.id, *read).added, "engine: keeping it again adds nothing");
    }
    std::optional<local::BackedUpAnalysis> kept;
    {
        local::MetadataStore store(row.databasePath);
        const auto lookup = store.analysisFor(row.id, local::AnalysisLibraryEngine);
        if (lookup.status == found()) {
            kept = lookup.analysis;
        }
    }
    if (!require(kept.has_value() && kept->engineColumns.has_value(),
                 "engine: a store opened afresh gives the analysis back")) {
        return;
    }
    check(*kept == *read, "engine: as it was read");
    // Against the reader's grid (readBeatGrid(), through readTrackAnalysis()),
    // not the same decoder twice: it fits the grid to the row's
    // Track.length, which is not part of the analysis, so the two are
    // compared as far as both go.
    const auto keptGrid = infrastructure::engine::beatGridOfColumns(*kept->engineColumns).beats;
    const auto &readerGrid = original.analysis.beats;
    const std::size_t prefix = std::min(keptGrid.size(), readerGrid.size());
    const bool prefixSame = prefix >= 8 && sameBeats(std::vector<domain::Beat>(keptGrid.begin(), keptGrid.begin() + prefix),
                                         std::vector<domain::Beat>(readerGrid.begin(), readerGrid.begin() + prefix));
    check(prefixSame, "engine: the kept grid is the reader's grid of the stick, as far as it goes (kept "
                          + std::to_string(keptGrid.size()) + " beats, reader " + std::to_string(readerGrid.size())
                          + (prefix ? ", first " + std::to_string(keptGrid[0].timeMs) + " / "
                                          + std::to_string(readerGrid[0].timeMs) + " ms" : std::string())
                          + ")");

    // 2. Round trip: another row's analysis put on the row, then ours back.
    const EngineState other = engineStateOnStick(s, otherId);
    const bool replacedRow = infrastructure::engine::writeEngineAnalysisColumns(engineDatabase(s), id, other.columns, &error);
    if (!require(replacedRow, "engine: another row's analysis written over the row: " + error)) {
        return;
    }
    replaceFile(s.engine / pathFromUtf8(original.columns.overviewFileRelativePath), *other.columns.overviewFile);
    const EngineState replaced = engineStateOnStick(s, id);
    if (!require(!sameBeats(replaced.analysis.beats, original.analysis.beats), "engine: the row's grid was replaced")) {
        return;
    }
    const bool putBack = local::writeBackEngineAnalysis(s.engine, id, *kept, &error);
    if (!require(putBack, "engine: the analysis is put back: " + error)) {
        return;
    }
    const EngineState restored = engineStateOnStick(s, id);
    check(sameBeats(restored.analysis.beats, original.analysis.beats), "engine: the grid is the original's again");
    check(sameColumns(restored.analysis.waveform, original.analysis.waveform),
          "engine: the overview is the original's again");
    check(restored.columns == original.columns, "engine: the columns and the overview file byte for byte");

    reviewEngineCases(s, id, otherId, *kept, original, row);

    // 10 (second review). A run skips an Engine row whose columns, mark and
    // overview file are as kept; one changed is read again.
    {
        check(local::writeBackEngineAnalysis(s.engine, id, *kept, &error), "engine run: the row as kept " + error);
        check(sqlExec(engineDatabase(s), "UPDATE PerformanceData SET thirdPartySourceId = NULL WHERE trackId = "
                                             + std::to_string(id)),
              "engine run: unmarked");
        domain::Track engineTrack = *track;
        engineTrack.catalogRows = {{local::AnalysisLibraryEngine, std::to_string(id), {}, {}, 0.0}};
        const StoredRow runRow = storeTrack(s, engineTrack, "engine-run");
        local::MetadataStore store(runRow.databasePath);
        application::NullProgressReporter progress;
        application::CancellationToken cancel;
        local::AnalysisBackupOptions options;
        auto summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, options, progress, cancel);
        check(summary.analysesRead == 1 && summary.analysesAdded == 1, "engine run: read and kept");
        summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, options, progress, cancel);
        check(summary.analysesUnchanged == 1 && summary.analysesRead == 0, "engine run: a second run skips the row");
        check(sqlExec(engineDatabase(s), "UPDATE Track SET bpm = 133 WHERE id = " + std::to_string(id)),
              "engine run: a column changed");
        summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, options, progress, cancel);
        check(summary.analysesRead == 1 && summary.analysesAdded == 1, "engine run: a changed row is read again");
        const fs::path overview = s.engine / pathFromUtf8(original.columns.overviewFileRelativePath);
        ownCopy(overview);
        fs::last_write_time(overview, fs::last_write_time(overview) + std::chrono::seconds(10));
        summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, options, progress, cancel);
        check(summary.analysesRead == 1 && summary.analysesAdded == 0,
              "engine run: an overview file touched is read again, and is no new record");

        // N6b (fourth review). A row a save rewrites while the run reads
        // it: checked again after the read, not kept as read, named, and
        // kept on the next run.
        local::AnalysisBackupOptions racing = options;
        racing.afterSetRead = [&](const std::string &) {
            sqlExec(engineDatabase(s), "UPDATE Track SET bpm = 134 WHERE id = " + std::to_string(id));
        };
        check(sqlExec(engineDatabase(s), "UPDATE Track SET bpm = 135 WHERE id = " + std::to_string(id)),
              "engine run: a column changed again");
        summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, racing, progress, cancel);
        check(summary.changedWhileRead == 1 && summary.analysesAdded == 0 && !summary.problems.empty()
                  && summary.problems.back().find("while it was read") != std::string::npos,
              "engine run: a row changed while it was read is not kept (" + std::to_string(summary.changedWhileRead)
                  + " changed, " + std::to_string(summary.analysesAdded) + " added)");
        summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, options, progress, cancel);
        check(summary.changedWhileRead == 0 && summary.analysesAdded == 1,
              "engine run: and is kept on the next run");
        // N6b on an m.db in WAL mode (#467): the run reads it from a copy,
        // and the check after the read still sees the save, from a copy
        // taken again. Nothing is left beside m.db.
        {
            const fs::path mdb = pathFromUtf8(engineDatabase(s));
            const auto beside = [&mdb]() {
                std::string found;
                for (const char *suffix : {"-wal", "-shm", "-journal"}) {
                    std::error_code ec;
                    if (fs::exists(pathFromUtf8(pathToUtf8(mdb) + suffix), ec)) {
                        found += std::string(" m.db") + suffix;
                    }
                }
                return found;
            };
            check(sqlExec(mdb, "PRAGMA journal_mode=WAL;") && beside().empty(),
                  "engine wal run: the m.db is in WAL mode, nothing beside it");
            check(sqlExec(mdb, "UPDATE Track SET bpm = 136 WHERE id = " + std::to_string(id)),
                  "engine wal run: a column changed");
            local::AnalysisBackupOptions walRacing = options;
            walRacing.afterSetRead = [&](const std::string &) {
                sqlExec(mdb, "UPDATE Track SET bpm = 137 WHERE id = " + std::to_string(id));
            };
            summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, walRacing, progress, cancel);
            check(summary.changedWhileRead == 1 && summary.analysesAdded == 0,
                  "engine wal run: a row changed while it was read is not kept (" + std::to_string(summary.changedWhileRead)
                      + " changed, " + std::to_string(summary.analysesAdded) + " added)");
            check(beside().empty(), "engine wal run: nothing beside m.db after the run:" + beside());
            summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, options, progress, cancel);
            check(summary.changedWhileRead == 0 && summary.analysesAdded == 1,
                  "engine wal run: and is kept on the next run");
            check(beside().empty(), "engine wal run: nothing beside m.db after the next run:" + beside());
            check(sqlExec(mdb, "PRAGMA journal_mode=DELETE;") && beside().empty(),
                  "engine wal run: the m.db back out of WAL mode");
        }
        // #467: the run holds one read while the stick's m.db is unchanged,
        // and tells a save by its stamp. On FAT a file's time moves in steps
        // of two seconds, so a save of the same size within one step changes
        // neither size nor time: SQLite's file change counter (rollback
        // mode) and the -wal's salts (WAL mode) still tell.
        {
            const fs::path mdb = pathFromUtf8(engineDatabase(s));
            fs::path wal = mdb;
            wal += "-wal";
            const std::string row = " WHERE id = " + std::to_string(id);
            // Rollback mode: the stamp itself.
            {
                const auto size = fs::file_size(mdb);
                const auto time = fs::last_write_time(mdb);
                const infrastructure::StickDatabaseStamp before = infrastructure::StickDatabaseStamp::of(mdb);
                check(sqlExec(mdb, "UPDATE Track SET bpm = 138" + row), "engine stamp: a save in rollback mode");
                fs::last_write_time(mdb, time);
                check(fs::file_size(mdb) == size && fs::last_write_time(mdb) == time && !fs::exists(wal),
                      "engine stamp: m.db at its size and time after the save");
                check(!(infrastructure::StickDatabaseStamp::of(mdb) == before),
                      "engine stamp: a save of equal size with the time set back is seen");
            }
            // WAL mode, through a run: a save restarts the -wal under new
            // salts and writes it again to the same size, during the read,
            // and both files get their times back. The run's read held
            // from before it is not what the check after the row reads.
            sqlite3 *writer = nullptr;
            const bool opened = sqlite3_open_v2(pathToUtf8(mdb).c_str(), &writer, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
            const auto exec = [&writer](const std::string &sql) {
                return sqlite3_exec(writer, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
            };
            check(opened && exec("PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;")
                      && exec("UPDATE Track SET bpm = 139" + row) && fs::file_size(wal) > 0,
                  "engine fat wal run: a save in WAL mode, kept in the -wal");
            bool sameSizeAndTime = false;
            local::AnalysisBackupOptions fatRacing = options;
            fatRacing.afterSetRead = [&](const std::string &) {
                const auto dbSize = fs::file_size(mdb);
                const auto dbTime = fs::last_write_time(mdb);
                const auto walSize = fs::file_size(wal);
                const auto walTime = fs::last_write_time(wal);
                std::string walHead(32, '\0');
                std::ifstream(wal, std::ios::binary).read(walHead.data(), 32);
                const bool saved = exec("PRAGMA wal_checkpoint(RESTART);") && exec("UPDATE Track SET bpm = 140" + row);
                fs::last_write_time(mdb, dbTime);
                fs::last_write_time(wal, walTime);
                std::string walHeadNow(32, '\0');
                std::ifstream(wal, std::ios::binary).read(walHeadNow.data(), 32);
                sameSizeAndTime = saved && fs::file_size(mdb) == dbSize && fs::last_write_time(mdb) == dbTime
                                  && fs::file_size(wal) == walSize && fs::last_write_time(wal) == walTime
                                  && walHead.substr(16, 8) != walHeadNow.substr(16, 8);
            };
            summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, fatRacing, progress, cancel);
            check(sameSizeAndTime, "engine fat wal run: the save left m.db and its -wal at their sizes and times, "
                                   "under new salts");
            check(summary.changedWhileRead == 1 && summary.analysesAdded == 0,
                  "engine fat wal run: a save of equal size with the times set back is seen (" + std::to_string(summary.changedWhileRead)
                      + " changed, " + std::to_string(summary.analysesAdded) + " added)");
            sqlite3_close(writer);
            summary = local::backUpAnalyses(store, {engineTrack}, {runRow.id}, s.root, options, progress, cancel);
            check(summary.changedWhileRead == 0 && summary.analysesAdded == 1, "engine fat wal run: and is kept on the next run");
            check(sqlExec(mdb, "PRAGMA journal_mode=DELETE;") && !fs::exists(wal),
                  "engine fat wal run: the m.db back out of WAL mode");
        }
        // #467 with #453: a save that waits for the run's read gets the
        // stick between two rows, not at the end of the run. The read is of
        // the stick's own m.db here (rollback mode, nothing beside it), so
        // its hold is kept while it is open. The hold is the app's
        // (PrefetchRegistry::beginRead()), as main.cpp sets it, with reads
        // holding up writes as on Windows.
        {
            using application::PrefetchRegistry;
            const bool holdUpBefore = PrefetchRegistry::readsHoldUpWrites();
            PrefetchRegistry::setReadsHoldUpWritesForTesting(true);
            std::mutex tokenMutex;
            std::optional<application::CancellationToken> lastStop;
            infrastructure::stickReadHold() = [&](const std::string &database, const application::CancellationToken &stop) {
                {
                    const std::lock_guard<std::mutex> lock(tokenMutex);
                    lastStop = stop;
                }
                return std::make_shared<PrefetchRegistry::Ticket>(
                    PrefetchRegistry::instance().beginRead(database, stop, application::CancellationToken(), true));
            };
            check(sqlExec(engineDatabase(s), "UPDATE Track SET bpm = 141 WHERE id = " + std::to_string(id)),
                  "engine save waits: a column changed");
            std::atomic<bool> saved{false};
            std::atomic<bool> saveWaited{false};
            std::thread save;
            int reads = 0;
            bool savedBeforeSecondRow = false;
            local::AnalysisBackupOptions waiting = options;
            waiting.afterSetRead = [&](const std::string &) {
                ++reads;
                if (reads == 1) {
                    save = std::thread([&] {
                        const auto scope = PrefetchRegistry::instance().beginWrite(pathToUtf8(s.root));
                        sqlExec(engineDatabase(s), "UPDATE Track SET bpm = 142 WHERE id = " + std::to_string(id));
                        saved = true;
                    });
                    // Until the save waits for the run's read: its stop
                    // token set.
                    for (int tries = 0; tries < 1000 && !saveWaited; ++tries) {
                        {
                            const std::lock_guard<std::mutex> lock(tokenMutex);
                            saveWaited = lastStop && lastStop->cancelled();
                        }
                        if (!saveWaited) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                    }
                } else if (reads == 2) {
                    savedBeforeSecondRow = saved;
                }
            };
            // The same track twice: two rows, one after the other.
            summary = local::backUpAnalyses(store, {engineTrack, engineTrack}, {runRow.id, runRow.id}, s.root, waiting,
                                            progress, cancel);
            if (save.joinable()) {
                save.join();
            }
            infrastructure::stickReadHold() = nullptr;
            PrefetchRegistry::setReadsHoldUpWritesForTesting(holdUpBefore);
            check(saveWaited, "engine save waits: the save waited for the run's read");
            check(reads == 2 && savedBeforeSecondRow,
                  "engine save waits: the save got through before the next row was read (" + std::to_string(reads)
                      + " rows read, saved before the second: " + (savedBeforeSecondRow ? "yes" : "no") + ")");
            check(summary.changedWhileRead == 1 && summary.analysesAdded == 1,
                  "engine save waits: the row saved during its read is not kept, the next read is ("
                      + std::to_string(summary.changedWhileRead) + " changed, " + std::to_string(summary.analysesAdded)
                      + " added)");
        }
        std::string grid;
        {
            infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(s.engine));
            grid = writer.gridFingerprintOf(std::to_string(id));
        }
        markCases(s, engineTrack, local::AnalysisLibraryEngine, grid);
    }

    // 11 (#242). A Prime 4 writes the tempo of a followed grid's first
    // stretch over bpmAnalyzed when it loads the track. Restore Metadata
    // offers nothing for it: the backed-up grid and waveforms are the
    // stick's. bpmAnalyzed is no part of the analysis; the grid changed is
    // still offered.
    {
        check(local::writeBackEngineAnalysis(s.engine, id, *kept, &error), "players tempo: the row as kept " + error);
        const auto rowNow = infrastructure::engine::readEngineAnalysisRow(engineDatabase(s), id, &error);
        if (!require(rowNow.has_value(), "players tempo: the row is read " + error)) {
            return;
        }
        using Blob = djinterop::engine::v3::beat_data_blob;
        const auto blobOf = [](const std::string &bytes) {
            const auto *start = reinterpret_cast<const std::byte *>(bytes.data());
            return Blob::from_blob(std::vector<std::byte>(start, start + bytes.size()));
        };
        const auto bytesOf = [](const Blob &blob) {
            const auto bytes = blob.to_blob();
            return std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        };
        // Four stretches of four beats at the tempos the ticket's track starts with.
        Blob followed = blobOf(rowNow->columns.beatData.bytes);
        const double rate = followed.sample_rate;
        std::vector<djinterop::engine::v3::beat_grid_marker_blob> markers;
        double at = rate * 0.137;
        const std::vector<double> tempos{105.104, 101.19, 103.62, 101.56};
        for (std::size_t i = 0; i <= tempos.size(); ++i) {
            markers.push_back({at, static_cast<std::int64_t>(4 * i), i < tempos.size() ? 4 : 0, 0});
            if (i < tempos.size()) {
                at += 4.0 * 60.0 * rate / tempos[i];
            }
        }
        followed.default_beat_grid = markers;
        followed.adjusted_beat_grid = markers;
        const double first = 60.0 * rate * 4.0 / (markers[1].sample_offset - markers[0].sample_offset);
        application::EngineAnalysisColumns columns = rowNow->columns;
        columns.beatData = application::EngineSqlValue::ofBlob(bytesOf(followed));
        columns.bpm = application::EngineSqlValue::ofInteger(103);
        columns.bpmAnalyzed = application::EngineSqlValue::ofReal(102.536);
        check(infrastructure::engine::writeEngineAnalysisColumns(engineDatabase(s), id, columns, &error),
              "players tempo: a followed grid written as Seabass writes it " + error);

        domain::Track engineTrack = *track;
        engineTrack.catalogRows = {{local::AnalysisLibraryEngine, std::to_string(id), {}, {}, 0.0}};
        const StoredRow tempoRow = storeTrack(s, engineTrack, "players-tempo");
        local::MetadataStore store(tempoRow.databasePath);
        application::NullProgressReporter progress;
        application::CancellationToken cancel;
        const auto summary =
            local::backUpAnalyses(store, {engineTrack}, {tempoRow.id}, s.root, local::AnalysisBackupOptions{}, progress, cancel);
        check(summary.analysesAdded == 1, "players tempo: Seabass's analysis backed up");
        using Kind = domain::RestoreAnalysisOffer::Kind;
        const auto offer = [&]() {
            return local::AnalysisRestorePlanner(store, {engineTrack}, s.root).offerFor(engineTrack, tempoRow.id);
        };
        const auto setTempo = [&](double tempo) {
            char text[64];
            std::snprintf(text, sizeof text, "%.9f", tempo);
            return sqlExec(engineDatabase(s),
                           "UPDATE Track SET bpmAnalyzed = " + std::string(text) + " WHERE id = " + std::to_string(id));
        };
        check(offer().kind == Kind::Nothing, "players tempo: as backed up, nothing offered");
        check(setTempo(first), "players tempo: the player's bpmAnalyzed");
        const auto players = offer();
        check(players.kind == Kind::Nothing,
              "players tempo: the first stretch's tempo over bpmAnalyzed is no other analysis, got "
                  + std::to_string(static_cast<int>(players.kind)) + " \"" + players.refusal + "\"");
        // The other way round: the player's tempo backed up, Seabass's on
        // the stick again.
        const auto again =
            local::backUpAnalyses(store, {engineTrack}, {tempoRow.id}, s.root, local::AnalysisBackupOptions{}, progress, cancel);
        check(again.analysesRead == 1, "players tempo: the player's tempo read by the backup");
        check(setTempo(102.536), "players tempo: Seabass's bpmAnalyzed again");
        check(offer().kind == Kind::Nothing, "players tempo: the player's tempo in the backup is no other analysis either");
        check(setTempo(99.5), "players tempo: another bpmAnalyzed");
        check(offer().kind == Kind::Nothing, "players tempo: nor is any other bpmAnalyzed beside the same grid");
        Blob moved = followed;
        moved.adjusted_beat_grid[2].sample_offset += rate * 0.01;
        moved.default_beat_grid = moved.adjusted_beat_grid;
        columns.beatData = application::EngineSqlValue::ofBlob(bytesOf(moved));
        columns.bpmAnalyzed = application::EngineSqlValue::ofReal(first);
        check(infrastructure::engine::writeEngineAnalysisColumns(engineDatabase(s), id, columns, &error),
              "players tempo: the grid changed " + error);
        check(offer().kind != Kind::Nothing, "players tempo: a grid changed beside the player's tempo is still offered");
        check(local::writeBackEngineAnalysis(s.engine, id, *kept, &error), "players tempo: the row as kept again " + error);
    }

    // 12 (M3 of #453). Only Engine's row differs from the backup: today's
    // grid a quarter beat later and a hot cue on one of its beats. The
    // planner measures Engine's row too (on a copy of the library), so
    // the offer says the grid would go over the cue and the page can offer
    // "Restore the grid anyway"; with the cue points restored in the same
    // save (none on the backup's list), it goes in.
    {
        check(local::writeBackEngineAnalysis(s.engine, id, *kept, &error), "engine over cues: the row as kept " + error);
        // Nothing goes back without the audio: the anonymised library has
        // none, so a stand-in of some size, taken away at the end.
        const fs::path audio = pathFromUtf8(track->filePath);
        const bool standIn = audioBytesOf(*track) == 0;
        // With one kind of slash: on Windows the scratch folder comes from
        // CMake with the other one.
        const std::string under = pathToGenericUtf8(s.root);
        if (!require(pathToGenericUtf8(audio).rfind(under, 0) == 0, "engine over cues: the audio is on the stick copy: "
                                                                  + pathToUtf8(audio))) {
            return;
        }
        if (standIn) {
            fs::create_directories(audio.parent_path());
            replaceFile(audio, std::string(4096, '\0'));
        }
        domain::Track engineTrack = *track;
        engineTrack.catalogRows = {{local::AnalysisLibraryEngine, std::to_string(id), {}, {}, 0.0}};
        const StoredRow overRow = storeTrack(s, engineTrack, "engine-over-cues");
        local::MetadataStore store(overRow.databasePath);
        application::NullProgressReporter progress;
        application::CancellationToken cancel;
        const auto summary =
            local::backUpAnalyses(store, {engineTrack}, {overRow.id}, s.root, local::AnalysisBackupOptions{}, progress, cancel);
        check(summary.analysesAdded == 1, "engine over cues: the analysis backed up");
        const auto rowNow = infrastructure::engine::readEngineAnalysisRow(engineDatabase(s), id, &error);
        if (!require(rowNow.has_value(), "engine over cues: the row is read " + error)) {
            return;
        }
        using Blob = djinterop::engine::v3::beat_data_blob;
        const auto *start = reinterpret_cast<const std::byte *>(rowNow->columns.beatData.bytes.data());
        Blob blob = Blob::from_blob(std::vector<std::byte>(start, start + rowNow->columns.beatData.bytes.size()));
        const auto &grid = blob.adjusted_beat_grid;
        const double perBeat = (grid[1].sample_offset - grid[0].sample_offset)
                               / static_cast<double>(grid[1].beat_number - grid[0].beat_number);
        for (auto &marker : blob.adjusted_beat_grid) {
            marker.sample_offset += perBeat / 4.0;
        }
        for (auto &marker : blob.default_beat_grid) {
            marker.sample_offset += perBeat / 4.0;
        }
        const auto bytes = blob.to_blob();
        application::EngineAnalysisColumns today = rowNow->columns;
        today.beatData =
            application::EngineSqlValue::ofBlob(std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
        check(infrastructure::engine::writeEngineAnalysisColumns(engineDatabase(s), id, today, &error),
              "engine over cues: today's grid a quarter beat later " + error);
        {
            infrastructure::engine::LibdjinteropEngineCueWriter writer(pathToUtf8(s.engine));
            const std::string rowId = std::to_string(id);
            const auto played = writer.playedBeatsMs(rowId);
            if (!require(played.size() > 6, "engine over cues: today's grid reads")) {
                return;
            }
            domain::CuePoint cue;
            cue.kind = domain::CuePoint::Kind::Hot;
            cue.hotCueNumber = 1;
            cue.positionMs = played[5] + writer.cueTimelineShiftMs(rowId);
            cue.color = "#FF0000";
            writer.writeHotCues(rowId, {cue});
        }
        using Kind = domain::RestoreAnalysisOffer::Kind;
        using GridOverCues = domain::RestoreAnalysisOffer::OverCues;
        const std::string mdbBefore = readFile(s.engine / "Database2" / "m.db");
        const auto offer = local::AnalysisRestorePlanner(store, {engineTrack}, s.root).offerFor(engineTrack, overRow.id);
        check(offer.kind == Kind::Replaces && offer.gridOverCues == GridOverCues::OffTheBeat && offer.cuesOffBeat == 1,
              "engine over cues (M3): only Engine differs, and the offer says 1 cue point ends up off the beat (kind "
                  + std::to_string(static_cast<int>(offer.kind)) + ", over "
                  + std::to_string(static_cast<int>(offer.gridOverCues)) + ", " + std::to_string(offer.cuesOffBeat) + ", \"" + offer.refusal + "\")");
        check(offer.leftOverCues(false), "engine over cues: the offer is left unless answered");
        check(readFile(s.engine / "Database2" / "m.db") == mdbBefore, "engine over cues: the planner wrote nothing to m.db");
        local::CuesAfterRestore after;
        after.engine[id] = {};
        const auto withCues =
            local::AnalysisRestorePlanner(store, {engineTrack}, s.root).offerFor(engineTrack, overRow.id, &after);
        check(withCues.gridOverCuesWithCues == GridOverCues::GoesIn && withCues.gridOverCues == GridOverCues::OffTheBeat,
              "engine over cues (S1): with the backup's cue points restored too, the grid goes in");
        check(local::writeBackEngineAnalysis(s.engine, id, *kept, &error), "engine over cues: the row as kept again " + error);
        if (standIn) {
            fs::remove(audio);
        }
    }
}

}  // namespace

int main(int argc, char **argv)
{
    std::vector<std::string> args(argv + 1, argv + argc);
    bool usage = args.empty();
    for (std::size_t i = 1; i < args.size() && !usage; ++i) {
        if (args[i] == "--detailed") {
            detailedRequired = true;
        } else if (args[i] == "--scratch" && i + 1 < args.size()) {
            scratchDir = pathFromUtf8(args[++i]);
        } else {
            usage = true;
        }
    }
    if (usage) {
        std::cerr << "usage: metadata_analysis_backup_test <fixture stick> [--detailed] [--scratch <dir>]\n";
        return 2;
    }
    if (!scratchDir.empty()) {
        scratchDir /= detailedRequired ? "detailed" : "plain";
        fs::remove_all(scratchDir);
        fs::create_directories(scratchDir);
    }
    const fs::path fixture = pathFromUtf8(args[0]);
    try {
        anlzLibraryCases(fixture, local::AnalysisLibraryRekordbox);
        anlzLibraryCases(fixture, local::AnalysisLibraryOneLibrary);
        // The detailed variant is rekordbox's waveforms; its stick's
        // Engine rows (Engine 2.x) have no overview files to put back,
        // and the staged change's test covers them.
        if (!detailedRequired) {
            engineCases(fixture);
        }
    } catch (const std::exception &e) {
        std::cerr << "FAILED: threw: " << e.what() << std::endl;
        ++failures;
    }
    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    if (!scratchDir.empty()) {
        std::error_code ec;
        fs::remove_all(scratchDir, ec);
    }
    std::cout << "metadata_analysis_backup_test: all cases passed" << std::endl;
    return 0;
}
