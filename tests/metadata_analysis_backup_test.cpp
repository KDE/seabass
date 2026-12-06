// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Metadata Backup keeps a track's beat grid and waveforms, per library,
// and puts them back (#149), on copies of the anonymised fixture stick:
//
//   metadata_analysis_backup_test <tests/fixtures/anonymized_library>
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

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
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
#include "infrastructure/local/metadata_store.hpp"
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
    s.root = seabass::testing::scratchRoot() / name;
    fs::remove_all(s.root);
    s.pioneer = s.root / "PIONEER";
    s.engine = s.root / "Engine Library";
    std::error_code ec;
    seabass::testing::copyPioneerFixture(fixture / "rekordbox", s.pioneer, ec);
    if (ec) {
        throw std::runtime_error("cannot copy the rekordbox fixture: " + ec.message());
    }
    fs::copy(fixture / "engine", s.engine, fs::copy_options::recursive, ec);
    if (ec) {
        throw std::runtime_error("cannot copy the Engine fixture: " + ec.message());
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

uint64_t audioBytesOf(const domain::Track &track)
{
    return track.catalogFileBytes ? track.catalogFileBytes : track.fileSizeBytes;
}

// ---- rekordbox and OneLibrary ------------------------------------------

const char *const AnlzExtensions[] = {"DAT", "EXT", "2EX"};

fs::path anlzFile(const Stick &s, const std::string &analyzePath, const std::string &extension)
{
    return s.pioneer
        / pathFromUtf8(infrastructure::rekordbox::anlzSiblingRelativePath(analyzePath, "." + extension));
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
        if (state.beats.size() < 8 || state.overview.empty() || !state.bytes.count("EXT")) {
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
        kept = store.analysisFor(row.id, library);
    }
    if (!require(kept.has_value(), library + ": a store opened afresh gives the analysis back")) {
        return;
    }
    check(*kept == *read, library + ": as it was read");
    const AnlzState fromBackup = anlzStateOfBackup(*kept, analyzePath);
    check(sameBeats(fromBackup.beats, original.beats), library + ": the kept grid is the stick's");
    check(sameColumns(fromBackup.overview, original.overview), library + ": the kept overview is the stick's");
    check(sameColumns(fromBackup.detail.columns, original.detail.columns),
          library + ": the kept detailed waveform is the stick's");
    {
        local::MetadataStore store(row.databasePath);
        check(!store.analysisFor(row.id, library == "rekordbox" ? "engine" : "rekordbox").has_value(),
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
        check(newest.has_value() && *newest == *second, library + ": the store gives the newer one back");
        check(store.analysisHistory(row.id, library).size() == 2, library + ": and still holds the first");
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
    check(*read->engineColumns == original.columns, "engine: the columns and the overview file as stored");
    {
        local::MetadataStore store(row.databasePath);
        const auto intake = store.storeAnalysis(row.id, *read);
        check(intake.added && intake.filesAdded == 1, "engine: the analysis is kept, as one file");
        check(!store.storeAnalysis(row.id, *read).added, "engine: keeping it again adds nothing");
    }
    std::optional<local::BackedUpAnalysis> kept;
    {
        local::MetadataStore store(row.databasePath);
        kept = store.analysisFor(row.id, local::AnalysisLibraryEngine);
    }
    if (!require(kept.has_value() && kept->engineColumns.has_value(),
                 "engine: a store opened afresh gives the analysis back")) {
        return;
    }
    check(*kept == *read, "engine: as it was read");
    // Decoded from the columns both: readBeatGrid() ends the grid at the
    // row's Track.length, which is not part of the analysis.
    const auto keptGrid = infrastructure::engine::beatGridOfColumns(*kept->engineColumns).beats;
    check(keptGrid.size() >= 8
              && sameBeats(keptGrid, infrastructure::engine::beatGridOfColumns(original.columns).beats),
          "engine: the kept grid is the stick's");

    // 2. Round trip: another row's analysis put on the row, then ours back.
    const EngineState other = engineStateOnStick(s, otherId);
    const bool replacedRow = infrastructure::engine::writeEngineAnalysisColumns(engineDatabase(s), id, other.columns, &error);
    if (!require(replacedRow, "engine: another row's analysis written over the row: " + error)) {
        return;
    }
    {
        std::ofstream out(s.engine / pathFromUtf8(original.columns.overviewFileRelativePath),
                          std::ios::binary | std::ios::trunc);
        out << *other.columns.overviewFile;
    }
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
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        std::cerr << "usage: metadata_analysis_backup_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    try {
        anlzLibraryCases(fixture, local::AnalysisLibraryRekordbox);
        anlzLibraryCases(fixture, local::AnalysisLibraryOneLibrary);
        engineCases(fixture);
    } catch (const std::exception &e) {
        std::cerr << "FAILED: threw: " << e.what() << std::endl;
        ++failures;
    }
    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "metadata_analysis_backup_test: all cases passed" << std::endl;
    return 0;
}
