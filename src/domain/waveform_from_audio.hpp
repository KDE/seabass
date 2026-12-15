// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "domain/pcm_source.hpp"
#include "musicanalyze/waveform.hpp"

namespace seabass::domain
{

// The waveform measured from audio is the analysis library's
// (lib/musicanalyze, waveform.hpp, where what it measures is written
// down). Its names under the ones Seabass has used for them.
using musicanalyze::Waveform;
using musicanalyze::reduceWaveform;
using musicanalyze::WaveformEntriesPerSecond;
using musicanalyze::WaveformEntry;
using musicanalyze::waveformEntryCount;
using musicanalyze::measureWaveform;
using musicanalyze::WaveformLowestSampleRateHz;
using musicanalyze::WaveformLowMidEdgeHz;
using musicanalyze::WaveformMidHighEdgeHz;

// The waveform of a source, read to its end in pieces; a source with no
// sample rate, or one too low, gives an empty waveform (its `error` says
// which) and says so in `error`. The source's error, if it stopped on
// one, goes into `error` (when given) and the waveform covers what was
// read: a caller must check it, since a track cut short by a decode error
// is not the whole track.
inline Waveform waveformFromPcm(PcmSource &source, std::string *error = nullptr)
{
    musicanalyze::WaveformMeter meter(source.sampleRate());
    std::vector<float> chunk(16384);
    for (;;) {
        const std::size_t got = source.read(chunk);
        if (got == 0) {
            break;
        }
        meter.feed(std::span<const float>(chunk.data(), got));
    }
    Waveform waveform = meter.finish();
    if (error != nullptr) {
        if (waveform.error == musicanalyze::AnalysisError::NoSampleRate) {
            *error = source.error().empty() ? std::string("the source has no sample rate") : source.error();
        } else if (waveform.error == musicanalyze::AnalysisError::SampleRateTooLow
                   || (waveform.error == musicanalyze::AnalysisError::NoSamples
                       && !musicanalyze::isWaveformSampleRateSupported(source.sampleRate()))) {
            // The library names missing samples before a rate too low, as
            // the grid does; the person is told about the rate either way,
            // as before it had an AnalysisError.
            *error = "the sample rate is too low for a waveform";
        } else {
            *error = source.error();
        }
    }
    return waveform;
}

}  // namespace seabass::domain
