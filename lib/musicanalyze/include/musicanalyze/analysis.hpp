// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief Analyzing a track in one call or in pieces: Analysis, analyze(), Analyzer.

#pragma once

#include <memory>
#include <span>
#include <stop_token>

#include "musicanalyze/export.hpp"
#include "musicanalyze/grid.hpp"
#include "musicanalyze/key.hpp"
#include "musicanalyze/version.hpp"
#include "musicanalyze/waveform.hpp"

namespace musicanalyze
{

/// Everything the library makes of a track's audio, from one set of
/// samples (grid, tempo, key, waveform): the one call for whoever has a
/// decoded track and wants it analyzed. What is analyzed how is decided
/// here, so a caller gets every improvement by building against a newer
/// version and changes nothing.
struct MUSICANALYZE_EXPORT Analysis
{
    /// The beat grid, on the samples' timeline: sample 0 at 0 ms. Its
    /// `error` says why there is none; no beats and no error is a track
    /// with no beat the analyzer could find (speech, ambience).
    /// `usualBpm` is its tempo as one number, `shape` says whether its
    /// spacing changes, `confidence` how much of the track it explains.
    BeatGridAnalysis grid;
    /// The musical key, where one could be read; keyName() spells it as
    /// DJ libraries do ("Fm", "Db"). `margin` tells a clear key from a
    /// close call.
    KeyAnalysis key;
    /// 150 entries a second. Empty where the sample rate is too low to
    /// measure one (WaveformLowestSampleRateHz), and its `error` says so;
    /// the grid does not depend on it.
    Waveform waveform;
    /// What made each part (version.hpp): to be kept beside the result
    /// by whoever stores it. The same numbers as each part's own
    /// `revision`, gathered for convenience.
    Revisions revisions;
};

/// \brief The one call for a whole track's audio.
/// \param samples Mono audio, full scale 1.0; read once and not kept. No
/// samples is an error in the grid, the key and the waveform part.
/// \param sampleRateHz The rate of `samples`, in Hz.
/// \param options How the grid is looked for: its tempo range says which
/// tempo is the beat where half or double would do as well (the default
/// suits most music; drum and bass at its faster tempo wants about 88 to
/// 175), its shape whether a moving tempo is followed.
/// \param stop A stop to ask for from another thread (std::stop_source,
/// std::jthread): once it is requested the call returns as soon as it
/// can, with AnalysisError::Cancelled and no result, as cancel() does
/// for the streaming class. The default is never requested. Since 0.11.
/// \return Everything the library makes of the audio: grid, tempo, key,
/// waveform, and the revisions that made them. Times in the result are
/// milliseconds from the first sample, tempo is in beats per minute;
/// each part's `error` says why there is none.
/// \since 0.1 (named analyse() until 0.3)
///
/// A free function with no shared state: reentrant, calls from several
/// threads at once are safe, each on its own audio.
MUSICANALYZE_EXPORT Analysis analyze(std::span<const float> samples, int sampleRateHz, const GridOptions &options = {}, std::stop_token stop = {});

/// The same of audio that comes in pieces, a decoder's buffers say: feed()
/// them in order, of any length, then finish(). The result is the one
/// analyze() gives for the pieces joined (which is this, fed once). What
/// is held meanwhile is a few seconds of audio and what was heard so far
/// (about 45 MB, and 4.3 MB a minute of music), and never the track: a mix
/// of two hours takes under 600 MB, where its samples alone are 1.3 GB.
///
/// It is not thread safe: one Analyzer is used from one thread at a time (it may
/// move between threads between calls); separate Analyzers are independent.
/// It copies what it needs of each piece, so a buffer given to feed() may be
/// reused as soon as the call returns. It is move-only (it owns its state)
/// and a feed() after finish() is ignored. A second finish() gives every
/// part, the grid, the key and the waveform, the error
/// AnalysisError::AlreadyFinished.
///
/// One instance per track, made on the thread that feeds and finishes it
/// (examples/analyze_many_threaded.cpp shows a collection on several):
/// \code
/// // decoder: your own; read() fills a vector with mono float samples
/// // at sampleRateHz and says false at the end.
/// musicanalyze::Analysis result;
/// std::jthread worker([&] {
///     musicanalyze::Analyzer analyzer(sampleRateHz);
///     std::vector<float> piece;
///     while (decoder.read(piece)) {
///         analyzer.feed(piece);
///     }
///     result = analyzer.finish();
/// });
/// worker.join();  // orders the threads: result is read only after it
/// use(result);     // a plain value, readable on this thread now
/// \endcode
/// Never share one instance between threads; cancel() is the one call
/// that may come from another.
/// \since 0.2 (named Analyser until 0.3)
class MUSICANALYZE_EXPORT Analyzer
{
public:
    /// \brief Analyzes audio at `sampleRateHz`, the grid looked for with `options`.
    /// \param sampleRateHz The rate of the audio fed, in Hz.
    /// \param options Which tempos may come out and the grid's shape.
    /// \param cachePolicy Whether finish() lets go of its thread's
    /// transform cache (CachePolicy); kept by default. Since 0.11.
    /// \since 0.2
    explicit Analyzer(int sampleRateHz, const GridOptions &options = {}, CachePolicy cachePolicy = CachePolicy::KeepForThread);
    /// Destroys the analyzer.
    ~Analyzer();
    /// Moves the analyzer; the one moved from gives
    /// no result: finish() gives AnalysisError::AlreadyFinished, and cancel() does nothing.
    Analyzer(Analyzer &&) noexcept;
    /// Moves the analyzer; the one moved from gives
    /// no result: finish() gives AnalysisError::AlreadyFinished, and cancel() does nothing.
    /// \return This analyzer.
    Analyzer &operator=(Analyzer &&) noexcept;

    /// \brief The next piece of audio, in order, of any length.
    /// \param samples Mono audio, full scale 1.0; copied, so the buffer may
    /// be reused as soon as the call returns.
    /// \since 0.2
    void feed(std::span<const float> samples);
    /// \brief Everything made of what was fed; the analyzer is spent after it.
    /// \return The analysis; each part's `error` says why there is none,
    /// AnalysisError::AlreadyFinished in every part when asked a second time.
    /// \since 0.2
    Analysis finish();
    /// \brief Stops the work as soon as it can; the one call that may come
    /// from another thread.
    ///
    /// It may be called from any thread at any time, also while feed() or
    /// finish() runs on another: a feed() under way returns within a block
    /// of audio, a finish() under way within a step of its longest loops,
    /// and every finish() from then on gives every part, the grid, the key
    /// and the waveform, AnalysisError::Cancelled and no result. Every feed() from then on is ignored. The analyzer is spent
    /// after it. It must not run while the analyzer is moved or destroyed.
    /// \since 0.11
    void cancel() noexcept;

private:
    // One pointer: what the analyzer holds can change without its size
    // changing (docs/binary-compatibility.md).
    class Private;
    std::unique_ptr<Private> d;
};

}  // namespace musicanalyze
