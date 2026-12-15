// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "mix_fit_listen.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

#include "analysis_resources.hpp"

#ifdef SEABASS_HAVE_QT_AUDIO
#include "infrastructure/audio/analysis_pcm_source.hpp"
#endif

namespace seabass::gui
{

std::uint64_t mixListenBytesFor(double seconds)
{
    const double minutes = std::max(0.0, seconds) / 60.0;
    return MixListenBaseBytes + static_cast<std::uint64_t>(minutes * musicanalyze::experimental::MixPeakBytesPerMinute);
}

std::optional<musicanalyze::experimental::MixMeasures> listenForMix(const std::vector<domain::Beat> &beats,
                                                      const std::function<std::unique_ptr<domain::PcmSource>()> &open,
                                                      const application::CancellationToken &cancel,
                                                      AnalysisMemoryGate &gate, double expectedSeconds)
{
    cancel.throwIfCancelled();
    markAnalysisThread();
    struct Turn
    {
        AnalysisMemoryGate &gate;
        int ticket;
        ~Turn() { gate.leave(ticket); }
    };
    // The track's peak, in finish(), held back for it before it starts:
    // it comes after the last piece is read, too late to be seen there.
    const double expected = expectedSeconds > 0.0 ? expectedSeconds : musicanalyze::experimental::MixLongestSeconds;
    const Turn turn{gate, gate.enter(cancel, mixListenBytesFor(std::min(expected, musicanalyze::experimental::MixLongestSeconds)))};
    const std::unique_ptr<domain::PcmSource> decoder = open();
    if (!decoder || decoder->sampleRate() <= 0) {
        return std::nullopt;
    }
    const int rate = decoder->sampleRate();
    if (!musicanalyze::experimental::isMixSampleRateSupported(rate)) {
        musicanalyze::experimental::MixMeasures refused;
        refused.error = musicanalyze::AnalysisError::SampleRateUnsupported;
        return refused;
    }
    musicanalyze::experimental::MixMeter meter(rate);
    std::vector<float> piece(16384);
    std::size_t read = 0;
    for (;;) {
        cancel.throwIfCancelled();
        const std::size_t got = decoder->read(piece);
        if (got == 0) {
            break;
        }
        read += got;
        const double seconds = static_cast<double>(read) / rate;
        // A recorded mix of hours is not decoded to its end for an answer
        // known at half an hour.
        if (seconds > musicanalyze::experimental::MixLongestSeconds) {
            musicanalyze::experimental::MixMeasures refused;
            refused.error = musicanalyze::AnalysisError::TooLong;
            return refused;
        }
        const auto held = MixListenBaseBytes
                          + static_cast<std::uint64_t>(seconds / 60.0 * musicanalyze::experimental::MixFedBytesPerMinute);
        gate.noteHeld(turn.ticket, held, mixListenBytesFor(std::max(seconds, expected)), cancel);
        meter.feed(std::span<const float>(piece.data(), got));
    }
    if (!decoder->error().empty() || read == 0) {
        return std::nullopt;
    }
    cancel.throwIfCancelled();
    return meter.finish(beats);
}

std::optional<musicanalyze::experimental::MixMeasures> listenForMix(const std::string &audioFile,
                                                      const std::vector<domain::Beat> &beats,
                                                      const application::CancellationToken &cancel,
                                                      double expectedSeconds)
{
#ifdef SEABASS_HAVE_QT_AUDIO
    return listenForMix(
        beats,
        [&audioFile]() -> std::unique_ptr<domain::PcmSource> {
            return infrastructure::audio::openAnalysisPcmSource(audioFile);
        },
        cancel, AnalysisMemoryGate::shared(), expectedSeconds);
#else
    (void)audioFile;
    (void)beats;
    (void)cancel;
    (void)expectedSeconds;
    return std::nullopt;
#endif
}

}  // namespace seabass::gui
