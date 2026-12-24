// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/engine_open_for_reading.hpp"
#include "infrastructure/database_read_copy.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <limits>
#include <optional>

#include <djinterop/djinterop.hpp>
#include <djinterop/engine/v3/beat_data_blob.hpp>
#include <djinterop/engine/v3/track_data_blob.hpp>

#include "infrastructure/engine/engine_blob_check.hpp"

namespace seabass::infrastructure::engine
{

namespace
{

// The rate the markers and the tempo give away (see sampleRateOf()), or 0
// when it is no rate audio files really have.
double impliedSampleRate(double firstOffset, std::int64_t firstIndex, double lastOffset, std::int64_t lastIndex,
                         std::optional<double> bpm)
{
    if (!bpm || *bpm <= 0.0 || lastIndex <= firstIndex) {
        return 0.0;
    }
    const double samplesPerBeat = (lastOffset - firstOffset) / static_cast<double>(lastIndex - firstIndex);
    const double implied = samplesPerBeat * *bpm / 60.0;
    for (const double rate : {44100.0, 48000.0, 88200.0, 96000.0, 22050.0, 32000.0, 176400.0, 192000.0}) {
        if (std::abs(implied - rate) <= rate * 0.01) {
            return rate;
        }
    }
    return 0.0;
}

// The markers are in samples, so the grid is only as good as the sample
// rate. Engine records it in the track's data blob -- but libdjinterop
// cannot read every shape of that blob and throws on the ones it cannot
// (a fifth of the committed fixture's analysed tracks). The grid itself
// then gives the rate away: samples per beat, against the tempo Engine
// recorded, is samples per second. Taken only when it lands within a
// hundredth of a rate audio files really have; anything else is a guess,
// and a grid that drifts is worse than none. A damaged trackData
// (EngineBlobGuard) is not read at all (`readRecorded` false): its rate is
// worked out the same way.
double sampleRateOf(const djinterop::track &track, const std::vector<djinterop::beatgrid_marker> &markers,
                    bool readRecorded)
{
    try {
        if (const std::optional<double> recorded = readRecorded ? track.sample_rate() : std::nullopt;
            recorded && *recorded > 0.0) {
            return *recorded;
        }
    } catch (const std::exception &) {
        // Fall through to working it out.
    }
    return impliedSampleRate(markers.front().sample_offset, markers.front().index, markers.back().sample_offset,
                             markers.back().index, track.bpm());
}

std::vector<std::byte> blobBytes(const std::string &text)
{
    std::vector<std::byte> bytes(text.size());
    std::transform(text.begin(), text.end(), bytes.begin(), [](char c) { return static_cast<std::byte>(c); });
    return bytes;
}

// A stored blob through libdjinterop's decoder, nothing where it is not a
// blob, is not safe to hand it (engineBlobDecodable) or does not decode.
template <typename Blob>
std::optional<Blob> decodedBlob(const application::EngineSqlValue &value, EngineBlob column)
{
    if (value.type != application::EngineSqlValue::Type::Blob || !internal::engineBlobDecodable(column, value.bytes)) {
        return std::nullopt;
    }
    try {
        return Blob::from_blob(blobBytes(value.bytes));
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

}  // namespace

std::vector<domain::Beat> beatGridOf(const djinterop::track &track, bool readRecordedRate)
{
    const std::vector<djinterop::beatgrid_marker> engineMarkers = track.beatgrid();
    if (engineMarkers.size() < 2) {
        return {};
    }
    const double sampleRate = sampleRateOf(track, engineMarkers, readRecordedRate);
    if (sampleRate <= 0.0) {
        return {};
    }
    std::vector<domain::BeatGridMarker> markers;
    for (const auto &marker : engineMarkers) {
        markers.push_back({marker.index, marker.sample_offset / sampleRate * 1000.0});
    }
    double durationMs = 0.0;
    if (const auto duration = track.duration()) {
        durationMs = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(*duration).count());
    }
    return domain::beatsInOrder(domain::beatsFromMarkers(std::move(markers), durationMs));
}

BeatGridFromColumns beatGridOfColumns(const application::EngineAnalysisColumns &columns)
{
    BeatGridFromColumns out;
    const auto beatData = decodedBlob<djinterop::engine::v3::beat_data_blob>(columns.beatData, EngineBlob::BeatData);
    // The grid the player plays by, as track::beatgrid() reads it.
    if (!beatData || beatData->adjusted_beat_grid.size() < 2) {
        return out;
    }
    const auto &markers = beatData->adjusted_beat_grid;
    // A beat number is stored in 64 bits and the grid counts in an int: one
    // beyond it would wrap and pin the grid to a beat it does not name.
    // (Numbers absurd but inside it are beatsFromMarkers()'s to refuse.)
    for (const auto &marker : markers) {
        if (marker.beat_number > std::numeric_limits<int>::max() || marker.beat_number < std::numeric_limits<int>::min()) {
            return out;
        }
    }
    const auto trackData = decodedBlob<djinterop::engine::v3::track_data_blob>(columns.trackData, EngineBlob::TrackData);
    // The rate the row records: trackData's, else the one beatData holds
    // beside its markers (libdjinterop writes the two together).
    double sampleRate = trackData && trackData->sample_rate > 0.0 ? trackData->sample_rate
                        : beatData->sample_rate > 0.0             ? beatData->sample_rate
                                                                  : 0.0;
    out.rateRecorded = sampleRate > 0.0;
    if (sampleRate <= 0.0) {
        std::optional<double> bpm;
        if (columns.bpm.type == application::EngineSqlValue::Type::Real) {
            bpm = columns.bpm.real;
        } else if (columns.bpm.type == application::EngineSqlValue::Type::Integer) {
            bpm = static_cast<double>(columns.bpm.integer);
        }
        sampleRate = impliedSampleRate(markers.front().sample_offset, markers.front().beat_number,
                                       markers.back().sample_offset, markers.back().beat_number, bpm);
    }
    if (sampleRate <= 0.0) {
        return out;
    }
    out.sampleRate = sampleRate;
    std::vector<domain::BeatGridMarker> inMs;
    for (const auto &marker : markers) {
        inMs.push_back({static_cast<int>(marker.beat_number), marker.sample_offset / sampleRate * 1000.0});
    }
    const double samples = trackData && trackData->samples > 0 ? static_cast<double>(trackData->samples) : beatData->samples;
    const double durationMs = samples > 0.0 ? samples / sampleRate * 1000.0 : 0.0;
    out.beats = domain::beatsInOrder(domain::beatsFromMarkers(std::move(inMs), durationMs));
    return out;
}

std::vector<domain::Beat> readBeatGrid(const std::string &engineLibraryPath, const std::string &trackSourceId)
{
    try {
        const std::int64_t id = std::stoll(trackSourceId);
        // From a copy when a read would write beside m.db (#110).
        const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
        // Not from a damaged blob (EngineBlobGuard), nor while one may be
        // half written; read unchecked only where the check cannot run.
        // Checked in the database the decode reads (the copy, when there
        // is one), before anything opens it read-write, which would roll
        // a hot journal back and then read what it left.
        std::string error;
        const std::optional<EngineBlobs> damaged = EngineBlobGuard(read.rootUtf8()).damaged(id, &error);
        // A damaged beatData leaves no grid; a damaged trackData only its
        // recorded rate, which the markers then give, as for a record
        // libdjinterop cannot read.
        if (damaged ? contains(*damaged, EngineBlob::BeatData) : !engineBlobGuardFailureReadsUnchecked(error)) {
            return {};
        }
        const bool rateReadable = !damaged || !contains(*damaged, EngineBlob::TrackData);
        if (!engineExistsForReading(read)) {
            return {};
        }
        auto db = openEngineForReading(read);
        std::optional<djinterop::track> track = db.track_by_id(id);
        return track ? beatGridOf(*track, rateReadable) : std::vector<domain::Beat>{};
    } catch (const std::exception &) {
        return {};
    }
}

std::map<std::string, std::vector<domain::Beat>> readBeatGrids(const std::string &engineLibraryPath,
                                                              const std::vector<std::string> &trackSourceIds,
                                                              const std::function<bool()> &stop, std::string *error,
                                                              std::vector<std::string> *unreadable)
{
    std::map<std::string, std::vector<domain::Beat>> grids;
    try {
        // As readBeatGrid(), each step once: the copy when a read would
        // write beside m.db (#110), the guard against damaged blobs in the
        // database the decode reads, then the database itself.
        const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
        EngineBlobGuard guard(read.rootUtf8());
        if (!engineExistsForReading(read)) {
            if (error) {
                *error = "the Engine library has no database";
            }
            return grids;
        }
        auto db = openEngineForReading(read);
        // A lock is not about one track: the rest would wait it out one
        // after the other. They are named unreadable together.
        const auto locked = [&](const std::string &sourceId, const std::string &why) {
            if (engineBlobGuardFailureReadsUnchecked(why)) {
                return false;
            }
            if (unreadable) {
                unreadable->insert(unreadable->end(), std::find(trackSourceIds.begin(), trackSourceIds.end(), sourceId),
                                   trackSourceIds.end());
            }
            if (error) {
                *error = why;
            }
            return true;
        };
        for (const std::string &sourceId : trackSourceIds) {
            if (stop && stop()) {
                break;
            }
            try {
                const std::int64_t id = std::stoll(sourceId);
                std::string guardError;
                const std::optional<EngineBlobs> damaged = guard.damaged(id, &guardError);
                if (!damaged && locked(sourceId, guardError)) {
                    return grids;
                }
                if (damaged && contains(*damaged, EngineBlob::BeatData)) {
                    if (unreadable) {
                        unreadable->push_back(sourceId);
                    }
                    continue;
                }
                const bool rateReadable = !damaged || !contains(*damaged, EngineBlob::TrackData);
                if (std::optional<djinterop::track> track = db.track_by_id(id)) {
                    std::vector<domain::Beat> beats = beatGridOf(*track, rateReadable);
                    if (!beats.empty()) {
                        grids.emplace(sourceId, std::move(beats));
                    }
                }
            } catch (const std::exception &e) {
                if (locked(sourceId, e.what())) {
                    return grids;
                }
                // This track's grid cannot be read: it has none here, and
                // a caller that asks is told it could not be read.
                if (unreadable) {
                    unreadable->push_back(sourceId);
                }
            }
        }
    } catch (const std::exception &e) {
        if (error) {
            *error = e.what();
        }
    }
    return grids;
}

}  // namespace seabass::infrastructure::engine
