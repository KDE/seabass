// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief The three-band waveform of a track: Waveform, measureWaveform(), WaveformMeter, reduceWaveform().

#pragma once

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <memory>
#include <span>
#include <stop_token>
#include <vector>

#include "musicanalyze/error.hpp"
#include "musicanalyze/export.hpp"
#include "musicanalyze/version.hpp"

namespace musicanalyze
{

/// A track's waveform measured from its audio, at the resolution a
/// Pioneer player scrolls it by: 150 entries a second, the rate of
/// rekordbox's PWV3, PWV5 and PWV7 sections. A first version, to be
/// replaced behind the same interface: plain filters and plain levels,
/// no tuning beyond the few numbers measured below.
///
/// Three bands, split by Linkwitz-Riley crossovers (two second-order
/// Butterworth filters in a row, so the bands sum back to the signal
/// with no bump at an edge):
///
///   low   below 150 Hz       kick and bass
///   mid   150 Hz to 2 kHz    snare body, vocals, most melodic content
///   high  above 2 kHz        hats, cymbals, the top of a snare
///
/// \details
/// The edges come from comparing rekordbox 7's own PWV7 bytes with the
/// audio of 28 tracks of a private collection, cut into the same 150 a
/// second: the low byte follows the level below 100 Hz most closely and
/// its correlation falls below the mid byte's between 130 and 160 Hz; the
/// mid byte follows 250 Hz to 1.6 kHz and falls below the high byte
/// between 1.6 and 2 kHz. Round numbers inside those ranges, not a fit.
inline constexpr int WaveformEntriesPerSecond = 150;
/// The edge between the low and the mid band.
inline constexpr double WaveformLowMidEdgeHz = 150.0;
/// The edge between the mid and the high band.
inline constexpr double WaveformMidHighEdgeHz = 2000.0;
/// The lowest sample rate a waveform is measured at. Below it the 2 kHz
/// edge comes too near half the rate, and at 4 kHz and under the filters
/// no longer hold: every level would stick at 1. No file a DJ plays is
/// sampled that low, so such a source gives an empty waveform and the
/// error AnalysisError::SampleRateTooLow.
inline constexpr int WaveformLowestSampleRateHz = 8000;

/// \brief Whether a waveform is measured from audio at this rate.
/// \param sampleRateHz The rate to ask about, in Hz.
/// \return True from WaveformLowestSampleRateHz up; a caller can ask before
/// it decodes a whole file for AnalysisError::SampleRateTooLow.
/// \since 0.9
MUSICANALYZE_EXPORT bool isWaveformSampleRateSupported(int sampleRateHz);

/// One entry: each level 0 to 1.
struct MUSICANALYZE_EXPORT WaveformEntry
{
    /// The low band's RMS level, times the square root of 2 so a full-scale
    /// sine in that band reads 1; louder clips at 1.
    float low = 0.0f;
    /// The mid band's level, as `low`.
    float mid = 0.0f;
    /// The high band's level, as `low`.
    float high = 0.0f;
    /// The loudest sample of the entry, whatever its frequency: how tall a
    /// single-color waveform is drawn there.
    float overall = 0.0f;
};

/// A waveform as measured: its entries, and the audio they came from.
/// \since 0.9 (named AudioWaveform before)
struct MUSICANALYZE_EXPORT Waveform
{
    /// Entry i covers the samples from i * rate / 150 (rounded down) to
    /// the next entry's first, so the last one may be short.
    std::vector<WaveformEntry> entries;
    /// The rate the entries were measured at.
    int sampleRateHz = 0;
    /// How many samples the entries cover.
    std::uint64_t sampleCount = 0;
    /// Why there are no entries, where that is not the audio's doing:
    /// NoSampleRate, NoSamples, SampleRateTooLow (under
    /// WaveformLowestSampleRateHz), or AlreadyFinished from a spent
    /// WaveformMeter. Silence is no error: its entries are all 0.
    /// \since 0.8
    AnalysisError error = AnalysisError::None;
    /// The WaveformRevision that made the result.
    /// \since 0.9
    int revision = WaveformRevision;

    /// \brief Whether the waveform was measured.
    /// \return True where `error` is AnalysisError::None.
    /// \since 0.8
    bool isValid() const;
};

/// \brief How many entries `sampleCount` samples make.
/// \param sampleCount How many samples the audio has.
/// \param sampleRateHz The rate of the audio, in Hz.
/// \return The entry count, 0 for a `sampleRateHz` of 0 or less: every started 1/150 s counts. rekordbox's PWV3
/// has exactly this many, with the sample count it stores for an MP3 in
/// PVBR, on 1309 of 1312 MP3 tracks measured (the other three are one
/// entry short, all on an exact boundary).
/// \since 0.1
MUSICANALYZE_EXPORT std::size_t waveformEntryCount(std::uint64_t sampleCount, int sampleRateHz);

/// \brief Measures a waveform in one pass.
/// \param samples Mono audio, full scale 1.0; read once and not kept.
/// \param sampleRateHz The rate of `samples`, in Hz.
/// \param stop A stop to ask for from another thread (std::stop_source,
/// std::jthread): once it is requested the call returns as soon as it
/// can, with AnalysisError::Cancelled and no result, as cancel() does
/// for the streaming class. The default is never requested. Since 0.11.
/// \return The waveform. No samples, no sample rate, or one under
/// WaveformLowestSampleRateHz gives an empty waveform, and `error` says
/// which. A sample that is no number (a decoder's slip) counts as
/// silence: left in, the filters would carry it through the rest of the
/// track.
/// \since 0.1 (named waveformFromSamples() until 0.9)
MUSICANALYZE_EXPORT Waveform measureWaveform(std::span<const float> samples, int sampleRateHz, std::stop_token stop = {});

/// \brief The waveform of audio that comes in pieces.
///
/// feed() the pieces in order, of any length, then finish(). The waveform is
/// the one measureWaveform() makes of the pieces joined, and what is
/// held meanwhile is the waveform so far and no audio. A rate under
/// WaveformLowestSampleRateHz: nothing is measured and finish() gives an
/// empty waveform with the error AnalysisError::SampleRateTooLow. A second
/// finish(), or one of a meter moved from, gives
/// AnalysisError::AlreadyFinished (AnalysisError::Cancelled after
/// cancel()); a feed() after finish() is ignored.
///
/// It is not thread safe: use one instance from one thread at a time (it may
/// move between threads between calls); separate instances are
/// independent.
///
/// One instance per track, made on the thread that feeds and finishes it
/// (examples/analyze_many_threaded.cpp shows a collection on several):
/// \code
/// // decoder: your own; read() fills a vector with mono float samples
/// // at sampleRateHz and says false at the end.
/// musicanalyze::Waveform result;
/// std::jthread worker([&] {
///     musicanalyze::WaveformMeter meter(sampleRateHz);
///     std::vector<float> piece;
///     while (decoder.read(piece)) {
///         meter.feed(piece);
///     }
///     result = meter.finish();
/// });
/// worker.join();  // orders the threads: result is read only after it
/// use(result);     // a plain value, readable on this thread now
/// \endcode
/// Never share one instance between threads; cancel() is the one call
/// that may come from another.
/// \since 0.1
class MUSICANALYZE_EXPORT WaveformMeter
{
public:
    /// \brief The waveform meter for audio at `sampleRateHz`.
    /// \param sampleRateHz The rate of the audio fed, in Hz.
    /// \since 0.1
    explicit WaveformMeter(int sampleRateHz);
    /// Destroys the meter.
    ~WaveformMeter();
    /// Moves the meter; the one moved from gives
    /// no result: finish() gives AnalysisError::AlreadyFinished, or AnalysisError::Cancelled after cancel().
    WaveformMeter(WaveformMeter &&) noexcept;
    /// Moves the meter; the one moved from gives
    /// no result: finish() gives AnalysisError::AlreadyFinished, or AnalysisError::Cancelled after cancel().
    /// \return This meter.
    WaveformMeter &operator=(WaveformMeter &&) noexcept;

    /// \brief The next piece of audio, in order, of any length.
    /// \param samples Mono audio, full scale 1.0; copied, so the buffer may
    /// be reused as soon as the call returns.
    /// \since 0.1
    void feed(std::span<const float> samples);
    /// \brief The waveform of everything fed; the meter is spent after it.
    /// \return The waveform; empty, and `error` says why, where there was
    /// no sample rate, it was under WaveformLowestSampleRateHz, nothing was
    /// fed, or the meter was spent already.
    /// \since 0.1
    Waveform finish();
    /// \brief Stops the work as soon as it can; the one call that may come
    /// from another thread.
    ///
    /// It may be called from any thread at any time, also while feed() or
    /// finish() runs on another: a feed() under way returns within a block
    /// of audio, a finish() under way within a step of its longest loops,
    /// and every finish() from then on gives AnalysisError::Cancelled and
    /// no result. Every feed() from then on is ignored. The meter is spent
    /// after it. It must not run while the meter is moved or destroyed.
    /// \since 0.11
    void cancel() noexcept;

private:
    class State;
    std::unique_ptr<State> m_state;
    // Set by cancel(), from any thread; outside the state, which finish()
    // lets go of while cancel() may still be called.
    std::atomic<bool> m_cancelled{false};
};

/// \brief The waveform squeezed (or stretched) into `columns` columns.
/// \param entries The entries of a measured waveform, or any run of them
/// (a vector, an array, a part of either).
/// \param columns How many columns to make; 0 gives an empty result.
/// \return One entry a column, each the mean of the entries it covers, for
/// the fixed-size previews (rekordbox writes 400, 100 and 1200 columns
/// whatever the track's length). Empty in: empty out.
/// \since 0.1
/// \details
/// Column j covers entries j * n / columns up to (j + 1) * n / columns, at least
/// one. Means rather than peaks: rekordbox's 1200-column PWV6 follows the
/// mean of its own PWV7 over the same span (correlation 0.96, 0.81, 0.74
/// for low, mid and high over 200 tracks) more closely than the peak
/// (0.88, 0.49, 0.48).
MUSICANALYZE_EXPORT std::vector<WaveformEntry> reduceWaveform(std::span<const WaveformEntry> entries, std::size_t columns);

}  // namespace musicanalyze
