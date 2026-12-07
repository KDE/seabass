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
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/scan_library.hpp"
#include "domain/track.hpp"
#include "domain/track_analysis.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/metadata_analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"

#include "fixture_copy.hpp"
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
    std::optional<std::string> read(const std::string &relativePath) override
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
        writeSet(s, path, originalSet);
    }

    // 9 (second review). A record that left the .EXT out on purpose (it
    // could not be read): put back, the stick's .EXT stays as it is.
    {
        local::BackedUpAnalysis withoutExt = kept;
        withoutExt.anlzFiles.erase("EXT");
        withoutExt.partsNotKept = {"EXT"};
        replaceAnlzAnalysis(s, path, otherPath);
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
        local::setAnlzMovedIntoPlaceHookForTests([](const fs::path &moved) {
            if (moved.extension() == ".EXT") {
                std::ofstream(moved, std::ios::binary | std::ios::app) << "written over";
            }
        });
        const bool back = local::writeBackAnlzAnalysis(s.pioneer, path, kept, &error);
        local::setAnlzMovedIntoPlaceHookForTests({});
        check(!back && error.find("does not read back") != std::string::npos,
              library + ": a file that does not read back as written fails the write (" + error + ")");
        check(setOnStick(s, path) == before, library + ": and the files moved are put back");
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
        check(sqlText(row.databasePath, "SELECT version FROM beat_grid_tables_version") == "1",
              "old tables: the tables are at their version");
        check(sqlText(row.databasePath, "SELECT version FROM schema_version") == "4", "old tables: the store at 4");
    }

    // Fifth review, item 2. A store whose tables a newer Seabass made
    // (version 2) is left as it is: nothing dropped, read, written or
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
                  && sqlExec(row.databasePath, "UPDATE beat_grid_tables_version SET version = 2"),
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
        check(sqlText(row.databasePath, "SELECT version FROM beat_grid_tables_version") == "2",
              "newer tables: still at 2");
        check(sqlText(row.databasePath, "SELECT id, content_sha FROM analyses ORDER BY id") == recordsBefore,
              "newer tables: the records untouched");
        check(partFiles() == partsBefore, "newer tables: every part file still there");
        // As the newer Seabass reads it (the same shape here): Found.
        check(sqlExec(row.databasePath, "UPDATE beat_grid_tables_version SET version = 1"), "newer tables: read back");
        local::MetadataStore store(row.databasePath);
        check(store.analysisFor(row.id, local::AnalysisLibraryRekordbox).status == found(),
              "newer tables: the record is still Found");
    }

    // Sixth review, items 1 and 2. A newer Seabass's tables of another
    // shape than this build's (version 3: the parts table renamed, an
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
                                        "UPDATE beat_grid_tables_version SET version = 3;"),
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
        check(sqlText(row.databasePath, "SELECT version FROM beat_grid_tables_version") == "3",
              "newer shape: still at 3");
    }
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

    reviewAnlzCases(s, library, *pick, row, *kept);
    if (library == local::AnalysisLibraryRekordbox) {
        storeCases(s, track, *kept);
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
