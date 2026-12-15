// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/beat_grid.hpp"
#include "domain/pcm_source.hpp"
#include "musicanalyze/experimental/mix.hpp"

namespace seabass::gui
{

class AnalysisMemoryGate;

// Decodes an audio file once and takes its mix measures on the grid its
// library gives it (musicanalyze::experimental::MixMeter, fed piece by piece as the
// decoder gives them). The file is only read.
//
// Measures with an error where the track cannot be measured: "too
// short", or "too long" for one past musicanalyze::experimental::MixLongestSeconds,
// whose decoding stops there. nullopt where the file cannot be decoded
// or was cut short by a decode error: that is about the moment (a stick
// pulled, a decoder missing), not the file. Throws
// application::OperationCancelled on a cancel, asked at every piece.
//
// `open` opens the file's decoder after the gate let the file in; the
// gate's ticket is given back however the call ends. The gate is told
// the pass's own cost, not an analysis's: the meter's peak in finish()
// for `expectedSeconds` of audio (the track's length as its library
// says; musicanalyze::experimental::MixLongestSeconds, the most it may take, where
// unknown) is held back before the track starts, and what the meter
// holds is told as it is fed.
std::optional<musicanalyze::experimental::MixMeasures> listenForMix(const std::vector<domain::Beat> &beats,
                                                      const std::function<std::unique_ptr<domain::PcmSource>()> &open,
                                                      const application::CancellationToken &cancel,
                                                      AnalysisMemoryGate &gate, double expectedSeconds = 0.0);

// The same through the decoder the import's analysis uses
// (openAnalysisPcmSource) and the shared memory gate. nullopt in a build
// without a decoder.
std::optional<musicanalyze::experimental::MixMeasures> listenForMix(const std::string &audioFile,
                                                      const std::vector<domain::Beat> &beats,
                                                      const application::CancellationToken &cancel,
                                                      double expectedSeconds = 0.0);

// What listening to a track of `seconds` takes at its most: a base for
// the decoder and the meter's own (MixListenBaseBytes) and the meter's
// peak, musicanalyze::experimental::MixPeakBytesPerMinute a minute (measured: 46 MB
// for two minutes, 196 MB for ten).
inline constexpr std::uint64_t MixListenBaseBytes = 16ull * 1024 * 1024;
std::uint64_t mixListenBytesFor(double seconds);

}  // namespace seabass::gui
