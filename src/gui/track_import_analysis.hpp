// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <memory>
#include <string>

#include "application/ports/cancellation_token.hpp"
#include "domain/pcm_source.hpp"
#include "domain/seabass_grid_analyser.hpp"
#include "gui/edit/changes/import_track_change.hpp"

namespace seabass::gui
{

class AnalysisMemoryGate;

// How many files an import analyses at once on this computer
// (analysisJobsFor: by its cores and their strength, two at least, eight
// at most). Whether the next file may start is asked of the memory that
// is free at that moment (AnalysisMemoryGate), file by file.
int importAnalysisJobs();

// Seabass's own analysis of an audio file for the track import: the file
// is decoded once (openAnalysisPcmSource: FfmpegPcmSource where this
// build has FFmpeg's libraries, QtMultimediaPcmSource otherwise) and
// given to domain::analyseAudio piece by piece as it is decoded, which
// makes grid, tempo, key and waveform. The track is never held whole, so a
// recorded mix of some hours is analysed like any track: 50 MB and
// 3.5 MB a minute (analysis_resources.hpp). Null when the file cannot be
// decoded, was cut short by an error that is not the audio's own damage
// (or by damage before ImportAnalysisShortestReadSeconds of clean audio),
// or this build has no decoder, or went on decoding past
// ImportAnalysisMaxSeconds. A
// grid the analyser could not make leaves the waveform alone in the
// result. A file whose decoder left damage out, ended early without an
// error, or gave up on too much damage is analysed from what was read,
// and the result says so (ImportAnalysis::damagedAudio) where the decoder
// can tell.
//
// Needs a QCoreApplication; through QtMultimediaPcmSource it runs a
// nested event loop in the calling thread. Throws
// application::OperationCancelled on a cancel, which is asked at every
// piece read.
//
// `options`: the tempos a grid may have and its shape (domain::GridOptions).
// The import passes the ones Preferences sets (storedAnalysisGridOptions()).
//
// `whyNot` (where given): empty when an analysis is made; with null, why
// in a DJ's words (NotAnalysedWhy), for the import's result to say beside
// the file.
std::shared_ptr<const ImportAnalysis> analyseForImport(const std::string &audioFile,
                                                       const application::CancellationToken &cancel,
                                                       const domain::GridOptions &options = {}, std::string *whyNot = nullptr);

// A file that goes on decoding past a day of audio is broken, not a
// recording: its analysis is given up, so it cannot run for ever.
inline constexpr double ImportAnalysisMaxSeconds = 24.0 * 3600.0;

// The app's own decoder ends a decode with an error once more than this
// many packets were refused as damaged (MostDamagedPackets in
// infrastructure/audio/ffmpeg_audio_reader.cpp, which is not to change
// without this): a decode that ended on an error after more damage than
// this ended for its damage, and is analysed from what was read.
inline constexpr int ImportAnalysisMostDamagedPackets = 1000;

// Less clean audio than this before the first damage, in a decode that
// stopped for its damage, is not analysed: a grid, a tempo and a key need
// some bars to go by (the analyser gives a grid from about this much),
// and a file that is damaged from its first seconds is not a track with
// a damaged part.
inline constexpr double ImportAnalysisShortestReadSeconds = 10.0;

// analyseForImport() with what it takes from the computer given: `open`
// opens the file's decoder (after the gate let the track in, and after the
// file was measured), `gate` is the memory gate, and a source read past
// `maxSeconds` is given up. The gate's ticket is given back however the
// call ends. analyseForImport() is this with openAnalysisPcmSource(), the
// shared gate and ImportAnalysisMaxSeconds; a test passes its own.
// `whyNot` as there.
std::shared_ptr<const ImportAnalysis> analyseSourceForImport(
    const std::string &audioFile, const std::function<std::unique_ptr<domain::PcmSource>()> &open,
    const application::CancellationToken &cancel, const domain::GridOptions &options, AnalysisMemoryGate &gate,
    double maxSeconds = ImportAnalysisMaxSeconds, std::string *whyNot = nullptr);

}  // namespace seabass::gui
