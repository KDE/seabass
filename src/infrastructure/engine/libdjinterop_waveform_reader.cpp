// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/engine/engine_open_for_reading.hpp"
#include "infrastructure/database_read_copy.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>

#include <djinterop/djinterop.hpp>

#include "infrastructure/engine/engine_blob_check.hpp"

#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"

namespace seabass::infrastructure::engine
{

namespace
{

constexpr size_t TargetPoints = 400;

// Whether the row records the sample rate its beat markers count in:
// the same blob field the catalog reader turns cues into times with,
// where an unrecorded rate is Track::cueRateUnverified. A record
// libdjinterop cannot read records nothing either.
bool sampleRateRecorded(const djinterop::track &track)
{
    try {
        const std::optional<double> rate = track.sample_rate();
        return rate && *rate > 0.0;
    } catch (const std::exception &) {
        return false;
    }
}

}  // namespace

namespace
{

std::vector<domain::WaveformColumn> previewOf(const std::vector<djinterop::waveform_entry> &entries)
{
    if (entries.empty()) {
        return {};
    }

    // Downsample to ~TargetPoints columns by averaging each band separately
    // within each bucket, keeping the low/mid/high split intact.
    std::vector<domain::WaveformColumn> waveform;
    waveform.reserve(TargetPoints);
    size_t bucketSize = std::max<size_t>(1, entries.size() / TargetPoints);
    for (size_t start = 0; start < entries.size(); start += bucketSize) {
        size_t end = std::min(entries.size(), start + bucketSize);
        double lowSum = 0.0, midSum = 0.0, highSum = 0.0;
        size_t count = 0;
        for (size_t i = start; i < end; ++i) {
            lowSum += entries[i].low.value;
            midSum += entries[i].mid.value;
            highSum += entries[i].high.value;
            count++;
        }
        domain::WaveformColumn col;
        if (count > 0) {
            col.low = (lowSum / count) / 255.0;
            col.mid = (midSum / count) / 255.0;
            col.high = (highSum / count) / 255.0;
        }
        waveform.push_back(col);
    }
    return waveform;
}

}  // namespace

namespace
{

// Which of a row's blobs libdjinterop may be handed (EngineBlobGuard):
// m.db's on 2.x and 3.x, p.db's on 1.x. A row that cannot be read
// because the database is locked is not handed over at all (see
// decodableBlobs()).
struct DecodableBlobs
{
    // The overview on 2.x and 3.x, the high-resolution waveform on 1.x.
    bool waveform = true;
    bool beats = true;
    // trackData: the sample rate and count are read from it.
    bool trackData = true;
    // Whether the blobs could be checked at all.
    bool checked = true;
};

DecodableBlobs decodableBlobs(const std::string &engineLibraryPath, std::int64_t trackId)
{
    EngineBlobGuard guard(engineLibraryPath);
    std::string error;
    std::optional<EngineBlobs> damaged = guard.damaged(trackId, &error);
    if (!damaged) {
        // Not a damaged blob: the row could not be read at all. Once more.
        // If the database is still locked (a write under way, SQLite's
        // own "database is locked" / "database table is locked"), or has a
        // hot journal, or cannot be opened (engineBlobGuardFailureReads
        // Unchecked()), nothing is handed over: that is exactly when a
        // blob may be half written, and a decoder that reads past it or
        // loops on it hangs whoever called (the player's load() runs on
        // the GUI thread); every view reads again once the write is over.
        // Any other failure lasts (a schema this reader does not know),
        // and there libdjinterop reads the
        // blobs unchecked as it did before the check, rather than the
        // library never showing a waveform at all.
        damaged = guard.damaged(trackId, &error);
        if (!damaged) {
            if (!engineBlobGuardFailureReadsUnchecked(error)) {
                return {false, false, false, false};
            }
            return {true, true, true, false};
        }
    }
    return {(*damaged & engine_blobs_for::waveform) == 0, !contains(*damaged, EngineBlob::BeatData),
            !contains(*damaged, EngineBlob::TrackData)};
}

}  // namespace

namespace
{

// readTrackAnalysis(), from `read`, which names the Engine Library or the
// read copy standing for it.
domain::TrackAnalysis readTrackAnalysisFrom(const StickDatabaseRead &read, const std::string &trackSourceId,
                                            std::size_t detailUpTo)
{
    domain::TrackAnalysis analysis;
    try {
        const std::string databaseRoot = read.rootUtf8();
        // The blobs checked in the database the decodes read (the copy,
        // when there is one), before anything opens it read-write, which
        // would roll a hot journal back and read what it left.
        const std::int64_t trackId = std::stoll(trackSourceId);
        const DecodableBlobs decodable = decodableBlobs(databaseRoot, trackId);
        if (!decodable.waveform && !decodable.beats && !decodable.trackData) {
            return {};
        }
        bool complete = decodable.checked && decodable.waveform && decodable.beats && decodable.trackData;
        if (!engineExistsForReading(read)) {
            return {};
        }
        auto db = openEngineForReading(read);
        std::optional<djinterop::track> track = db.track_by_id(trackId);
        if (!track) {
            return {};
        }
        // Each half in its own try: a waveform libdjinterop cannot read
        // is no reason to throw the grid away with it, nor the other way.
        if (decodable.waveform) {
            try {
                const std::vector<djinterop::waveform_entry> entries = track->waveform();
                analysis.waveform = previewOf(entries);
                analysis.waveformLook = domain::WaveformLook::Engine;
                analysis.detail.look = domain::WaveformLook::Engine;
                if (!entries.empty() && entries.size() <= detailUpTo) {
                    analysis.detail.columns.reserve(entries.size());
                    for (const djinterop::waveform_entry &entry : entries) {
                        analysis.detail.columns.push_back(
                            {entry.low.value / 255.0, entry.mid.value / 255.0, entry.high.value / 255.0});
                    }
                    // The spacing from trackData, only where it decodes,
                    // and in a try of its own: a trackData libdjinterop
                    // throws on leaves the detail unspaced (msPerColumn
                    // 0), never takes the overview away with it.
                    std::optional<unsigned long long> samples;
                    std::optional<double> rate;
                    if (decodable.trackData) {
                        try {
                            samples = track->sample_count();
                            rate = track->sample_rate();
                        } catch (const std::exception &) {
                            samples.reset();
                            rate.reset();
                        }
                    }
                    if (samples && *samples > 0 && rate && *rate > 0.0) {
                        analysis.detail.msPerColumn = static_cast<double>(*samples) / *rate * 1000.0
                            / static_cast<double>(entries.size());
                    }
                }
            } catch (const std::exception &) {
                complete = false;
                analysis.waveform.clear();
                analysis.detail = {};
                analysis.waveformLook = domain::WaveformLook::Unknown;
            }
        }
        // The grid is placed by the rate trackData records (or works one
        // out), so it needs both blobs. A trackData that does not decode
        // is not read at all, so no rate is known from it, and a grid whose
        // rate is not known is not drawn (#40). (A row whose trackData is
        // NULL is read as ever: libdjinterop gives no rate, and the beat
        // reader works one out from the markers.)
        if (decodable.beats && decodable.trackData) {
            try {
                analysis.beats = beatGridOf(*track);
            } catch (const std::exception &) {
                complete = false;
                analysis.beats.clear();
            }
        }
        analysis.beatRateRecorded = decodable.trackData && sampleRateRecorded(*track);
        analysis.complete = complete;
    } catch (const std::exception &) {
        return {};
    }
    return analysis;
}

}  // namespace

domain::TrackAnalysis readTrackAnalysis(const std::string &engineLibraryPath, const std::string &trackSourceId,
                                        std::size_t detailUpTo)
{
    try {
        // Every open from the shared read copy when a read of the stick's
        // own would write beside m.db (#110).
        const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
        return readTrackAnalysisFrom(read, trackSourceId, detailUpTo);
    } catch (const std::exception &) {
        return {};
    }
}

std::optional<domain::TrackAnalysis> readTrackAnalysisIfReady(const std::string &engineLibraryPath,
                                                              const std::string &trackSourceId, std::size_t detailUpTo)
{
    try {
        const StickDatabaseRead read =
            StickDatabaseRead::engine(engineLibraryPath, StickDatabaseRead::IfNoCopy::GoWithout);
        if (!read.ready()) {
            return std::nullopt;
        }
        return readTrackAnalysisFrom(read, trackSourceId, detailUpTo);
    } catch (const std::exception &) {
        return domain::TrackAnalysis{};
    }
}

bool prepareReadCopy(const std::string &engineLibraryPath)
{
    try {
        const StickDatabaseRead read = StickDatabaseRead::engine(engineLibraryPath);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

std::vector<domain::WaveformColumn> readWaveformPreview(const std::string &engineLibraryPath,
                                                          const std::string &trackSourceId)
{
    return readTrackAnalysis(engineLibraryPath, trackSourceId).waveform;
}

}  // namespace seabass::infrastructure::engine
