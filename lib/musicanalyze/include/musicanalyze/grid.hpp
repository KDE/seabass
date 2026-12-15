// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief The beat grid of a track: TempoRange, GridAnalysis, gridFromSamples(), BeatGridAnalyzer, usualBpm().

#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "musicanalyze/beat.hpp"
#include "musicanalyze/error.hpp"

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
/// preferWholeBpm: a track whose tempo would be followed gets a straight
/// grid at a whole number of BPM instead, where one explains the track
/// clearly better than the tempos beside it and the track does not hold
/// another tempo for a tenth of its length. Suits music made on a
/// computer; off unless asked for.
///
/// straightOnly: every track gets a straight grid, one tempo from its
/// first beat to its last, however its tempo moves. Off unless asked for.
/// With both, a track that would be followed gets the straight grid at a
/// whole BPM where one explains it, and the one measured where none does.
struct TempoRange
{
    /// The lowest tempo the analysis may give out.
    double lowBpm = 70.0;
    /// The highest tempo the analysis may give out.
    double highBpm = 180.0;
    /// Give a straight grid at a whole number of BPM where one explains the track.
    bool preferWholeBpm = false;
    /// Give every track a straight grid, however its tempo moves.
    bool straightOnly = false;
};

/// \brief The range an analysis works with when given `range`.
/// \param range The wanted range; no range at all is the default one.
/// \return The same range, made valid by the rules above.
/// \since 0.1
TempoRange usableTempoRange(TempoRange range);

/// What the analyzer makes of a track: every beat it found, sample 0 of
/// the audio at 0 ms, and how sure it is.
struct GridAnalysis
{
    /// Every beat found, in order, sample 0 of the audio at 0 ms.
    std::vector<Beat> beats;
    /// 0 to 1: how much of the track the grid explains.
    double confidence = 0.0;
    /// The beats follow a tempo that moves: a list of beats whose spacing
    /// changes, where false means one tempo from one place, start to end.
    /// A followed grid is the one to look at before trusting it: on music
    /// with a steady tempo it is rarely needed.
    bool followsTempo = false;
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
    bool isValid() const { return error == AnalysisError::None; }
};

/// A followed grid is given out this much earlier than the place the
/// onsets peak at.
/// \details
/// Calibration against rekordbox, whose own two ways of
/// analyzing differ by as much: measured against the start of the hit
/// in the audio on 100 tracks of varied music, its straight grids sit
/// 4.9 ms before it at the median and inside the hit on a quarter of
/// the tracks, its beat-by-beat grids 6.2 ms before it and inside the
/// hit on none. Our straight grids are 2 ms earlier than its straight
/// ones as they are; our followed grids were 3.4 ms later than its
/// beat-by-beat ones. Early is the safe side: a late grid cuts a
/// quantized loop into the kick.
///
/// rekordbox's beat-by-beat grids are on whole milliseconds as it
/// means them (the section that holds the rest of each millisecond,
/// PQT2, is zero for nearly every beat of such a grid), so this stands
/// as measured; its straight grids are not, see below.
inline constexpr double FollowedGridEarlierMs = 3.0;

/// A straight grid that is not set on its hits (HitBeforeTheClickMs
/// below) is given out this much later than the place the onsets peak
/// at.
/// \details
/// Calibration against rekordbox's straight grids on
/// the tuning half of a collection of 1475 tracks: as measured, ours
/// sit 2.2 ms before its grids at the median, tightly (half of the
/// tracks between 2.9 and 1.4 ms), so that the 3 ms inside which a
/// grid counts as rekordbox's cuts a quarter of them off. 0.7 ms later
/// the middle track is 1.5 ms early, nine tracks in ten are still
/// early, and no more are late by over 3 ms than before.
///
/// Those numbers were against rekordbox's beats in whole
/// milliseconds, and its straight grids are not on whole
/// milliseconds: PQTZ holds the millisecond and PQT2, in the .EXT,
/// the thousandths of it, half a millisecond at the mean. Against its
/// beats to the microsecond the same grids were 1.9 ms early at the
/// middle and only 547 of 751 within 3 ms; 1.2 ms later puts them
/// where the lines above say: 1.4 ms early at the middle, nine in ten
/// early, 591 within 3 ms.
inline constexpr double StraightGridLaterMs = 1.2;

/// A straight grid is set this much before the click of its hits: the
/// moment the audio from 2 to 8 kHz rises fastest around a beat, where
/// the beats of a track agree on that moment to within 5 ms (grid.cpp
/// says how it is measured). By 5 ms at most.
/// \details
/// The onsets place a grid by the weight of a hit, and how far that is
/// from its click differs from one kick to the next by a few
/// milliseconds; rekordbox's straight grids keep to the click. Against
/// the tuning halves of two libraries of electronic music, analyzed by
/// two people's rekordbox (a collection of 1475 tracks and a stick of
/// 1089), the click lies at rekordbox's beat and 0.6 ms after it at the
/// middle track, and for half of the tracks within a quarter and a
/// third of a millisecond of that. A grid placed by the onsets alone is
/// 1.4 and 0.8 ms before rekordbox's at the middle track, with half of
/// the tracks spread over 1.3 and 2 ms.
///
/// 0.7 ms: of the 1106 straight grids within 10 ms of rekordbox's in the
/// two tuning halves, 787 are then within 1 ms of it, where the onsets
/// alone put 425 there, and half of each library's lie within 0.6 and
/// 0.9 ms of each other; of all the grids of the two halves 1023 are
/// within 3 ms (979). In the halves kept aside: 785 of 1101 within 1 ms
/// (450), and 1005 within 3 ms (992). Later than rekordbox's are 3 in
/// a hundred of the first library's grids (10) and 26 of the second's
/// (30). At 0 ms, the middle of the first library, a few more of its
/// grids come within 3 ms and four in ten of them are late: early is
/// the safe side, as above.
///
/// Followed grids are not set so: each of their beats is set on its own
/// onset.
inline constexpr double HitBeforeTheClickMs = 0.7;

/// The lowest sample rate a grid is found at. The highest of the bands
/// the analyzer listens to begins at 1.5 kHz, and under 3 kHz its filters
/// are no filters at all; from 8 kHz, as for the key and the waveform,
/// every band has room. No file a DJ plays is sampled that low.
constexpr int GridLowestSampleRateHz = 8000;

/// \brief The beat grid of a track.
/// \param samples Mono audio, full scale 1.0, sample 0 at 0 ms of the beats
/// that come back; read once and not kept. No samples is an error.
/// \param sampleRateHz The rate of `samples`, in Hz; under
/// GridLowestSampleRateHz is an error.
/// \param range Which tempos may come out; the default suits most music.
/// \return The grid analysis. No samples, no sample rate, or one under
/// GridLowestSampleRateHz: `error` says so (NoSamples, NoSampleRate,
/// SampleRateTooLow). Audio too short to repeat itself is no error: it
/// has no beats, and `error` stays AnalysisError::None.
/// \since 0.1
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
/// (HitBeforeTheClickMs above).
///
/// No whole-number rule unless TempoRange::preferWholeBpm asks for one:
/// the tempo is what was measured.
///
/// A tempo that moves: where the straight grid explains fewer than three
/// quarters of the windows that lie in a stretch with a rhythm (their own
/// peak within 10 ms of it), the track is followed instead, unless
/// TempoRange::straightOnly asks for straight grids. A tempo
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
/// 0).
GridAnalysis gridFromSamples(std::span<const float> samples, int sampleRateHz, TempoRange range = {});

/// \brief The grid of audio that comes in pieces.
///
/// feed() the pieces in order, of any length, then finish(). The grid is
/// the one gridFromSamples() makes of the pieces joined (which is this, fed
/// once). What is held meanwhile is a few seconds of audio and what was
/// heard so far (about 45 MB, and 4.2 MB a minute of music), and never the
/// track. No sample rate or one too low, or nothing fed: the error says
/// so. A second finish(), or one of an analyzer moved from, gives
/// AnalysisError::AlreadyFinished; a feed() after finish() is ignored.
///
/// It is not thread safe: use one instance from one thread at a time (it may
/// move between threads between calls); separate instances are
/// independent.
/// \since 0.2 (named BeatGridAnalyser until 0.3)
class BeatGridAnalyzer
{
public:
    /// \brief The grid analyzer for audio at `sampleRateHz`, working in `range`.
    /// \param sampleRateHz The rate of the audio fed, in Hz; under
    /// GridLowestSampleRateHz, finish() reports an error.
    /// \param range Which tempos may come out.
    /// \since 0.2
    explicit BeatGridAnalyzer(int sampleRateHz, TempoRange range = {});
    /// Destroys the analyzer.
    ~BeatGridAnalyzer();
    /// Moves the analyzer; the one moved from is spent.
    BeatGridAnalyzer(BeatGridAnalyzer &&) noexcept;
    /// Moves the analyzer; the one moved from is spent.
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
    GridAnalysis finish();

private:
    class State;
    std::unique_ptr<State> m_state;
};

/// \brief A grid's tempo as one number.
/// \param beats The beats of a grid.
/// \return A minute over the middle gap between two beats, in beats per
/// minute, not rounded; 0 without two beats. On a grid that follows the
/// tempo it is the track's usual tempo, not the tempo everywhere.
/// \since 0.1
double usualBpm(const std::vector<Beat> &beats);

}  // namespace musicanalyze
