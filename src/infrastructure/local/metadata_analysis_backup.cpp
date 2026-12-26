// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/local/metadata_analysis_backup.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <functional>
#include <memory>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "application/path_key.hpp"
#include "domain/metadata_merge.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_cue_timeline.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/cue_origins_record.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/whole_file.hpp"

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
// be read whole (#296), with the reason in `why`.
std::string shaOfFile(const fs::path &path, std::string *why = nullptr)
{
    const auto bytes = readWholeFile(path, why);
    return bytes ? hashing::toHex(hashing::Sha256::of(*bytes)) : std::string();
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

// Which grids on the stick are Seabass's own, from its analysis ledger.
class SeabassGrids
{
public:
    explicit SeabassGrids(const fs::path &stickRoot)
    {
        std::string error;
        std::string incompleteSince;
        m_ledger = readAnalysisLedger(stickRoot, &error, nullptr, &incompleteSince);
        // No ledger on the stick says nothing either: it may be lost.
        std::error_code ec;
        m_complete = error.empty() && incompleteSince.empty() && fs::exists(paths::stickAnalysisLedger(stickRoot), ec);
    }
    // Whether the ledger has a grid of Seabass's for this file in this
    // library, so its fingerprint is worth working out.
    bool names(const std::string &stickFile, const std::string &library) const
    {
        return !gridOf(stickFile, library).empty();
    }
    // BackedUpAnalysis::seabassGrid for the grid in `analysis`.
    std::optional<bool> madeBySeabass(const BackedUpAnalysis &analysis, const std::string &stickFile) const
    {
        const std::string own = gridOf(stickFile, analysis.library);
        if (!own.empty()) {
            return fingerprintOf(analysis) == own;
        }
        // No line of it in a ledger that lists everything: not Seabass's.
        return m_complete || m_ledger.count(stickFile) ? std::optional<bool>(false) : std::nullopt;
    }

private:
    std::string gridOf(const std::string &stickFile, const std::string &library) const
    {
        const auto entry = m_ledger.find(stickFile);
        if (entry == m_ledger.end()) {
            return {};
        }
        return library == AnalysisLibraryEngine ? entry->second.engineGrid : entry->second.rekordboxGrid;
    }
    static std::string fingerprintOf(const BackedUpAnalysis &analysis)
    {
        if (analysis.engineColumns) {
            return engine::engineGridFingerprint(*analysis.engineColumns);
        }
        const auto dat = analysis.anlzFiles.find("DAT");
        try {
            return dat == analysis.anlzFiles.end()
                       ? std::string()
                       : rekordbox::pqtzGridFingerprint(rekordbox::AnlzFile::fromBytes(dat->second, "the .DAT"));
        } catch (const std::exception &) {
            return {};
        }
    }

    AnalysisLedger m_ledger;
    bool m_complete = false;
};

// `stored`'s cues where Restore Metadata would write them for `row`, on the
// row's library's own timeline (RestoreMetadataChange).
std::vector<domain::CuePoint> storedCuesFor(const domain::Track &stored, const domain::Track &track,
                                            const std::string &format, double rowShiftMs)
{
    if (format != AnalysisLibraryEngine) {
        return engine::backedUpCuesForRekordbox(stored.cues, stored.storedEngineCueShiftMs, track);
    }
    std::vector<domain::CuePoint> cues = domain::withEngineCues(stored.cues, stored.engineCues);
    engine::shiftCuePositions(cues, -stored.storedEngineCueShiftMs.value_or(rowShiftMs));
    return cues;
}

// The stick's block, with the lines of the kept one the backup still needs
// (domain::withLinesKept()). `stored` is the track as the backup has it.
std::string blockWithLinesKept(const std::string &block, const std::string &kept,
                               const std::vector<domain::CatalogRowRef> &rows, const domain::Track &track,
                               const std::function<const domain::Track *()> &storedTrack)
{
    const CueOriginsLookup stick = parseCueOriginsBlock(block);
    const CueOriginsLookup last = parseCueOriginsBlock(kept);
    if (block == kept || stick.status != CueOriginsLookup::Status::Found || last.status != CueOriginsLookup::Status::Found) {
        return block;
    }
    const domain::Track *stored = storedTrack();
    domain::CueOrigins record = stick.record;
    std::set<std::string> libraries;
    for (const domain::CatalogRowRef &row : rows) {
        const bool folded = !track.catalogRows.empty();
        std::vector<domain::CuePoint> cues = folded ? row.cues : track.cues;
        const double shift = folded ? row.cueTimelineShiftMs : track.cueTimelineShiftMs;
        engine::shiftCuePositions(cues, -shift);
        const std::string library = cueOriginsLibraryOf(row.format, row.analysisFile);
        libraries.insert(library);
        record = domain::withLinesKept(record, last.record, library, cues,
                                       stored ? storedCuesFor(*stored, track, row.format, shift)
                                              : std::vector<domain::CuePoint>{});
    }
    // A library the stick has no row of now: nothing says its lines are over.
    std::vector<domain::CueOrigin> gone;
    for (const domain::CueOrigin &line : last.record.cues) {
        if (libraries.count(line.library) == 0
            && std::none_of(record.cues.begin(), record.cues.end(),
                            [&](const domain::CueOrigin &known) { return known.library == line.library; })) {
            gone.push_back(line);
        }
    }
    record.cues.insert(record.cues.begin(), gone.begin(), gone.end());
    return record == stick.record ? block : serializeCueOrigins(record);
}

// The cue origins records on the stick, each file read once.
class StickOrigins
{
public:
    explicit StickOrigins(const fs::path &stickRoot) : m_stickRoot(stickRoot), m_store(stickRoot) {}
    // The block of `key` as the stick has it; nullptr where it has none or
    // it cannot be read (*error says so, once a file).
    const std::string *blockOf(const std::string &key, std::string *error)
    {
        const fs::path path = cueOriginsFile(m_stickRoot, key);
        auto it = m_files.find(path);
        if (it == m_files.end()) {
            it = m_files.emplace(path, std::map<std::string, std::string>{}).first;
            const StickCueOriginsStore::File file = m_store.load(path);
            if (file.status != CueOriginsLookup::Status::None && file.status != CueOriginsLookup::Status::Found) {
                *error = file.error;
            }
            for (const CueOriginsBlock &block : file.content.blocks) {
                if (lookupCueOrigins(file.content, block.key).status == CueOriginsLookup::Status::Found) {
                    it->second[block.key] = block.raw;
                } else {
                    *error = pathToUtf8(path) + ": " + (block.error.empty() ? "a record is damaged" : block.error);
                }
            }
            if (file.content.newerFormat) {
                m_newer = true;
            } else if (file.content.damagedWhole) {
                *error = pathToUtf8(path) + ": " + file.content.error;
            }
        }
        const auto block = it->second.find(key);
        if (block != it->second.end()) {
            return &block->second;
        }
        // Kept by a Seabass before 2fc51b528 under the name's old key, in
        // that key's file (#487): kept here under today's key.
        if (const std::string earlier = earlierCueOriginsKey(key); !earlier.empty()) {
            if (const std::string *before = blockOf(earlier, error)) {
                CueOriginsLookup record = parseCueOriginsBlock(*before);
                if (record.status == CueOriginsLookup::Status::Found) {
                    record.record.pathKey = key;
                    return &(m_moved[key] = serializeCueOrigins(record.record));
                }
            }
        }
        return nullptr;
    }
    // Whether a file read was a newer Seabass's.
    bool newerSeen() const { return m_newer; }

private:
    bool m_newer = false;
    fs::path m_stickRoot;
    StickCueOriginsStore m_store;
    std::map<fs::path, std::map<std::string, std::string>> m_files;
    std::map<std::string, std::string> m_moved;  // blocks found under an earlier key, under today's
};

// Engine's m.db as a read of the stick has it (#467), one read and one
// connection held for as long as the stick's m.db is unchanged: opening
// one per row (the hold, a copy's check, the connection, its schema
// queries) made a run of 3,457 tracks take 82 % longer.
//
// Each now() looks at the stick's files first (StickDatabaseStamp: sizes,
// times and the headers, with SQLite's file change counter and the -wal's
// salts, read as plain files): a save since the read was taken gets a
// fresh one, so the check after a row sees the stick as it is now, never
// only the copy read. The stamp is taken before the read, so a save while
// it was taken makes the next look take it again.
//
// A save that waits for the read (its hold's stop token, #453) gets the
// stick between two rows: letASaveGo() lets go of the read, and the next
// now() takes a fresh one once the save is through.
class HeldEngineRows
{
public:
    HeldEngineRows(fs::path engineDir, fs::path database)
        : m_engineDir(std::move(engineDir))
        , m_database(std::move(database))
    {
    }

    // The rows of the stick's m.db as it is now. Throws when they cannot
    // be opened.
    engine::EngineAnalysisRowAccess &now()
    {
        letASaveGo();
        const StickDatabaseStamp stamp = StickDatabaseStamp::of(m_database);
        if (m_rows && !(stamp == m_stamp)) {
            release();
        }
        if (!m_rows) {
            m_stop = application::CancellationToken();
            m_rows = std::make_unique<engine::EngineAnalysisRowAccess>(StickDatabaseRead::engine(
                pathToUtf8(m_engineDir), StickDatabaseRead::IfNoCopy::Make, ReadFor::Reading, m_stop));
            m_stamp = stamp;
        }
        return *m_rows;
    }

    // Lets go of the stick when a save waits for this read.
    void letASaveGo()
    {
        if (m_rows && m_stop.cancelled()) {
            release();
        }
    }

    // Closes the connection and drops the read, and with it the hold.
    void release() { m_rows.reset(); }

private:
    fs::path m_engineDir;
    fs::path m_database;
    StickDatabaseStamp m_stamp;
    application::CancellationToken m_stop;
    std::unique_ptr<engine::EngineAnalysisRowAccess> m_rows;
};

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

    std::set<std::string> setsCounted;
    const auto countDetailed = [&](const std::string &analyzePath) {
        if (analyzePath.empty() || !setsCounted.insert(application::normalizedPathKey(analyzePath)).second) {
            return;
        }
        for (const char *extension : {"EXT", "2EX"}) {
            try {
                std::error_code sizeEc;
                const auto size = fs::file_size(anlzSetFile(pioneer, analyzePath, extension), sizeEc);
                summary.detailedBytesOnStick += sizeEc ? 0 : static_cast<std::uint64_t>(size);
            } catch (const std::exception &) {
                // A path that names no .DAT: counted as nothing here, named below.
            }
        }
    };

    if (options.countOnly && options.sizesOnly) {
        for (const domain::Track &track : tracks) {
            if (cancel.cancelled()) {
                summary.cancelled = true;
                break;
            }
            for (const domain::CatalogRowRef &row : track.catalogRows) {
                countDetailed(row.analysisFile);
            }
            if (track.catalogRows.empty()) {
                countDetailed(track.analysisFile);
            }
        }
        return summary;
    }

    const fs::path engineDir = engine::engineLibraryPath(stickRoot);
    std::error_code ec;
    const bool engineRows = fs::exists(engine::engineMainDatabasePath(stickRoot), ec);
    // Engine's m.db as a read of the stick has it (#467): a copy where a
    // read of the stick's own would write beside it, held while the stick
    // is unchanged and taken again once a save has written it, which the
    // check after a row then sees.
    HeldEngineRows engineRead(engineDir, engine::engineMainDatabasePath(stickRoot));
    // Engine 1.x keeps its analysis in a shape nothing here reads: none of
    // it is kept, and the run says so once.
    summary.engine1xNotKept = engine::hasOnlyEngine1x(stickRoot);
    const SeabassGrids seabassGrids(stickRoot);
    const std::string stick = MetadataStore::stickKeyOf(options.libraryId, stickRoot);
    const auto newest = SkipAnalysisFilesUnchangedSinceLastRun
                            ? store.newestAnalyses(stick)
                            : std::map<MetadataStore::AnalysisKey, MetadataStore::NewestAnalysis>{};

    const auto note = [&](const std::string &what) { summary.problems.push_back(what); };
    StickOrigins stickOrigins(stickRoot);
    const MetadataStore::CueOriginsBlocks originsKept = store.cueOrigins(stick);
    const auto originsNewer = store.newerCueOrigins(stick);
    MetadataStore::CueOriginsBlocks originsToKeep;
    // The backup's tracks by row, read for the first record that differs.
    std::optional<std::map<std::int64_t, domain::Track>> storedTracks;
    const auto storedTrack = [&](std::int64_t rowId) -> const domain::Track * {
        if (!storedTracks) {
            storedTracks.emplace();
            for (domain::Track &one : store.readAll()) {
                const std::int64_t id = std::stoll(one.sourceId);
                storedTracks->emplace(id, std::move(one));
            }
        }
        const auto found = storedTracks->find(rowId);
        return found == storedTracks->end() ? nullptr : &found->second;
    };
    std::optional<MetadataStore::AnalysisRun> run;
    if (!options.countOnly) {
        run.emplace(store);
    }

    for (std::size_t i = 0; i < tracks.size(); ++i) {
        // Between two tracks, whatever their rows: a save waiting for the
        // read goes first.
        engineRead.letASaveGo();
        if (cancel.cancelled()) {
            summary.cancelled = true;
            break;
        }
        progress.tick(i);
        if (options.countOnly) {
            for (const domain::CatalogRowRef &row : tracks[i].catalogRows) {
                countDetailed(row.analysisFile);
            }
            if (tracks[i].catalogRows.empty()) {
                countDetailed(tracks[i].analysisFile);
            }
        }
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
        if (const std::string key = cueOriginsKeyOf(pathToUtf8(pioneer), track); !key.empty()) {
            std::string error;
            const std::string *block = stickOrigins.blockOf(key, &error);
            if (!error.empty()) {
                note("where Seabass's moved cue points were first: " + error);
            }
            const auto last = originsKept.find({rowId, key});
            if (block && originsNewer.count({rowId, key}) == 0) {
                const std::string now =
                    last == originsKept.end() ? *block : blockWithLinesKept(*block, last->second, rows, track,
                                                                               [&] { return storedTrack(rowId); });
                if (last == originsKept.end() || last->second != now) {
                    originsToKeep[{rowId, key}] = now;
                    if (summary.cueOriginsAt.empty() || summary.cueOriginsAt.back() != i) {
                        summary.cueOriginsAt.push_back(i);
                    }
                }
            }
        }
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
            // An unchanged analysis the ledger now names as Seabass's, its
            // record's mark not known: read again for the mark. Only then,
            // so a ledger lost or damaged pends no Save, and a Seabass grid
            // the DJ changed (known not to be Seabass's) is not read again
            // at every scan.
            const auto markMissing = [&](const auto &readNow) {
                if (kept->seabassGrid.has_value() || !seabassGrids.names(stickFile, row.format)) {
                    return false;
                }
                const std::optional<BackedUpAnalysis> now = readNow();
                return now && seabassGrids.madeBySeabass(*now, stickFile) == true;
            };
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
                // With the detailed waveforms off, a record that has them
                // is as good as one without: turning them off makes nothing
                // to keep again.
                if (sameAudio && (!options.detailedWaveforms || anlzSetStampsMatch(kept->sourceStamp, stamp))
                    && kept->rowTempo == tempoOf(row.bpm)) {
                    const auto *keptDat = partNamed(*kept, "DAT");
                    if (keptDat && !keptDat->sha.empty() && keptDat->sha == shaOfFile(dat) && !markMissing([&]() {
                            std::string ignored;
                            return readAnlzAnalysisForBackup(pioneer, row.format, row.analysisFile, audioBytes,
                                                             &ignored, false);
                        })) {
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
                        std::string why;
                        const std::string shaNow = shaOfFile(dat, &why);
                        if (shaNow.empty()) {
                            // Not known to have changed: it cannot be told.
                            summary.unreadable++;
                            note(who + ": " + pathToUtf8(dat) + " could not be read again to check it (" + why
                                 + "): not kept now, read again on the next run");
                            continue;
                        }
                        const auto datRead = analysis->anlzFiles.find("DAT");
                        if (stampNow != stamp || datRead == analysis->anlzFiles.end()
                            || hashing::toHex(hashing::Sha256::of(datRead->second)) != shaNow) {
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
                engine::EngineAnalysisRowAccess *rows = nullptr;
                try {
                    rows = &engineRead.now();
                } catch (const application::OperationCancelled &) {
                    throw;
                } catch (const std::exception &e) {
                    summary.unreadable++;
                    note(who + ": " + e.what());
                    continue;
                }
                stamp = engineAnalysisStamp(*rows, engineDir, id, &error);
                if (stamp.empty()) {
                    if (!error.empty()) {
                        summary.unreadable++;
                        note(who + ": " + error);
                    }
                    continue;
                }
                if (sameAudio && kept->sourceStamp == stamp && !markMissing([&]() {
                        std::string ignored;
                        return readEngineAnalysisForBackup(*rows, engineDir, id, audioBytes, &ignored);
                    })) {
                    done.insert(row.format);
                    summary.analysesUnchanged++;
                    continue;
                }
                damagedRecord();
                analysis = readEngineAnalysisForBackup(*rows, engineDir, id, audioBytes, &error);
                rows = nullptr;  // now() below may take the read again
                if (options.afterSetRead) {
                    options.afterSetRead(row.sourceId);
                }
                if (analysis) {
                    // Checked again, as a rekordbox set is: a row a save
                    // rewrote while it was read is kept next run. From
                    // the stick as it is now, not the copy just read.
                    std::string again;
                    bool changed = true;
                    try {
                        changed = engineAnalysisStamp(engineRead.now(), engineDir, id, &again) != stamp;
                    } catch (const application::OperationCancelled &) {
                        throw;
                    } catch (const std::exception &) {
                        // Not to be read again now: kept on the next run.
                    }
                    if (changed) {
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
            analysis->stick = stick;
            analysis->stickLabel = options.stickLabel;
            analysis->seabassGrid = seabassGrids.madeBySeabass(*analysis, stickFile);
            done.insert(row.format);
            summary.analysesRead++;
            toKeep = true;
            if (run) {
                run->add(rowId, *analysis, stamp);
            }
        }
        summary.tracksToKeep += toKeep ? 1 : 0;
        if (toKeep) {
            summary.analysesAt.push_back(i);
        }
    }
    // Nothing more is read off the stick.
    engineRead.release();
    summary.cueOriginsKept = static_cast<int>(originsToKeep.size());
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
    store.keepCueOrigins(stick, originsToKeep);
    if (stickOrigins.newerSeen() && store.firstNewerCueOriginsOn(stick)) {
        note("a newer Seabass noted where moved cue points were first on this stick: those notes are not backed up here");
    }
    summary.partsSwept = store.sweepAnalysisParts();
    return summary;
}

}  // namespace seabass::infrastructure::local
