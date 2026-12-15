// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief Two measures of a track for finding another that mixes well with
/// it, on the beat grid the caller gives: measureMix(), MixMeter, MixMeasures
/// and grooveFit(), in namespace musicanalyze::experimental.
/// \details
/// Experimental: nothing in this header, or anywhere under
/// `experimental`, is covered by the library's stability policy. Any
/// version may change it, its names, its results and its layout alike,
/// until it has been tested by listening and moves out of `experimental`.
///
/// Two measures of a track for finding another that mixes well with it,
/// both taken on the track's beat grid, which the caller gives: the
/// measure does not look for a grid.
///
/// Kick: how long the body of the kick (30 to 150 Hz) comes after its
/// attack (2 to 8 kHz), in ms. Two tracks whose bodies trail their
/// attacks by about as long can be laid over each other with their
/// attacks together and the low ends not smeared. On 751 tracks of a
/// private collection the lag was steady through the track on 390, and
/// the lags of those lay between 20 and 76 ms.
///
/// Groove: the rises of five bands (30-70, 70-150, 150-400, 400-1500 and
/// 1500-5000 Hz) folded onto one bar of 96 steps, 24 a beat, step 0 on
/// the attack. grooveFit() compares two pictures: alike in the upper two
/// bands (the same swing) and apart in the lowest away from the kicks
/// (the bass of one sits where the other has none). Where each track's
/// kick rises in the lowest band is measured from the track itself
/// (kickLowEndMs) and left out, the wider of the two tracks' reach; a
/// track with little of its lowest band away from its kicks has no bass
/// to compare (GrooveFit::isLowEndCompared). See kickLastStep().
///
/// Neither has been tested by listening: they are measurable, and
/// separate tracks from each other, and that is all that is known.
///
/// The audio: one channel (mono), full scale 1.0, at a rate from
/// MixLowestSampleRateHz to MixHighestSampleRateHz. A sample that is no number counts
/// as silence.
///
/// The grid: every beat's time in ms from the first sample, in order
/// (none before the one before it). It may sit a little off the attacks
/// in the audio (a grid made on another decoder, say): the measure finds
/// that offset itself, from where the kicks rise most near the beats, so
/// two grids of one track a few ms apart give the same result. A grid
/// further off than that is refused; so is one half a beat out, where the
/// picture's bands from 70 to 1500 Hz rise less near its beats than near
/// the half beats (gridOnBeatRatio under MixOnBeatRatioBelow), or the low
/// end rises far more half a beat away; and so is audio on which no attack
/// stands out from its surroundings on the grid (no beat). That is a weak
/// test: a held chord with a slow swell is still measured. A known limit:
/// about 1 in 10 grids half a beat out still reads over the cut and is
/// measured without notice (a wrong lag and a turned picture), and 3 of
/// 126 grids heard as right on hard, varied music read under it and are
/// refused (MixOnBeatRatioBelow says what was measured); a kick with
/// nothing between 70 and 1500 Hz under hats with a partial there can read
/// off the beat on its own grid; grids that move, and grids of another
/// tempo, were not tried.
///
/// All filtering is done forward and backward (zero phase), so nothing is
/// moved in time: a lag is a time, and a filter that delayed one band
/// more than another would add to it.
///
/// Memory: the audio is resampled to MixWorkingSampleRateHz while fed and kept at that
/// rate, so a meter holds 5.3 MB a minute of music while it is fed (float
/// samples at 22050 Hz). finish() takes more while it filters and makes
/// the low bands' analytic signals: MixPeakBytesPerMinute a minute at its
/// peak (measured: the peak of a process doing nothing else, optimized
/// build on x86-64; see MixPeakBytesPerMinute). Audio longer than
/// MixLongestSeconds is not kept: such a track (a recorded mix) gets an
/// error and costs no more memory than MixLongestSeconds fed.

#pragma once

#include <array>
#include <cstddef>
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>

#include "musicanalyze/beat.hpp"
#include "musicanalyze/error.hpp"
#include "musicanalyze/export.hpp"

namespace musicanalyze::experimental
{

/// Goes up with every change after which the same audio and grid can
/// give another result. tests/mix_results.txt holds the results on the
/// test's own audio under this number, and the test fails when one
/// changes while it does not.
/// \details
/// 2: a body peak at the start of its window, or one not rising above the
/// low end at its attack, is no body; a grid whose attacks are 60 ms or
/// more away, or that is half a beat out, is refused.
/// 3: where each kick's low end rises is measured and kept (kickLowEndMs,
/// beatIntervalMs); audio with no beat is said as such; the refusals sit further
/// from the lab's tracks.
/// 4: a lowest band led by a bass note has a low end of 0; where the
/// kick's body is halfway up is kept (kickOnsetMs); audio on which no
/// attack stands out is refused; a grid is taken up to 65.3 ms off (59.4
/// before), and its offset is the kicks' where loud hats sit near them.
/// 5: the on-beat ratio is measured and kept (gridOnBeatRatio), and a grid
/// whose ratio reads half a beat out is refused.
/// 6: a climb whose peak sits at the end of its 80 ms window is a body
/// still rising there, another attack's, and is no kick's (a hat just
/// before a kick is not given the kick's body behind it).
inline constexpr int MixRevision = 6;

/// \brief The mix measures' revision of the library that is linked.
/// \return MixRevision as the library was built with it, which a result's
/// `revision` carries too. A caller that keeps measures compares them with
/// this, not with MixRevision in the header it was built with: with a
/// library built apart from the caller the two can differ.
/// \since 0.9
MUSICANALYZE_EXPORT int mixRevision();

/// The rate the audio is resampled to while fed, and measured at.
/// \since 0.9 (named MixRate before)
inline constexpr int MixWorkingSampleRateHz = 22050;
/// The rates taken. Below 22050 Hz the attack band (2 to 8 kHz) is not
/// all there; a rate far from any multiple of 50 Hz (44101, say) is
/// refused as well, its resampling table would be too large.
inline constexpr int MixLowestSampleRateHz = 22050;
/// The highest rate taken.
inline constexpr int MixHighestSampleRateHz = 192000;
/// The shortest audio measured, in seconds.
inline constexpr double MixShortestSeconds = 30.0;
/// The longest audio kept, in seconds; past it finish() says AnalysisError::TooLong.
inline constexpr double MixLongestSeconds = 30.0 * 60.0;
/// The fewest beats a grid must have to be measured.
inline constexpr std::size_t MixFewestBeats = 64;
/// What a meter holds a minute of audio while fed (a minute at MixWorkingSampleRateHz,
/// as floats), and what finish() takes at its peak a minute of audio over
/// a base of 16 MiB. Measured peaks for 2, 3.9, 4, 6, 7.9, 8 and 10 minutes
/// of audio: 45, 70, 85, 111, 136, 166 and 192 MiB. The worst is just past
/// a power of two of the analytic signal's transform (8 minutes: 18.7 MiB
/// a minute over the base); this is rounded up from it.
inline constexpr std::size_t MixFedBytesPerMinute = std::size_t{MixWorkingSampleRateHz} * 60 * sizeof(float);
/// What finish() takes at its peak a minute of audio, over a base of 16 MiB.
inline constexpr std::size_t MixPeakBytesPerMinute = std::size_t{20} * 1024 * 1024;

/// The bands of a groove picture, low to high.
inline constexpr int GrooveBands = 5;
/// The steps of one bar in a groove picture, 24 a beat.
inline constexpr int GrooveSteps = 96;
/// One track's groove: GrooveBands bands of GrooveSteps steps each, each
/// step the band's rises there as a share of the band's own.
/// \since 0.9 (named GroovePicture before)
using GrooveProfile = std::array<std::array<float, GrooveSteps>, GrooveBands>;

/// The rules that refuse a grid as GridDoesNotFit, as flags: any of them
/// may refuse one grid. Combine and test them with `|`, `&`,
/// hasRefusal() and hasAnyRefusal().
/// \since 0.9 (four bools in MixGridFit before)
enum class GridRefusal : unsigned {
    /// None refused the grid.
    None = 0,
    /// The attacks' offset is at the edge of its 65 ms reach.
    AtReachEdge = 1,
    /// The kicks are stronger out to 150 ms than near the beats
    /// (MixGridFit::kicksWithinReach).
    KicksFurtherOut = 2,
    /// The low end rises half a beat away (MixGridFit::lowOnTheBeat).
    LowEndHalfBeatOut = 4,
    /// The on-beat ratio reads the grid half a beat out
    /// (MixMeasures::gridOnBeatRatio).
    OnBeatRatio = 8,
};

/// \brief Both sets of refusals.
/// \param a One set.
/// \param b The other.
/// \return Every refusal in either.
/// \since 0.9
constexpr GridRefusal operator|(GridRefusal a, GridRefusal b)
{
    return static_cast<GridRefusal>(static_cast<unsigned>(a) | static_cast<unsigned>(b));
}

/// \brief The refusals two sets share.
/// \param a One set.
/// \param b The other.
/// \return Every refusal in both.
/// \since 0.9
constexpr GridRefusal operator&(GridRefusal a, GridRefusal b)
{
    return static_cast<GridRefusal>(static_cast<unsigned>(a) & static_cast<unsigned>(b));
}

/// \brief Adds refusals to a set.
/// \param a The set, changed.
/// \param b The refusals to add.
/// \return `a`.
/// \since 0.9
constexpr GridRefusal &operator|=(GridRefusal &a, GridRefusal b)
{
    return a = a | b;
}

/// \brief Whether a set holds a refusal.
/// \param refusals The set, a result's MixGridFit::refusals say.
/// \param refusal The refusal to look for, or several combined with `|`.
/// \return True where `refusals` holds every refusal in `refusal`. False
/// for GridRefusal::None, which is no refusal: whether a set holds any is
/// hasAnyRefusal().
/// \since 0.9
constexpr bool hasRefusal(GridRefusal refusals, GridRefusal refusal)
{
    return refusal != GridRefusal::None && (refusals & refusal) == refusal;
}

/// \brief Whether a set holds any refusal at all.
/// \param refusals The set, a result's MixGridFit::refusals say.
/// \return True where `refusals` is not GridRefusal::None.
/// \since 0.9
constexpr bool hasAnyRefusal(GridRefusal refusals)
{
    return refusals != GridRefusal::None;
}

/// What the rules that refuse a grid as GridDoesNotFit measured: kept
/// on a measured result and on one refused so, so that refusals can be
/// counted at another threshold. None where a rule was not reached (audio
/// refused before it, or nothing to divide by).
struct MUSICANALYZE_EXPORT MixGridFit
{
    /// The kicks (attack rises weighed by the low end's climb after them)
    /// at their best within 65 ms of the beats, against their best within
    /// 150 ms: refused under 0.25.
    std::optional<double> kicksWithinReach;
    /// The same best against the kicks' best within 65 ms of the places
    /// halfway between the beats. Not judged (it takes an off-beat hat
    /// over a sub note for a kick); kept to compare.
    std::optional<double> kicksOnTheBeat;
    /// Each band's rises in the picture within two steps of the beats,
    /// against those within two steps of the half beats; none where either
    /// is empty.
    std::array<std::optional<double>, GrooveBands> bandOnTheBeat{};
    /// The 30 to 150 Hz rises in the picture's steps at the beats (one
    /// before to four after) against those half a beat away: refused under
    /// 0.3, where the two places hold 1 or more of the two bands' 2
    /// (lowInBothPlaces). Only where there is a picture.
    std::optional<double> lowOnTheBeat;
    /// The two bands' 2 the low end's comparison divides by; see
    /// `lowOnTheBeat`.
    std::optional<double> lowInBothPlaces;
    /// Which rules refused the grid, any of them; GridRefusal::None where
    /// it was measured.
    /// \since 0.9
    GridRefusal refusals = GridRefusal::None;
};

/// What measureMix() or MixMeter::finish() made of a track and its grid:
/// the kick's lag, the groove picture, and why there is none.
struct MUSICANALYZE_EXPORT MixMeasures
{
    /// The median lag of the kick's body after its attack, over the beats
    /// that have a kick; none where fewer than 16 beats had a body in the
    /// 80 ms looked at. Where the body peaks in the smoothed envelope: a
    /// body that rises at once is read late, the more so the slower it
    /// dies (4.9, 6.7 and 12.2 ms late for falls of 30, 60 and 120 ms), so
    /// lags compare kicks of a like shape.
    std::optional<double> kickLagMs;
    /// How far apart the lags' quartiles are.
    std::optional<double> kickSpreadMs;
    /// Of the beats with a kick, the share where no body was found: the
    /// low end still rising at the end of the 80 ms (a bass note going
    /// on), only falling from its start (a note from before), or not
    /// rising above its level at the attack.
    double kickWithoutBodyShare = 0.0;
    /// Where the kicks' body is halfway up its rise, in ms after the attack
    /// (the bodies folded): beside the lag, which is the peak and so moves
    /// with the body's decay (one onset and one peak read 7.3 ms apart for
    /// falls of 30 and 120 ms), so that a listening test can tell which of
    /// the two says more. Kept, not yet used. Present where kickLagMs is,
    /// unless the folded body does not climb.
    std::optional<double> kickOnsetMs;
    /// A lag to go by: present, spread 8 ms or less, and a body found on
    /// more than four kicks in five.
    /// \since 0.9 (named kickSteady before)
    bool isKickSteady = false;
    /// Where the attacks sit against the grid's beats, found track-wide:
    /// positive where they come after them. Up to 65 ms either way.
    double gridOffsetMs = 0.0;
    /// The grid's beat interval, the median of its intervals.
    /// \since 0.9 (named beatMs before)
    double beatIntervalMs = 0.0;
    /// Where the kick's rises in the lowest groove band end, in ms after
    /// its attack: the first burst of that band's rises folded from the
    /// kicks' attacks (those with a body, at least 16), with a margin, and
    /// never past 150 ms (what rises later is bass); 0 where that band's
    /// first burst tops later than 105 ms, so is a bass note's and not the
    /// kick's (a known limit: a kick topping that late is taken for bass).
    /// None where too few kicks had a body, or no burst stood out. It cannot
    /// tell that there is no kick: a fold always has a highest place (tracks
    /// without drums give a burst topping at about 11 ms); only the
    /// stand-out test can, and that is weak.
    std::optional<double> kickLowEndMs;

    /// Each band's rises over the bars that have a kick, as a share of the
    /// band's own, step 0 on the downbeat where the grid says which beat
    /// that is (hasDownbeat), on the grid's first beat where not. None
    /// where no band rose at all (silence, or a refused result).
    /// \since 0.9 (a GroovePicture beside the bool hasGroove before)
    std::optional<GrooveProfile> groove;
    /// Whether the grid said which beat is the downbeat.
    /// \since 0.9 (named barKnown before)
    bool hasDownbeat = false;

    /// AnalysisError::None where measured. Otherwise why not, and nothing
    /// else is set: TooShort (under MixShortestSeconds or MixFewestBeats),
    /// TooLong (over MixLongestSeconds), SampleRateUnsupported,
    /// GridNotUsable (a time that is no number, out of reach, or before
    /// the one before it), NoBeatFound (no attack stands out on the grid;
    /// a held chord with a slow swell is still measured), GridDoesNotFit
    /// (the attacks far from it, or it half a beat out by its on-beat
    /// ratio or the low end), AlreadyFinished (finish() asked twice, or of
    /// a meter moved from).
    AnalysisError error = AnalysisError::None;
    /// Whether the grid is on the beat or half a beat out, from the
    /// picture: the geometric mean of MixGridFit::bandOnTheBeat over the
    /// bands 70-150, 150-400 and 400-1500 Hz (those of them there, two at
    /// least; none where fewer). Over 1, on the beat; under
    /// MixOnBeatRatioBelow, half a beat out (isGridHalfBeatOut()). Kept where
    /// measured, and where refused as GridDoesNotFit.
    std::optional<double> gridOnBeatRatio;
    /// Set where measured, and where refused as GridDoesNotFit.
    MixGridFit gridFit;
    /// The MixRevision the measures were made under.
    int revision = MixRevision;

    /// \brief Whether the track was measured.
    /// \return True where `error` is AnalysisError::None.
    /// \since 0.8
    bool isValid() const;
};

/// A grid whose on-beat ratio is under this is half a beat out, and is
/// refused as GridDoesNotFit; the ratio is kept either way, so a
/// caller may judge it otherwise.
/// \details
/// Measured on pictures of revision 4 on
/// tracks the bands were not chosen on, by another analysis: on 1,024
/// tracks of five sets (a collection's 573 held back, 240 CD rips, three
/// playlists of 211) whose grids two analysers agree on within 3 ms, none
/// under 0.8, four under 0.9, eleven under 1.0; of the collection's 714
/// held back, the 22 under 0.8 were all tracks whose two analysers' grids
/// lie half a beat apart, and nothing else; on kinds without a kick on
/// every beat (hip-hop, breakbeat, drum and bass, reggae, 2-step, dubstep
/// and EDM halftime, shuffle, jazz swing, trap, footwork: 138 tracks)
/// three under 0.9, two of them with the other grid half a beat away;
/// on the hardest tracks outside the collection (tempo disputes), of 126
/// grids heard as right 3 read under 0.8 (5 under 0.9), of 12 heard as
/// wrong 4. Heard in the collection: every wrong grid (31 recordings, the
/// two cuts of one counted as two) reads 0.83 or lower, every right one
/// (35) 0.95 or higher; among them a grid two analysers agree on that was
/// heard half a beat out (0.83), and three that the kicks' stack would have
/// refused, heard on the beat. So 0.9 would catch every wrong grid heard
/// there, but on other music it would refuse more right ones: the cut
/// stays at 0.8, and the ratio is kept for a later decision. This
/// library's own lab (751 tracks of the collection, their grids taken as
/// right and moved half a beat as wrong; the 32 heard ones apart): none of
/// 719 own grids under 0.8 (0.832 the lowest, the one heard out), 624 of
/// 719 moved caught; of 29 heard recordings, no right grid refused and 27
/// of 29 wrong caught (the bands were chosen on those). Known limits:
/// about 1 in 10 grids half a beat out of this kind still reads 0.8 or
/// more and is measured; grids that move, and grids of another tempo
/// (twice, two thirds), were not tried.
inline constexpr double MixOnBeatRatioBelow = 0.8;

/// \brief Whether a result's grid reads half a beat out.
/// \param measures A measured result.
/// \return gridOnBeatRatio under MixOnBeatRatioBelow; false where there is
/// no ratio.
/// \since 0.5 (named gridOffTheBeat() until 0.9)
MUSICANALYZE_EXPORT bool isGridHalfBeatOut(const MixMeasures &measures);

/// \brief Whether audio at this rate is measured.
/// \param sampleRateHz The rate to ask about, in Hz.
/// \return True where MixLowestSampleRateHz to MixHighestSampleRateHz and near a
/// multiple of 50 Hz; a caller can ask before it decodes a whole file for
/// AnalysisError::SampleRateUnsupported.
/// \since 0.5 (named mixSampleRateTaken() until 0.9)
MUSICANALYZE_EXPORT bool isMixSampleRateSupported(int sampleRateHz);

/// \brief Measures a track handed over whole.
/// \param samples Mono audio, full scale 1.0; read once and not kept.
/// \param sampleRateHz The rate of `samples`, in Hz; a rate not taken is
/// the error AnalysisError::SampleRateUnsupported.
/// \param beats The track's grid, every beat's time in ms from the first
/// sample, in order; beatInBar 1 to 4 on every beat lets the picture start
/// on the downbeat.
/// \param stop A stop to ask for from another thread (std::stop_source,
/// std::jthread): once it is requested the call returns as soon as it
/// can, with AnalysisError::Cancelled and no result, as cancel() does
/// for the streaming class. The default is never requested. Since 0.11.
/// \return The measures; `error` says why there are none.
/// \since 0.5
MUSICANALYZE_EXPORT MixMeasures measureMix(std::span<const float> samples, int sampleRateHz, std::span<const Beat> beats, std::stop_token stop = {});

/// \brief The mix measures of audio that comes in pieces.
///
/// feed() the pieces in order, of any length, then finish(). The result is
/// the one measureMix() makes of the pieces joined, to the last digit.
/// Past `longestSeconds` (a caller may ask for less than
/// MixLongestSeconds; anything else, a number or not, is
/// MixLongestSeconds) nothing more is kept and finish() says TooLong.
/// A rate not taken keeps nothing and finish() says so.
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
/// // beats: the beat grid, as from a BeatGridAnalysis of the same audio.
/// musicanalyze::experimental::MixMeasures result;
/// std::jthread worker([&] {
///     musicanalyze::experimental::MixMeter meter(sampleRateHz);
///     std::vector<float> piece;
///     while (decoder.read(piece)) {
///         meter.feed(piece);
///     }
///     result = meter.finish(beats);
/// });
/// worker.join();  // orders the threads: result is read only after it
/// use(result);     // a plain value, readable on this thread now
/// \endcode
/// Never share one instance between threads; cancel() is the one call
/// that may come from another.
/// \since 0.5
class MUSICANALYZE_EXPORT MixMeter
{
public:
    /// \brief The mix meter for audio at `sampleRateHz`.
    /// \param sampleRateHz The rate of the audio fed, in Hz; a rate not
    /// taken keeps nothing and finish() says so.
    /// \param longestSeconds The most audio kept, in seconds; anything that
    /// is not a number, 0, a negative value, or MixLongestSeconds or more is
    /// MixLongestSeconds.
    /// \since 0.5
    explicit MixMeter(int sampleRateHz, double longestSeconds = MixLongestSeconds);
    /// Destroys the meter.
    ~MixMeter();
    /// Moves the meter; the one moved from is spent.
    MixMeter(MixMeter &&) noexcept;
    /// Moves the meter; the one moved from is spent.
    MixMeter &operator=(MixMeter &&) noexcept;

    /// \brief The next piece of audio, in order, of any length.
    /// \param samples Mono audio, full scale 1.0; copied, so the buffer may
    /// be reused as soon as the call returns. Ignored after finish(), and by
    /// a meter moved from.
    /// \since 0.5
    void feed(std::span<const float> samples);
    /// \brief The measures of everything fed on this grid; the meter is
    /// spent after it.
    /// \param beats The track's grid, every beat's time in ms from the first
    /// sample, in order.
    /// \return The measures; `error` says why there are none.
    /// \since 0.5
    MixMeasures finish(std::span<const Beat> beats);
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

/// A track with under this share of its lowest band's rises away from the
/// kicks has no bass there, and its low end is compared with nothing (a
/// guess; a kick alone leaves residues of about 0.05).
inline constexpr double MixNoBassBelow = 0.15;
/// A track whose upper bands (either of the two) have under this share of
/// their rises on the steps swing compares (all but the kick's click) has
/// no swing of its own to compare: what is there is the click's smear. On
/// the lab's 751 tracks the lower band's share was 0.28 at the lowest (1 %
/// 0.37, median 0.62), so none of their 4,489 pairs is under it; kicks
/// and bass alone leave under 0.001.
inline constexpr double MixNoSwingBelow = 0.2;

/// How well two grooves fit, as grooveFit() scores them.
struct MUSICANALYZE_EXPORT GrooveFit
{
    /// Whether there was anything to compare: false, and every value 0,
    /// where either picture is empty (a refused or silent result).
    /// \since 0.9 (named compared before)
    bool isCompared = false;
    /// Whether both tracks have swing of their own to compare (each upper
    /// band's share on the swing's steps MixNoSwingBelow at least): where
    /// not, there is no score (0, and swing and the low end are not
    /// compared either), and a caller orders the pair with those it could
    /// not score.
    /// \since 0.9 (named swingCompared before)
    bool isSwingCompared = false;
    /// The first track's share of its upper bands' rises on the swing's
    /// steps (the lesser of the two bands).
    /// \since 0.9 (named upperA before)
    double swingShareFirst = 0.0;
    /// The second track's, as `swingShareFirst`.
    double swingShareSecond = 0.0;
    /// swing less (minus) the low end's correlation: -2 to 2; -1 to 1,
    /// the swing alone, where the low end was not compared.
    double score = 0.0;
    /// The mean correlation of the two upper bands' pictures, without the
    /// step before each beat, the beat and the one after (the kick's
    /// click).
    double swing = 0.0;
    /// The lowest band's correlation away from the kicks, negated: 1 where
    /// one's bass is exactly where the other's is not, 0 where they have
    /// nothing to do with each other. 0 where it was not compared.
    double lowApart = 0.0;
    /// Each track's share of its lowest band away from the kicks, and
    /// whether both have bass enough there to compare: where not, the
    /// score is the swing alone.
    /// \since 0.9 (named bassA before)
    double bassShareFirst = 0.0;
    /// The second track's, as `bassShareFirst`.
    double bassShareSecond = 0.0;
    /// Whether both tracks have bass enough away from the kicks to compare.
    /// \since 0.9 (named lowCompared before)
    bool isLowEndCompared = false;
};

/// \brief The last step of a beat a track's kick rises to in the lowest band.
/// \param measures A measured result.
/// \return kickLowEndMs in steps of beatIntervalMs / 24, two at least; the latest,
/// eleven, where it is unknown (none, no number, or before the attack).
/// \since 0.5
MUSICANALYZE_EXPORT int kickLastStep(const MixMeasures &measures);

/// \brief How well two grooves fit: the best of the four ways one bar can
/// lie over the other.
/// \param a The first track's groove picture.
/// \param b The second track's groove picture.
/// \param lastKickStep The last step the kicks rise to, held to 2 to 11.
/// \return The fit; whether or not the pictures know their downbeat does
/// not matter, so every pair is scored alike. The lowest band is compared
/// without the step before each beat and the steps to `lastKickStep`, each
/// row centered and scaled over the steps kept.
/// \since 0.5
MUSICANALYZE_EXPORT GrooveFit grooveFit(const GrooveProfile &a, const GrooveProfile &b, int lastKickStep);
/// \brief The same, leaving out the wider of the two tracks' kicks.
/// \param a The first track's measures.
/// \param b The second track's measures.
/// \return The fit of the two grooves, with the later of the two tracks'
/// kickLastStep(); a track without a groove compares as an empty
/// GrooveProfile, so the fit is not compared (GrooveFit::isCompared
/// false) where either has none.
/// \since 0.5
MUSICANALYZE_EXPORT GrooveFit grooveFit(const MixMeasures &a, const MixMeasures &b);

/// \brief A track's share of its lowest band's rises away from its own kicks.
/// \param measures A measured result.
/// \return The share: near 0 where its low end is its kicks alone.
/// \since 0.5
MUSICANALYZE_EXPORT double lowAwayFromTheKicks(const MixMeasures &measures);

/// \brief Whether two tracks' kicks are alike.
/// \param a The first track's measures.
/// \param b The second track's measures.
/// \param toleranceMs How far apart the lags may be, in ms.
/// \return Both kicks steady and their lags at most `toleranceMs` apart.
/// \since 0.5 (named kicksAlike() until 0.9)
MUSICANALYZE_EXPORT bool areKicksAlike(const MixMeasures &a, const MixMeasures &b, double toleranceMs);

}  // namespace musicanalyze::experimental
