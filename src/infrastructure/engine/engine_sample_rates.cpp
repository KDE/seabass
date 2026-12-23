// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/engine_sample_rates.hpp"
#include "infrastructure/engine/engine_open_for_reading.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/require_lookable_database.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <unordered_map>

#include <sqlite3.h>

#include <djinterop/djinterop.hpp>

namespace seabass::infrastructure::engine
{

namespace fs = std::filesystem;

namespace
{

fs::path databaseDirectory(const std::string &engineLibraryPath)
{
    return pathFromUtf8(engineLibraryPath) / "Database2";
}

// A row's own sample rate, or nothing. Reading it can throw rather than
// return nothing: a track whose data blob is the wrong length (which is
// how this turns up on a real stick, in the log as "sample_rate
// unreadable") fails inside libdjinterop, and a library full of those
// must still be audited to the end.
// `unreadable` is set when the record could not be decoded, as opposed to
// decoding to no rate. Only the second is a finding: a record Seabass
// cannot decode is one it does not understand -- seven "unreadable" rows on
// a stick a Prime 4 had played turned out to be healthy Engine 3.x records
// with 24 extra bytes -- and nothing is said about what is not understood.
std::optional<double> rateOf(djinterop::track &track, bool &unreadable)
{
    unreadable = false;
    try {
        const auto rate = track.sample_rate();
        if (rate && *rate > 0.0) {
            return rate;
        }
    } catch (const std::exception &e) {
        if (!engineBlobGuardFailureReadsUnchecked(e.what())) {
            throw;  // a lock, not this row: the audit could not be made
        }
        unreadable = true;
    }
    return std::nullopt;
}

// The rows whose PerformanceData has no trackData at all: never analysed
// by a player. Read straight from m.db, read-only, because libdjinterop
// answers "no rate" alike for a missing blob and for a blob holding 0.
// Empty when the schema has no such column (Engine 1.x keeps performance
// data elsewhere), and then every row is audited as before.
std::set<std::int64_t> rowsWithoutTrackData(const std::string &engineLibraryPath)
{
    std::set<std::int64_t> ids;
    const std::string db = pathToUtf8(databaseDirectory(engineLibraryPath) / "m.db");
    sqlite3 *handle = nullptr;
    if (sqlite3_open_v2(db.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close(handle);
        return ids;
    }
    sqlite3_busy_timeout(handle, 5000);
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(handle,
                           "SELECT t.id FROM Track t LEFT JOIN PerformanceData p ON p.trackId = t.id "
                           "WHERE p.trackData IS NULL OR length(p.trackData) = 0;",
                           -1, &stmt, nullptr)
        == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            ids.insert(sqlite3_column_int64(stmt, 0));
        }
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return ids;
}

// The library's rows with a damaged blob (EngineBlobGuard). A database
// still locked fails the run (the caller's catch says so); any other
// failure to check leaves the rows read unchecked, as before, with a
// warning.
std::unordered_map<std::int64_t, EngineBlobs> damagedRows(const std::string &engineLibraryPath,
                                                         application::ProgressReporter &progress)
{
    EngineBlobGuard guard(engineLibraryPath);
    std::string error;
    auto rows = guard.damagedRows(&error);
    if (rows) {
        return std::move(*rows);
    }
    if (!engineBlobGuardFailureReadsUnchecked(error)) {
        throw std::runtime_error("the Engine Library is being written right now (" + error + ")");
    }
    progress.warn("the tracks' blobs could not be checked before they were read (" + error + ")");
    return {};
}

std::string textOf(const std::optional<std::string> &value)
{
    return value ? *value : std::string();
}

}  // namespace

int SampleRateAudit::fixable() const
{
    return static_cast<int>(
        std::count_if(missing.begin(), missing.end(), [](const SampleRateEntry &e) { return e.sampleRateFromFile > 0.0; }));
}

SampleRateAudit auditSampleRates(const std::string &engineLibraryPath, const SampleRateProbe &probe,
                                 const application::CancellationToken &cancel, application::ProgressReporter &progress)
{
    SampleRateAudit audit;
    std::error_code ec;
    if (!fs::is_directory(databaseDirectory(engineLibraryPath), ec)) {
        return audit;  // no Engine library here: not a fault, nothing to say
    }
    try {
        // The library directory, not Database2: libdjinterop appends
        // that itself, and handed the inner path it opens something that
        // answers every read with "SQL logic error".
        // Both reads from the shared read copy when one of the stick's own
        // would write beside m.db (#110); the audio files from the stick.
        const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
        auto db = openEngineForReading(read);
        const auto tracks = db.tracks();
        const std::set<std::int64_t> notAnalysed = rowsWithoutTrackData(read.rootUtf8());
        // The blobs checked in the database the decodes below read: the
        // read copy when there is one.
        const std::unordered_map<std::int64_t, EngineBlobs> damaged = damagedRows(read.rootUtf8(), progress);
        progress.start("Checking sample rates", tracks.size());
        for (djinterop::track track : tracks) {
            cancel.throwIfCancelled();
            // Rows finished before this one; the loop ends rows early.
            progress.tick(static_cast<size_t>(audit.tracksChecked));
            audit.tracksChecked++;
            if (notAnalysed.contains(track.id())) {
                audit.notYetAnalysed++;
                continue;
            }
            // A damaged record is not decoded (it may never come back), and
            // is no finding either, like one libdjinterop cannot decode.
            if (const auto it = damaged.find(track.id());
                it != damaged.end() && (it->second & engine_blobs_for::trackData) != 0) {
                progress.warn("track id=" + std::to_string(track.id()) + ": damaged "
                              + engineBlobNames(it->second & engine_blobs_for::trackData)
                              + " blob, its sample rate was not checked");
                continue;
            }
            bool unreadable = false;
            if (rateOf(track, unreadable) || unreadable) {
                continue;
            }
            SampleRateEntry entry;
            entry.trackId = track.id();
            try {
                entry.title = textOf(track.title());
                entry.artist = textOf(track.artist());
                // Engine stores it relative to the library directory.
                const fs::path relative = pathFromUtf8(track.relative_path());
                entry.trackFile = pathToUtf8(fs::weakly_canonical(pathFromUtf8(engineLibraryPath) / relative, ec));
                if (ec) {
                    entry.trackFile.clear();
                }
            } catch (const std::exception &) {
                // A row too damaged to describe is still a row missing a
                // sample rate; it just cannot be fixed from its file.
            }
            if (probe && !entry.trackFile.empty() && fs::is_regular_file(pathFromUtf8(entry.trackFile), ec)) {
                entry.sampleRateFromFile = probe(entry.trackFile);
            }
            audit.missing.push_back(std::move(entry));
        }
        progress.tick(static_cast<size_t>(audit.tracksChecked));
    } catch (const application::OperationCancelled &) {
        throw;  // a stop, not an unreadable library
    } catch (const std::exception &e) {
        audit.error = std::string("could not read the Engine library: ") + e.what();
    }
    // Fixable first, so a page can offer them without sorting.
    std::stable_partition(audit.missing.begin(), audit.missing.end(),
                          [](const SampleRateEntry &e) { return e.sampleRateFromFile > 0.0; });
    return audit;
}

SampleRateRepair repairSampleRates(const std::string &engineLibraryPath,
                                    const std::vector<SampleRateEntry> &entries,
                                    const std::function<void(const std::string &)> &beforeWrite,
                                    const std::string &databaseFileOverride)
{
    SampleRateRepair result;
    const fs::path database = databaseFileOverride.empty()
        ? databaseDirectory(engineLibraryPath) / "m.db"
        : pathFromUtf8(databaseFileOverride);
    try {
        if (beforeWrite) {
            beforeWrite(pathToUtf8(database));
        }
        // Same again: from <root>/Database2/m.db back up to <root>.
        const std::string libraryPath = pathToUtf8(database.parent_path().parent_path());
        requireLookableDatabase(libraryPath);
        auto db = djinterop::engine::load_database(libraryPath);
        // set_sample_rate() decodes and rewrites every record the rate is
        // in: not on a row where one is damaged (it may never come back),
        // nor while the database is locked. Any other failure to check
        // writes unchecked, as before.
        EngineBlobGuard guard(libraryPath);
        for (const SampleRateEntry &entry : entries) {
            if (entry.sampleRateFromFile <= 0.0) {
                result.skipped++;
                continue;
            }
            std::string error;
            const std::optional<EngineBlobs> damaged = guard.damaged(entry.trackId, &error);
            if (!damaged && !engineBlobGuardFailureReadsUnchecked(error)) {
                // A lock is not about this row: the rest would wait it out
                // one after the other.
                result.error = "could not write the sample rates: " + error;
                return result;
            }
            if (damaged && (*damaged & engine_blobs_for::setSampleRate) != 0) {
                result.skipped++;
                continue;
            }
            // Per row, because the rows this function is given are by
            // definition the damaged ones: a track whose data blob is
            // the wrong length throws inside libdjinterop, and one of
            // those must not take the other nine hundred with it.
            try {
                auto track = db.track_by_id(entry.trackId);
                if (!track) {
                    result.skipped++;  // gone since the audit; not this run's business
                    continue;
                }
                track->set_sample_rate(entry.sampleRateFromFile);
                result.repaired++;
            } catch (const std::exception &e) {
                if (!engineBlobGuardFailureReadsUnchecked(e.what())) {
                    result.error = std::string("could not write the sample rates: ") + e.what();
                    return result;
                }
                result.skipped++;
            }
        }
    } catch (const std::exception &e) {
        // Opening the library failed, so nothing was written: this is the
        // one case where the count really is zero.
        result.error = std::string("could not write the sample rates: ") + e.what();
        result.repaired = 0;
    }
    return result;
}

}  // namespace seabass::infrastructure::engine
