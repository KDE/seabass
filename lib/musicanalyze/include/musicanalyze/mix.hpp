// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "musicanalyze/beat.hpp"

namespace musicanalyze
{

// Two measures of a track for finding another that mixes well with it,
// both taken on the track's beat grid, which the caller gives: the
// measure does not look for a grid.
//
// Kick: how long the body of the kick (30 to 150 Hz) comes after its
// attack (2 to 8 kHz), in ms. Two tracks whose bodies trail their
// attacks by about as long can be laid over each other with their
// attacks together and the low ends not smeared. On 751 tracks of a
// private collection the lag was steady through the track on 390, and
// the lags of those lay between 20 and 76 ms.
//
// Groove: the rises of five bands (30-70, 70-150, 150-400, 400-1500 and
// 1500-5000 Hz) folded onto one bar of 96 steps, 24 a beat, step 0 on
// the attack. grooveFit() compares two pictures: alike in the upper two
// bands (the same swing) and apart in the lowest away from the kicks
// (the bass of one sits where the other has none). Where each track's
// kick rises in the lowest band is measured from the track itself
// (kickLowEndMs) and left out, the wider of the two tracks' reach; a
// track with little of its lowest band away from its kicks has no bass
// to compare (GrooveFit::lowCompared). See kickLastStep().
//
// Neither has been tested by listening: they are measurable, and
// separate tracks from each other, and that is all that is known.
//
// The audio: one channel (mono), full scale 1.0, at a rate from
// MixLowestRateHz to MixHighestRateHz. A sample that is no number counts
// as silence.
//
// The grid: every beat's time in ms from the first sample, in order
// (none before the one before it). It may sit a little off the attacks
// in the audio (a grid made on another decoder, say): the measure finds
// that offset itself, from where the kicks rise most near the beats, so
// two grids of one track a few ms apart give the same result. A grid
// further off than that, or half a beat out (the low end rising far more
// between the beats than on them), is refused; so is audio on which no
// attack stands out from its surroundings on the grid (no beat). That is
// a weak test: a held chord with a slow swell is still measured. The half
// beat rule is weak too, a known limit: of 96 tracks with one grid known
// to be wrong, the wrong grid was refused on 10 (the others are measured
// without notice, a wrong lag and a turned picture). Its threshold was
// set on grids that sit on the click, and is to be set again on tracks
// with a grid known to be wrong (#177).
//
// All filtering is done forward and backward (zero phase), so nothing is
// moved in time: a lag is a time, and a filter that delayed one band
// more than another would add to it.
//
// Memory: the audio is resampled to MixRate while fed and kept at that
// rate, so a meter holds 5.3 MB a minute of music while it is fed (float
// samples at 22050 Hz). finish() takes more while it filters and makes
// the low bands' analytic signals: MixPeakBytesPerMinute a minute at its
// peak (measured: the peak of a process doing nothing else, optimized
// build on x86-64; see MixPeakBytesPerMinute). Audio longer than
// MixLongestSeconds is not kept: such a track (a recorded mix) gets an
// error and costs no more memory than MixLongestSeconds fed.

// Goes up with every change after which the same audio and grid can
// give another result. tests/mix_results.txt holds the results on the
// test's own audio under this number, and the test fails when one
// changes while it does not.
// 2: a body peak at the start of its window, or one not rising above the
// low end at its attack, is no body; a grid whose attacks are 60 ms or
// more away, or that is half a beat out, is refused.
// 3: where each kick's low end rises is measured and kept (kickLowEndMs,
// beatMs); audio with no beat is said as such; the refusals sit further
// from the lab's tracks.
// 4: a lowest band led by a bass note has a low end of 0; where the
// kick's body is halfway up is kept (kickOnsetMs); audio on which no
// attack stands out is refused; a grid is taken up to 65.3 ms off (59.4
// before), and its offset is the kicks' where loud hats sit near them.
inline constexpr int MixRevision = 4;

inline constexpr int MixRate = 22050;
// The rates taken. Below 22050 Hz the attack band (2 to 8 kHz) is not
// all there; a rate far from any multiple of 50 Hz (44101, say) is
// refused as well, its resampling table would be too large.
inline constexpr int MixLowestRateHz = 22050;
inline constexpr int MixHighestRateHz = 192000;
inline constexpr double MixShortestSeconds = 30.0;
inline constexpr double MixLongestSeconds = 30.0 * 60.0;
inline constexpr std::size_t MixFewestBeats = 64;
// What a meter holds a minute of audio while fed (a minute at MixRate,
// as floats), and what finish() takes at its peak a minute of audio over
// a base of 16 MiB. Measured peaks for 2, 3.9, 4, 6, 7.9, 8 and 10 minutes
// of audio: 45, 70, 85, 111, 136, 166 and 192 MiB. The worst is just past
// a power of two of the analytic signal's transform (8 minutes: 18.7 MiB
// a minute over the base); this is rounded up from it.
inline constexpr std::size_t MixFedBytesPerMinute = std::size_t{MixRate} * 60 * sizeof(float);
inline constexpr std::size_t MixPeakBytesPerMinute = std::size_t{20} * 1024 * 1024;

inline constexpr int GrooveBands = 5;
inline constexpr int GrooveSteps = 96;
using GroovePicture = std::array<std::array<float, GrooveSteps>, GrooveBands>;

struct MixMeasures
{
    // The median lag of the kick's body after its attack, over the beats
    // that have a kick; none where fewer than 16 beats had a body in the
    // 80 ms looked at. Where the body peaks in the smoothed envelope: a
    // body that rises at once is read late, the more so the slower it
    // dies (4.9, 6.7 and 12.2 ms late for falls of 30, 60 and 120 ms), so
    // lags compare kicks of a like shape.
    std::optional<double> kickLagMs;
    // How far apart the lags' quartiles are.
    std::optional<double> kickSpreadMs;
    // Of the beats with a kick, the share where no body was found: the
    // low end still rising at the end of the 80 ms (a bass note going
    // on), only falling from its start (a note from before), or not
    // rising above its level at the attack.
    double kickWithoutBodyShare = 0.0;
    // Where the kicks' body is halfway up its rise, in ms after the attack
    // (the bodies folded): beside the lag, which is the peak and so moves
    // with the body's decay (one onset and one peak read 7.3 ms apart for
    // falls of 30 and 120 ms), so that a listening test can tell which of
    // the two says more. Kept, not yet used. Present where kickLagMs is,
    // unless the folded body does not climb.
    std::optional<double> kickOnsetMs;
    // A lag to go by: present, spread 8 ms or less, and a body found on
    // more than four kicks in five.
    bool kickSteady = false;
    // Where the attacks sit against the grid's beats, found track-wide:
    // positive where they come after them. Up to 65 ms either way.
    double gridOffsetMs = 0.0;
    // The grid's beat, the median of its intervals.
    double beatMs = 0.0;
    // Where the kick's rises in the lowest groove band end, in ms after
    // its attack: the first burst of that band's rises folded from the
    // kicks' attacks (those with a body, at least 16), with a margin, and
    // never past 150 ms (what rises later is bass); 0 where that band's
    // first burst tops later than 105 ms, so is a bass note's and not the
    // kick's (a known limit: a kick topping that late is taken for bass).
    // None where too few kicks had a body, or no burst stood out. It cannot
    // tell that there is no kick: a fold always has a highest place (tracks
    // without drums give a burst topping at about 11 ms); only the
    // stand-out test can, and that is weak.
    std::optional<double> kickLowEndMs;

    // Each band's rises over the bars that have a kick, as a share of the
    // band's own, step 0 on the downbeat where the grid says which beat
    // that is (barKnown), on the grid's first beat where not.
    GroovePicture groove{};
    bool hasGroove = false;
    bool barKnown = false;

    // Empty where measured. Otherwise why not, and nothing else is set:
    // "too short" (under MixShortestSeconds or MixFewestBeats), "too long"
    // (over MixLongestSeconds), "unsupported sample rate", "grid not
    // usable" (a time that is no number, out of reach, or before the one
    // before it), "no beat found" (no attack stands out on the grid; a
    // held chord with a slow swell is still measured),
    // "grid does not fit" (the attacks far from it, or it half a beat
    // out), "finished" (finish() asked twice, or of a meter moved from).
    std::string error;
    int revision = MixRevision;
};

// Whether audio at this rate is measured (a caller can ask before it
// decodes a whole file for "unsupported sample rate").
bool mixSampleRateTaken(int sampleRateHz);

// Measures a track handed over whole. `beats` is its grid, from the
// first sample, in order; beatInBar 1 to 4 on every beat lets the picture
// start on the downbeat.
MixMeasures measureMix(std::span<const float> samples, int sampleRateHz, std::span<const Beat> beats);

// The same of audio that comes in pieces: feed() them in order, of any
// length, then finish(). The result is the one measureMix() makes of the
// pieces joined, to the last digit. Past `longestSeconds` (a caller may
// ask for less than MixLongestSeconds; anything else, a number or not,
// is MixLongestSeconds) nothing more is kept and finish() says "too
// long". A rate not taken keeps nothing and finish() says so.
class MixMeter
{
public:
    explicit MixMeter(int sampleRateHz, double longestSeconds = MixLongestSeconds);
    ~MixMeter();
    MixMeter(MixMeter &&) noexcept;
    MixMeter &operator=(MixMeter &&) noexcept;

    // Ignored after finish(), and by a meter moved from.
    void feed(std::span<const float> samples);
    // The measures of everything fed on this grid; the meter is spent
    // after it.
    MixMeasures finish(std::span<const Beat> beats);

private:
    class State;
    std::unique_ptr<State> m_state;
};

// A track with under this share of its lowest band's rises away from the
// kicks has no bass there, and its low end is compared with nothing (a
// guess; a kick alone leaves residues of about 0.05).
inline constexpr double MixNoBassBelow = 0.15;
// A track whose upper bands (either of the two) have under this share of
// their rises on the steps swing compares (all but the kick's click) has
// no swing of its own to compare: what is there is the click's smear. On
// the lab's 751 tracks the lower band's share was 0.28 at the lowest (1 %
// 0.37, median 0.62), so none of their 4,489 pairs is under it; kicks
// and bass alone leave under 0.001.
inline constexpr double MixNoSwingBelow = 0.2;

struct GrooveFit
{
    // Whether there was anything to compare: false, and every value 0,
    // where either picture is empty (a refused or silent result).
    bool compared = false;
    // Whether both tracks have swing of their own to compare (each upper
    // band's share on the swing's steps MixNoSwingBelow at least): where
    // not, there is no score (0, and swing and the low end are not
    // compared either), and a caller orders the pair with those it could
    // not score.
    bool swingCompared = false;
    double upperA = 0.0;
    double upperB = 0.0;
    // swing less (minus) the low end's correlation: -2 to 2; -1 to 1,
    // the swing alone, where the low end was not compared.
    double score = 0.0;
    // The mean correlation of the two upper bands' pictures, without the
    // step before each beat, the beat and the one after (the kick's
    // click).
    double swing = 0.0;
    // The lowest band's correlation away from the kicks, negated: 1 where
    // one's bass is exactly where the other's is not, 0 where they have
    // nothing to do with each other. 0 where it was not compared.
    double lowApart = 0.0;
    // Each track's share of its lowest band away from the kicks, and
    // whether both have bass enough there to compare: where not, the
    // score is the swing alone.
    double bassA = 0.0;
    double bassB = 0.0;
    bool lowCompared = false;
};

// The last step of a beat a track's kick rises to in the lowest band, at
// its own tempo: kickLowEndMs in steps of beatMs / 24, two at least;
// the latest, eleven, where it is unknown (none, no number, or before the
// attack).
int kickLastStep(const MixMeasures &m);

// How well two grooves fit: the best of the four ways one bar can lie
// over the other, whether or not the pictures know their downbeat, so
// that every pair is scored alike. The lowest band is compared without
// the step before each beat and the steps to `lastKickStep` (held to 2
// to 11), each row centered and scaled over the steps kept.
GrooveFit grooveFit(const GroovePicture &a, const GroovePicture &b, int lastKickStep);
// The same, leaving out the wider of the two tracks' kicks.
GrooveFit grooveFit(const MixMeasures &a, const MixMeasures &b);

// A track's share of its lowest band's rises away from its own kicks:
// near 0 where its low end is its kicks alone.
double lowAwayFromTheKicks(const MixMeasures &m);

// Both kicks steady and their lags at most `toleranceMs` apart.
bool kicksAlike(const MixMeasures &a, const MixMeasures &b, double toleranceMs);

}  // namespace musicanalyze
