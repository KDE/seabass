// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "application/ports/kept_engine_analysis.hpp"
#include "domain/beat_grid.hpp"

namespace djinterop
{
class track;
}

namespace seabass::infrastructure::engine
{

// The same, of a track of a database that is open already.
// readRecordedRate false: the row's trackData is not read (it is damaged,
// EngineBlobGuard), and the rate is worked out from the markers and the
// tempo, as for a record libdjinterop cannot read.
std::vector<domain::Beat> beatGridOf(const djinterop::track &track, bool readRecordedRate = true);

// A beat grid from the row's stored columns alone, as a kept original
// holds them (application::EngineAnalysisColumns: beatData's markers,
// trackData's rate and length, the tempo): the beats beatGridOf() gives
// for a row holding those columns, up to the length the record gives
// (beatGridOf() takes the row's Track.length, which is not kept, so the
// last beat can differ). The rate is trackData's, else beatData's own;
// `rateRecorded` false where neither gives one and it was worked out from
// the markers and the tempo, as
// domain::TrackAnalysis::beatRateRecorded says it. Empty where beatData
// is not a blob, would not decode, holds fewer than two markers or a beat
// number beyond an int's range.
// Nothing throws.
struct BeatGridFromColumns
{
    std::vector<domain::Beat> beats;
    bool rateRecorded = false;
    // The one the beats are placed at.
    double sampleRate = 0.0;
};
BeatGridFromColumns beatGridOfColumns(const application::EngineAnalysisColumns &columns);

// A track's beat grid from an Engine library. Engine stores markers, not
// beats (see domain::BeatGridMarker), in samples; this gives the beats
// they imply, in milliseconds. Empty when the track is not analysed, or
// anything about it cannot be read.
std::vector<domain::Beat> readBeatGrid(const std::string &engineLibraryPath, const std::string &trackSourceId);

// The same for many tracks, the library opened once: a scan of every
// track's grid (Align Cue Points) otherwise opens the database, and
// checks whether a read copy is needed, once a track, which on a stick
// is most of its time. Each grid as readBeatGrid() gives it, by the id
// asked for; a track with none, or that cannot be read, is left out.
// `stop`, when set, is asked between tracks and ends the read early.
// `error`, when given, says why the library could not be read at all,
// a library with no database included (left empty where it could: a
// track whose grid cannot be read is only left out). `unreadable`, when
// given, gets the ids of the tracks whose grid could not be read (its
// data damaged, or a read that threw), as against those with none.
std::map<std::string, std::vector<domain::Beat>> readBeatGrids(const std::string &engineLibraryPath,
                                                              const std::vector<std::string> &trackSourceIds,
                                                              const std::function<bool()> &stop = {},
                                                              std::string *error = nullptr,
                                                              std::vector<std::string> *unreadable = nullptr);

}  // namespace seabass::infrastructure::engine
