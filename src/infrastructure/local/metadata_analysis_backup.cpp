// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/metadata_analysis_backup.hpp"

#include <cmath>
#include <exception>
#include <memory>
#include <map>
#include <set>
#include <system_error>
#include <utility>

#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

// Problems named in the summary; the count says the rest.
constexpr std::size_t ProblemsNamed = 5;

std::optional<std::int64_t> tempoOf(double bpm)
{
    if (!(bpm > 0.0) || !std::isfinite(bpm)) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(std::llround(bpm * 100.0));
}

// The audio file's size on disk, 0 where it cannot be read: a record
// keeps it as not known, and a later run that knows it fills it in.
std::uint64_t audioBytesOf(const domain::Track &track)
{
    if (track.filePath.empty()) {
        return 0;
    }
    std::error_code ec;
    const auto size = fs::file_size(pathFromUtf8(track.filePath), ec);
    return ec ? 0 : static_cast<std::uint64_t>(size);
}

}  // namespace

AnalysisBackupSummary backUpAnalyses(MetadataStore &store, const std::vector<domain::Track> &tracks,
                                     const std::vector<std::int64_t> &rowIds, const fs::path &stickRoot,
                                     const AnalysisBackupOptions &options, application::ProgressReporter &progress,
                                     const application::CancellationToken &cancel)
{
    AnalysisBackupSummary summary;
    if (!options.analyses) {
        return summary;
    }
    const fs::path pioneer = stickRoot / "PIONEER";
    const fs::path engineDir = engine::engineLibraryPath(stickRoot);
    std::unique_ptr<engine::EngineAnalysisRowAccess> engineRows;
    std::error_code ec;
    if (fs::exists(engine::engineMainDatabasePath(stickRoot), ec)) {
        engineRows = std::make_unique<engine::EngineAnalysisRowAccess>(pathToUtf8(engine::engineMainDatabasePath(stickRoot)));
    }
    const auto newest = SkipAnalysisFilesUnchangedSinceLastRun ? store.newestAnalyses()
                                                               : std::map<std::pair<std::int64_t, std::string>,
                                                                          MetadataStore::NewestAnalysis>{};

    const auto note = [&](const std::string &what) {
        summary.unreadable++;
        if (summary.problems.size() < ProblemsNamed) {
            summary.problems.push_back(what);
        }
    };
    MetadataStore::AnalysisRun run(store);

    for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (cancel.cancelled()) {
            summary.cancelled = true;
            break;
        }
        progress.tick(i);
        const std::int64_t rowId = i < rowIds.size() ? rowIds[i] : 0;
        if (rowId == 0) {
            continue;
        }
        const domain::Track &track = tracks[i];
        summary.tracks++;
        std::vector<domain::CatalogRowRef> rows = track.catalogRows;
        if (rows.empty()) {
            rows.push_back({track.format, track.sourceId, {}, track.analysisFile, track.bpm});
        }
        const std::uint64_t audioBytes = audioBytesOf(track);
        // One record per library: the first row of a library that has an
        // analysis is the track's in that library.
        std::set<std::string> done;
        // export.pdb's and OneLibrary's rows mostly name the same files:
        // read once, kept for each.
        std::map<std::string, BackedUpAnalysis> readHere;
        for (const domain::CatalogRowRef &row : rows) {
            if (done.count(row.format)) {
                continue;
            }
            std::string error;
            std::string stamp;
            std::optional<BackedUpAnalysis> analysis;
            if (row.format == AnalysisLibraryRekordbox || row.format == AnalysisLibraryOneLibrary) {
                if (row.analysisFile.empty()) {
                    continue;
                }
                try {
                    stamp = anlzSetStamp(pioneer, row.analysisFile, options.detailedWaveforms);
                } catch (const std::exception &e) {
                    note(row.format + " " + row.sourceId + " (" + track.filename + "): " + e.what());
                    continue;
                }
                const auto last = newest.find({rowId, row.format});
                if (last != newest.end() && anlzSetStampsMatch(last->second.sourceStamp, stamp)
                    && last->second.rowTempo == tempoOf(row.bpm)
                    && (last->second.audioBytes == audioBytes || audioBytes == 0)) {
                    done.insert(row.format);
                    summary.analysesUnchanged++;
                    continue;
                }
                std::vector<std::string> leftOut;
                const std::string setKey = row.analysisFile + "\n" + stamp;
                if (const auto same = readHere.find(setKey); same != readHere.end()) {
                    analysis = same->second;
                    analysis->library = row.format;
                } else {
                    analysis = readAnlzAnalysisForBackup(pioneer, row.format, row.analysisFile, audioBytes, &error,
                                                         options.detailedWaveforms, &leftOut);
                    if (analysis && leftOut.empty()) {
                        readHere.emplace(setKey, *analysis);
                    }
                }
                for (const std::string &part : leftOut) {
                    summary.partsLeftOut++;
                    note(row.format + " " + row.sourceId + " (" + track.filename + "): left out " + part);
                }
                if (!leftOut.empty()) {
                    // Read again next time: what was left out may read then.
                    stamp.clear();
                }
                if (analysis) {
                    analysis->rowTempo = tempoOf(row.bpm);
                }
            } else if (row.format == AnalysisLibraryEngine && engineRows) {
                std::int64_t id = 0;
                try {
                    id = std::stoll(row.sourceId);
                } catch (const std::exception &) {
                    continue;
                }
                analysis = readEngineAnalysisForBackup(*engineRows, engineDir, id, audioBytes, &error);
            } else {
                continue;
            }
            if (!analysis) {
                if (!error.empty()) {
                    note(row.format + " " + row.sourceId + " (" + track.filename + "): " + error);
                }
                continue;
            }
            done.insert(row.format);
            summary.analysesRead++;
            run.add(rowId, *analysis, stamp);
        }
    }
    // A cancelled run keeps what it read: it is as good as it was.
    const auto intake = run.commit();
    summary.analysesAdded = intake.recordsAdded;
    summary.filesAdded = intake.filesAdded;
    summary.bytesAdded = intake.bytesAdded;
    summary.partsSwept = store.sweepAnalysisParts();
    return summary;
}

}  // namespace seabass::infrastructure::local
