// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/metadata_analysis_backup.hpp"

#include <cmath>
#include <exception>
#include <fstream>
#include <iterator>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;

namespace
{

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

// The SHA-256 of the file's bytes; empty where it is not there or cannot
// be read whole.
std::string shaOfFile(const fs::path &path)
{
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        return {};
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return {};
    }
    return hashing::toHex(hashing::Sha256::of(bytes));
}

const MetadataStore::NewestAnalysis::Part *partNamed(const MetadataStore::NewestAnalysis &newest,
                                                     const std::string &name)
{
    for (const auto &part : newest.parts) {
        if (part.name == name) {
            return &part;
        }
    }
    return nullptr;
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
    // A newer Seabass's tables: nothing read, written or swept. The scan
    // counts nothing to keep (no Save pending for it); a run says why.
    if (store.analysisTablesFromNewerBuild()) {
        if (options.countOnly) {
            return summary;
        }
        throw std::runtime_error(MetadataStore::NewerAnalysisTables);
    }
    const fs::path pioneer = stickRoot / "PIONEER";
    const fs::path engineDir = engine::engineLibraryPath(stickRoot);
    std::unique_ptr<engine::EngineAnalysisRowAccess> engineRows;
    std::error_code ec;
    if (fs::exists(engine::engineMainDatabasePath(stickRoot), ec)) {
        engineRows = std::make_unique<engine::EngineAnalysisRowAccess>(pathToUtf8(engine::engineMainDatabasePath(stickRoot)));
    }
    const auto newest = SkipAnalysisFilesUnchangedSinceLastRun
                            ? store.newestAnalyses()
                            : std::map<MetadataStore::AnalysisKey, MetadataStore::NewestAnalysis>{};

    const auto note = [&](const std::string &what) { summary.problems.push_back(what); };
    std::optional<MetadataStore::AnalysisRun> run;
    if (!options.countOnly) {
        run.emplace(store);
    }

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
        // Two files of one song are one stored row: each is compared with,
        // and keeps, records of its own.
        const std::string stickFile = MetadataStore::stickFileOf(track.filePath, stickRoot);
        // One record per library: the first row of a library that has an
        // analysis is the track's in that library.
        std::set<std::string> done;
        bool toKeep = false;
        // export.pdb's and OneLibrary's rows mostly name the same files:
        // read once, kept for each.
        std::map<std::string, BackedUpAnalysis> readHere;
        for (const domain::CatalogRowRef &row : rows) {
            if (done.count(row.format)) {
                continue;
            }
            const std::string who = row.format + " " + row.sourceId + " (" + track.filename + ")";
            const auto last = newest.find({rowId, row.format, stickFile});
            // The newest record, where its parts are all on disk; one with a
            // part gone or cut short is no reason to skip, and is named.
            const MetadataStore::NewestAnalysis *kept = nullptr;
            if (last != newest.end()) {
                if (store.partsOnDisk(last->second)) {
                    kept = &last->second;
                }
            }
            const auto damagedRecord = [&]() {
                if (last != newest.end() && !kept) {
                    summary.recordsDamaged++;
                    note(who + ": the analysis kept last has a part missing or cut short: kept again");
                }
            };
            const bool sameAudio = kept && (kept->audioBytes == audioBytes || audioBytes == 0);
            std::string error;
            std::string stamp;
            std::optional<BackedUpAnalysis> analysis;
            if (row.format == AnalysisLibraryRekordbox || row.format == AnalysisLibraryOneLibrary) {
                if (row.analysisFile.empty()) {
                    continue;
                }
                fs::path dat;
                try {
                    stamp = anlzSetStamp(pioneer, row.analysisFile, options.detailedWaveforms);
                    dat = anlzSetFile(pioneer, row.analysisFile, "DAT");
                } catch (const std::exception &e) {
                    summary.unreadable++;
                    note(who + ": " + e.what());
                    continue;
                }
                // The .DAT is read every run (a player without a clock may
                // write it at a fixed time); the .EXT and .2EX only where
                // their stamp changed.
                if (sameAudio && anlzSetStampsMatch(kept->sourceStamp, stamp) && kept->rowTempo == tempoOf(row.bpm)) {
                    const auto *keptDat = partNamed(*kept, "DAT");
                    if (keptDat && keptDat->sha == shaOfFile(dat)) {
                        done.insert(row.format);
                        summary.analysesUnchanged++;
                        // A part that could not be read when the set was
                        // kept is not read again until the set's files
                        // change (so a damaged .EXT does not keep a Save
                        // pending), and named on every run until then. With
                        // detailed waveforms on, every part the record left
                        // out is one that could not be read; with them off,
                        // the .EXT and .2EX are left out on purpose.
                        if (options.detailedWaveforms) {
                            for (const std::string &part : kept->partsNotKept) {
                                summary.partsLeftOut++;
                                note(who + ": " + part
                                     + " still left out: it could not be read when the set was kept, and is read "
                                       "again once the set's files change");
                            }
                        }
                        continue;
                    }
                }
                damagedRecord();
                std::vector<std::string> leftOut;
                const std::string setKey = row.analysisFile + "\n" + stamp;
                if (const auto same = readHere.find(setKey); same != readHere.end()) {
                    analysis = same->second;
                    analysis->library = row.format;
                } else {
                    analysis = readAnlzAnalysisForBackup(pioneer, row.format, row.analysisFile, audioBytes, &error,
                                                         options.detailedWaveforms, &leftOut);
                    if (options.afterSetRead) {
                        options.afterSetRead(row.analysisFile);
                    }
                    // Read without the stick's lock (a save holds none for
                    // readers): a set a save rewrote while it was read could be
                    // half before and half after. Its stamp and its .DAT are
                    // checked again, and a set that moved is kept next run.
                    if (analysis) {
                        std::string stampNow;
                        try {
                            stampNow = anlzSetStamp(pioneer, row.analysisFile, options.detailedWaveforms);
                        } catch (const std::exception &) {
                        }
                        const auto datRead = analysis->anlzFiles.find("DAT");
                        if (stampNow != stamp || datRead == analysis->anlzFiles.end()
                            || hashing::toHex(hashing::Sha256::of(datRead->second)) != shaOfFile(dat)) {
                            summary.changedWhileRead++;
                            note(who + ": changed on the stick while it was read: kept on the next run");
                            continue;
                        }
                    }
                    if (analysis && leftOut.empty()) {
                        readHere.emplace(setKey, *analysis);
                    }
                }
                // A file left out is named on the run that reads it, and on
                // every skipped run after (above). Its stamp is kept all the
                // same: the next run compares the same files and skips them,
                // so a damaged .EXT does not keep a Save pending; one
                // rewritten since is read again.
                for (const std::string &part : leftOut) {
                    summary.partsLeftOut++;
                    note(who + ": left out " + part);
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
                stamp = engineAnalysisStamp(*engineRows, engineDir, id, &error);
                if (stamp.empty()) {
                    if (!error.empty()) {
                        summary.unreadable++;
                        note(who + ": " + error);
                    }
                    continue;
                }
                if (sameAudio && kept->sourceStamp == stamp) {
                    done.insert(row.format);
                    summary.analysesUnchanged++;
                    continue;
                }
                damagedRecord();
                analysis = readEngineAnalysisForBackup(*engineRows, engineDir, id, audioBytes, &error);
                if (options.afterSetRead) {
                    options.afterSetRead(row.sourceId);
                }
                if (analysis) {
                    // Checked again, as a rekordbox set is: a row a save
                    // rewrote while it was read is kept next run.
                    std::string again;
                    if (engineAnalysisStamp(*engineRows, engineDir, id, &again) != stamp) {
                        summary.changedWhileRead++;
                        note(who + ": changed on the stick while it was read: kept on the next run");
                        continue;
                    }
                }
            } else {
                continue;
            }
            if (!analysis) {
                if (!error.empty()) {
                    summary.unreadable++;
                    note(who + ": " + error);
                }
                continue;
            }
            analysis->stickFile = stickFile;
            done.insert(row.format);
            summary.analysesRead++;
            toKeep = true;
            if (run) {
                run->add(rowId, *analysis, stamp);
            }
        }
        summary.tracksToKeep += toKeep ? 1 : 0;
    }
    if (!run) {
        return summary;
    }
    // A cancelled run keeps what it read: it is as good as it was.
    const auto intake = run->commit();
    summary.analysesAdded = intake.recordsAdded;
    summary.filesAdded = intake.filesAdded;
    summary.bytesAdded = intake.bytesAdded;
    summary.recordsLeftOut = intake.recordsLeftOut;
    for (const std::string &line : intake.leftOut) {
        note(line + ": not kept this run");
    }
    summary.partsSwept = store.sweepAnalysisParts();
    return summary;
}

}  // namespace seabass::infrastructure::local
