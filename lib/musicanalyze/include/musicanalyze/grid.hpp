// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief The beat grid of a track: TempoRange, GridShape, GridOptions, BeatGridAnalysis, analyzeBeatGrid(), BeatGridAnalyzer, usualBpm().

#pragma once

#include <atomic>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "musicanalyze/beat.hpp"
#include "musicanalyze/cache.hpp"
#include "musicanalyze/error.hpp"
#include "musicanalyze/export.hpp"
#include "musicanalyze/version.hpp"

namespace musicanalyze
{

/// The tempos an analysis may give out, like the "BPM range" of rekordbox
/// and of every DJ program: whether a track is at 87 or at 174 BPM is not
/// in the audio (the studies say so, and so do the numbers this was built
/// on), it is in what the DJ plays. A tempo found outside the range is taken as its double or
/// its half inside it (what is given out can still be a hair outside:
/// the ends have half a percent of room, and the later corrections move a
/// period by under a percent). A range of one octave (88 to 175) settles
/// every such choice; a wider one leaves those inside it to the analyzer.
/// The default is rekordbox's own, with which its reference grids were
/// made.
///
/// A range narrower than an octave has no place for some tempos, so it is
/// widened at the top to one; rekordbox's own "88-175" is a hair under.
/// Ranges are kept between 40 and 240 BPM, which is as slow and as fast
/// as the analyzer reads a beat; where the top would pass 240 the bottom
/// comes down instead.
///
/// Set the ends by name, so a field added later cannot take a number meant
/// for another: `TempoRange{.lowestBpm = 88, .highestBpm = 175}`.
struct MUSICANALYZE_EXPORT TempoRange
{
    /// The lowest tempo the analysis may give out.
    double lowestBpm = 70.0;
    /// The highest tempo the analysis may give out.
    double highestBpm = 180.0;

    /// \brief The range an analysis works with when given this one.
    /// \return The same range, made valid by the rules above; what is no
    /// range at all (an end of 0 or less, the top under the bottom, an end
    /// that is no number) is the default one. A result's `tempoRange` is
    /// this.
    /// \since 0.9 (the free function usableTempoRange() before)
    TempoRange normalized() const;
    /// \brief Whether two ranges are the same.
    /// \param other The range to compare with.
    /// \return True where both ends are equal.
    /// \since 0.12 (defaulted in the header before)
    bool operator==(const TempoRange &other) const;
};

/// The shape of a grid: one tempo from the first beat to the last, or one
/// that follows a tempo that moves. Asked for in GridOptions, and said on
/// a result (BeatGridAnalysis::shape) in the same words: there a grid
/// that follows the tempo is FollowTempo, a straight one at the tempo
/// measured StraightOnly, and a straight one at the whole BPM that the
/// preference for one chose StraightWholeBpm; a result is never
/// PreferWholeBpm.
/// A choice of one, not flags (StraightWholeBpm is named for what it does,
/// not built from the two before it).
/// May grow: a later version may add a value at the end, which is no
/// break of the binary interface, so a caller handles a value it does not
/// know (a default branch in a switch over it).
/// \since 0.9 (explicitly int since 0.12)
enum class GridShape : int {
    /// The default: a straight grid where one tempo holds the track, a
    /// followed one where the tempo moves.
    FollowTempo,
    /// A track whose tempo would be followed gets a straight grid at a
    /// whole number of BPM instead, where one explains the track clearly
    /// better than the tempos beside it and the track does not hold
    /// another tempo for a tenth of its length. Suits music made on a
    /// computer.
    PreferWholeBpm,
    /// Every track gets a straight grid, one tempo from its first beat to
    /// its last, however its tempo moves.
    StraightOnly,
    /// Both of the above: a track that would be followed gets the straight
    /// grid at a whole BPM where one explains it, and the one measured
    /// where none does.
    StraightWholeBpm,
};

/// How a grid is looked for: the tempos it may have and its shape. Set
/// the fields by name:
/// `GridOptions{.tempoRange = {.lowestBpm = 88, .highestBpm = 175}, .shape = GridShape::PreferWholeBpm}`.
/// \since 0.9
struct MUSICANALYZE_EXPORT GridOptions
{
    /// The tempos the grid may have; the default suits most music.
    TempoRange tempoRange;
    /// The grid's shape; by default it follows a tempo that moves.
    GridShape shape = GridShape::FollowTempo;
};

/// What the analyzer makes of a track: every beat it found, sample 0 of
/// the audio at 0 ms, how sure it is, and what made it.
/// \since 0.9 (named GridAnalysis before)
struct MUSICANALYZE_EXPORT BeatGridAnalysis
{
    /// Every beat found, in order, sample 0 of the audio at 0 ms.
    std::vector<Beat> beats;
    /// The grid's tempo as one number, usualBpm() of its beats: 0 without
    /// two beats, and on a grid that follows the tempo the track's usual
    /// tempo, not the tempo everywhere.
    /// \since 0.9 (Analysis::bpm before)
    double usualBpm = 0.0;
    /// 0 to 1, how much of the track the grid explains.
    double confidence = 0.0;
    /// The grid's shape: GridShape::FollowTempo where the beats follow a
    /// tempo that moves (their spacing changes), GridShape::StraightOnly
    /// where one tempo runs from one place start to end, and
    /// GridShape::StraightWholeBpm where that tempo is the whole BPM the
    /// preference for one chose. A followed grid is the one to look at
    /// before trusting it: on music with a steady tempo it is rarely
    /// needed. StraightOnly where there are no beats.
    /// \since 0.9 (the bool followsTempo before)
    GridShape shape = GridShape::StraightOnly;
    /// The tempo range the analysis worked in: the one asked for,
    /// TempoRange::normalized(). The default range from a spent analyzer.
    /// \since 0.9
    TempoRange tempoRange;
    /// The GridRevision that made the result.
    /// \since 0.9
    int revision = GridRevision;
    /// AnalysisError::None when the analyzer ran. Audio it could not work
    /// on is reported here rather than as an empty grid, which would read
    /// as "no beats in this track" (speech, ambience): NoSampleRate,
    /// SampleRateTooLow, NoSamples, or AlreadyFinished from a spent
    /// BeatGridAnalyzer. Audio too short to repeat itself (under 4 s, or
    /// under four beats of the range's slowest tempo) is no error: it has
    /// no beats, as speech has none.
    AnalysisError error = AnalysisError::None;

    /// \brief Whether the analyzer ran.
    /// \return True where `error` is AnalysisError::None; the grid may
    /// still have no beats.
    /// \since 0.8
    bool isValid() const;
};

/// The lowest sample rate a grid is found at. The highest of the bands
/// the analyzer listens to begins at 1.5 kHz, and under 3 kHz its filters
/// are no filters at all; from 8 kHz, as for the key and the waveform,
/// every band has room. No file a DJ plays is sampled that low.
inline constexpr int GridLowestSampleRateHz = 8000;

/// \brief Whether a beat grid is looked for in audio at this rate.
/// \param sampleRateHz The rate to ask about, in Hz.
/// \return True from GridLowestSampleRateHz up; a caller can ask before it
/// decodes a whole file for AnalysisError::SampleRateTooLow.
/// \since 0.9
MUSICANALYZE_EXPORT bool isBeatGridSampleRateSupported(int sampleRateHz);

/// \brief The beat grid of a track.
/// \param samples Mono audio, full scale 1.0, sample 0 at 0 ms of the beats
/// that come back; read once and not kept. No samples is an error.
/// \param sampleRateHz The rate of `samples`, in Hz; under
/// GridLowestSampleRateHz is an error.
/// \param options Which tempos may come out and the grid's shape; the
/// default suits most music.
/// \param stop A stop to ask for from another thread (std::stop_source,
/// std::jthread): once it is requested the call returns as soon as it
/// can, with AnalysisError::Cancelled and no result, as cancel() does
/// for the streaming class. The default is never requested. Since 0.11.
/// \return The grid analysis. No samples, no sample rate, or one under
/// GridLowestSampleRateHz: `error` says so (NoSamples, NoSampleRate,
/// SampleRateTooLow). Audio too short to repeat itself is no error: it
/// has no beats, and `error` stays AnalysisError::None.
/// \since 0.1 (named gridFromSamples() until 0.9)
/// \details
/// What it listens to: the audio from 30 Hz to 5 kHz in five bands, the
/// envelope of each, and of the envelopes only the rises. Summed, they are
/// the onset function, one value a millisecond. What is above 5 kHz is
/// left out on purpose: on dance music the hats in it sit between the
/// beats, and an onset function that hears them puts the grid there. (The
/// audio from 2 to 8 kHz is kept besides, for setting a found grid on
/// its hits; it has no say in where the beats are looked for.) For
/// the place of the beat (not for the tempo) the band under 70 Hz is left
/// out too: the bass line plays between the beats as often as on them.
///
/// The tempo: the lag at which the onset function repeats, scored together
/// with its multiples and a preference for tempos near 128 BPM, sharpened
/// on the repeats 4, 16 and 64 beats away,
/// each of which says the period that many times finer. That lag and its
/// relatives (half, two thirds, three quarters, four thirds, three halves,
/// double) are then each tried as the beat: the one at which the track
/// folds sharpest is it (window by window, each window free to fold at a
/// period of its own within 5 percent, so that a drummer who wanders does
/// not blur the comparison), with a wide preference around 128 BPM
/// between a tempo and its double. A relative outside the tempo range
/// (TempoRange above) counts as its double or half inside it. And in
/// doubt the double: where the double of what was chosen lies inside the
/// range and the track folds there at least three quarters as sharply, it
/// is the tempo (a grid at half the tempo has no lines where the other
/// beats are, and more lines help the DJ).
///
/// The place of the beat: the onset function folded onto one beat over the
/// whole track has most of its weight there (the weight within 30 ms, not
/// the highest point: a sharp hit between the beats makes a taller spike
/// than a kick, and a kick the heavier hump). Then the track is cut into windows of eight
/// beats and each window says how far its own peak is from that place; a
/// line through those says how much the period is off and by how much the
/// place, and the two are corrected. Windows without a peak near the place
/// (a breakdown, a fill) say nothing. Last, the grid is set on the click
/// of its hits, read in the audio from 2 to 8 kHz to a quarter of a
/// millisecond, where the track's beats have their clicks at one place
/// (0.7 ms before the click; grid.cpp and the changelog say how that was
/// measured). A followed grid is given out 3 ms before the place its
/// onsets peak at, a straight one not set on its hits 1.2 ms after it:
/// calibrated against rekordbox, and private to the library, as a change
/// to any of them is a change of GridRevision.
///
/// No whole-number rule unless GridShape::PreferWholeBpm or
/// GridShape::StraightWholeBpm asks for one: the tempo is what was
/// measured.
///
/// A tempo that moves: where the straight grid explains fewer than three
/// quarters of the windows that lie in a stretch with a rhythm (their own
/// peak within 10 ms of it), or where it steps to another tempo for a
/// tenth of its length, the track is followed instead, unless
/// GridShape::StraightOnly or GridShape::StraightWholeBpm asks for
/// straight grids. A tempo
/// curve is read from it every 2 s (from the onset function with every
/// rise spread over some 10 ms either way: a drummer's hits do not come
/// back to the millisecond, and 8 s of them repeat only for a listener
/// who allows for that), and from the
/// strongest window outwards
/// each next window of eight beats corrects the grid when its peak is
/// clearly the beat the grid expects; where it is not (a breakdown, a
/// fill) the grid goes on at the curve's tempo and the beats in between
/// are spaced evenly. Where the curve says the tempo wanders by over a
/// percent (a drummer, not a machine) the beats are instead the path
/// through the onsets that scores best with steps near the curve's
/// period, stretches with nothing to go by spaced evenly. Each followed
/// beat is then set on its own onset where it has a clear one within
/// 25 ms, and the whole is calmed: a tempo holds for a stretch and then
/// changes, where hits played loosely would change it at every beat.
///
/// What it does not do yet: say which beat starts the bar (beatInBar is
/// UnknownBeatInBar).
MUSICANALYZE_EXPORT BeatGridAnalysis analyzeBeatGrid(std::span<const float> samples, int sampleRateHz, const GridOptions &options = {}, std::stop_token stop = {});

/// \brief The grid of audio that comes in pieces.
///
/// feed() the pieces in order, of any length, then finish(). The grid is
/// the one analyzeBeatGrid() makes of the pieces joined (which is this, fed
/// once). What is held meanwhile is a few seconds of audio and what was
/// heard so far (about 45 MB, and 4.2 MB a minute of music), and never the
/// track. No sample rate or one too low, or nothing fed: the error says
/// so. A second finish(), or one of an analyzer moved from, gives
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
/// musicanalyze::BeatGridAnalysis result;
/// std::jthread worker([&] {
///     musicanalyze::BeatGridAnalyzer analyzer(sampleRateHz);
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
/// \since 0.2 (named BeatGridAnalyser until 0.3)
class MUSICANALYZE_EXPORT BeatGridAnalyzer
{
public:
    /// \brief The grid analyzer for audio at `sampleRateHz`, working with `options`.
    /// \param sampleRateHz The rate of the audio fed, in Hz; under
    /// GridLowestSampleRateHz, finish() reports an error.
    /// \param options Which tempos may come out and the grid's shape.
    /// \param cachePolicy Whether finish() lets go of its thread's
    /// transform cache (CachePolicy); kept by default. Since 0.11.
    /// \since 0.2
    explicit BeatGridAnalyzer(int sampleRateHz, const GridOptions &options = {}, CachePolicy cachePolicy = CachePolicy::KeepForThread);
    /// Destroys the analyzer.
    ~BeatGridAnalyzer();
    /// Moves the analyzer; the one moved from gives
    /// no result: finish() gives AnalysisError::AlreadyFinished, or AnalysisError::Cancelled after cancel().
    BeatGridAnalyzer(BeatGridAnalyzer &&) noexcept;
    /// Moves the analyzer; the one moved from gives
    /// no result: finish() gives AnalysisError::AlreadyFinished, or AnalysisError::Cancelled after cancel().
    /// \return This analyzer.
    BeatGridAnalyzer &operator=(BeatGridAnalyzer &&) noexcept;

    /// \brief The next piece of audio, in order, of any length.
    /// \param samples Mono audio, full scale 1.0; copied, so the buffer may
    /// be reused as soon as the call returns.
    /// \since 0.2
    void feed(std::span<const float> samples);
    /// \brief The grid of everything fed; the analyzer is spent after it.
    /// \return The grid analysis; `error` says so where no sample rate was
    /// given, or it was too low, or nothing was fed, or the analyzer was
    /// spent already (AnalysisError::AlreadyFinished).
    /// \since 0.2
    BeatGridAnalysis finish();
    /// \brief Stops the work as soon as it can; the one call that may come
    /// from another thread.
    ///
    /// It may be called from any thread at any time, also while feed() or
    /// finish() runs on another: a feed() under way returns within a block
    /// of audio, a finish() under way within a step of its longest loops,
    /// and every finish() from then on gives AnalysisError::Cancelled and
    /// no result. Every feed() from then on is ignored. The analyzer is spent
    /// after it. It must not run while the analyzer is moved or destroyed.
    /// \since 0.11
    void cancel() noexcept;

private:
    class State;
    std::unique_ptr<State> m_state;
    // Set by cancel(), from any thread; outside the state, which finish()
    // lets go of while cancel() may still be called.
    std::atomic<bool> m_cancelled{false};
    CachePolicy m_cachePolicy;
};

/// \brief A grid's tempo as one number.
/// \param beats The beats of a grid, any span of them (a vector, an array,
/// a part of either).
/// \return A minute over the middle gap between two beats, in beats per
/// minute, not rounded; 0 without two beats. On a grid that follows the
/// tempo it is the track's usual tempo, not the tempo everywhere.
/// \since 0.1
MUSICANALYZE_EXPORT double usualBpm(std::span<const Beat> beats);

}  // namespace musicanalyze
