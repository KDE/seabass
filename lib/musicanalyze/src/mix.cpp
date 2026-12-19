// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "musicanalyze/experimental/mix.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <deque>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <numeric>
#include <utility>
#include <vector>

#include "cancel.hpp"
#include "transform.hpp"

namespace musicanalyze::experimental
{
namespace
{

// The envelopes are kept at a tenth of MixWorkingSampleRateHz: 0.45 ms a value.
constexpr int EnvelopeDecimation = 10;
constexpr int EnvelopeRate = MixWorkingSampleRateHz / EnvelopeDecimation;
constexpr int StepsPerBeat = GrooveSteps / 4;

// What measure() decides by. Each value is the lab prototype's, kept as
// it was when it measured 751 tracks of a private collection, unless its
// line says otherwise.
//
// The attack band and the kick's body band, in Hz (lab).
constexpr double AttackLowHz = 2000.0;
constexpr double AttackHighHz = 8000.0;
constexpr double BodyLowHz = 30.0;
constexpr double BodyHighHz = 150.0;
// A band's top is held under this share of MixWorkingSampleRateHz, below half of it
// (lab).
constexpr double BandTopOfRate = 0.45;
// A band whose top is at most this is measured by its analytic signal's
// size: its own slow cycles (33 ms at 30 Hz) would ripple through an
// envelope made of its samples' sizes (lab).
constexpr double AnalyticUpToHz = 400.0;
//
// How far the grid may sit from the attacks in the audio, either way:
// a decoder's offset (up to 52 ms measured) and a little room. An offset
// found at the edge of this is no offset found, so an offset is taken up
// to 65.3 ms.
constexpr double OffsetReachSeconds = 0.066;
// The attacks are also stacked this far either way as kicks (each rise
// weighed by how far the low end climbs after it): where the best of
// them within the reach is under this share of the best out there, the
// grid is not this audio's. On the lab's 751 tracks with their own grids
// the share was 0.40 at the lowest; the threshold sits well under it and
// refuses none of them. Soft kicks under loud hats a sixteenth away are
// not refused: the hats have no body behind them (the test makes that
// case), nor are they under loud hats a 32nd away: the offset itself is
// taken from the kicks where the strongest attacks have little body
// behind them (under OffsetKickShareAtLeast of the kicks' best) and the
// kicks' own attacks are a real share of theirs (OffsetKickAttackAtLeast).
//
// A known limit (#175, item 2): a kick with almost no attack of its own (a
// click of 0.03 against hats of 0.6, a 32nd after it) does not take the offset
// from the hats: its stacked rise is under OffsetKickAttackAtLeast of theirs,
// so the offset stays on the hats (+62.6 ms at 120 BPM).
//
// Where the two numbers come from is not known. OffsetKickShareAtLeast and
// OffsetKickAttackAtLeast were chosen with revision 4 (987afd232) as "under
// half" and "a real share" of the kicks, and the commit says only that on the
// lab's 751 tracks 6 offsets moved by more than 2 ms and none was newly
// refused; neither value was derived from the lab's numbers. No fixture needs
// 0.1: with it at 0.0 every check and mix_results.txt stay as they are, and at
// 0.03 or below the click-less fixture holds as well. The risk of going lower
// is a pad or bass swell (a large climb after, almost no rise) taken for a
// kick. Lowering it wants a lab run and a swell fixture first, and a
// MixRevision bump if any lab offset moves.
constexpr double AttackLookoutSeconds = 0.15;
constexpr double OffsetKickShareAtLeast = 0.5;
constexpr double OffsetKickAttackAtLeast = 0.1;
constexpr double AttackWithinReachBelow = 0.25;
// Where the attacks stacked on the grid stand out of their surroundings
// less than this (the best of the stack, 150 ms either way, against its
// mean), there is no beat to speak of (a held chord, a drone): refused as
// "no beat found". On the lab's 751 tracks with their own grids the
// lowest was 1.34 (0.1 % 1.36, 1 % 3.34, median 23); this sits 7 % under
// it and refuses none of them. It is a weak test: a held chord with a
// slow swell stands out 1.44 by it, noise 1.5, and those are measured.
constexpr double AttacksStandOutAtLeast = 1.25;
// How near the grid line, moved by that offset, a beat's attack is looked
// for (lab).
constexpr double AttackNearSeconds = 0.012;
// The window after an attack in which its kick's body is looked for
// (lab).
constexpr double BodyWindowSeconds = 0.080;
// Beats this near the end of the audio are not looked at (lab).
constexpr double EndMarginSeconds = 0.2;
// A finite sample is held within this either way when fed: far above any
// level audio has, and far enough under a float's largest that no
// filter's sum of it overflows.
constexpr float SampleHeldWithin = 1.0e6f;
// A peak this many envelope values (0.45 ms each) from either end of the
// window is no body: at the end the low end is still rising, a bass note
// going on (lab); at the start it only falls, a low note from before (a
// guess, the end's rule turned round).
constexpr std::ptrdiff_t BodyEdgeValues = 2;
// And a body has to rise above the low end's level at its attack by this
// much (a guess: a body 10 ms after its click, the shortest lag tested,
// peaks at 1.4 times its level at the attack).
constexpr double BodyAboveAttackLevel = 1.1;
// A beat has a kick where its body's peak is over this share of the
// peaks' value at this quantile, track-wide (lab).
constexpr double KickPeakQuantile = 0.8;
constexpr double KickPeakShare = 0.5;
// A lag is given from this many kicks with a body (lab).
constexpr std::size_t FewestBodies = 16;
// A steady kick: the lags' quartiles at most this far apart, and fewer
// than this share of the kicks without a body (lab: 390 of 751 tracks).
constexpr double SteadySpreadMs = 8.0;
constexpr double SteadyWithoutBodyBelow = 0.2;
// The envelopes' smoothing, in Hz: the attack, the body, the groove
// bands (lab).
constexpr double AttackSmoothHz = 150.0;
constexpr double BodySmoothHz = 80.0;
constexpr double GrooveSmoothHz = 60.0;
// A grid half a beat out: the rises of 30 to 150 Hz in the steps of the
// kick's body (one before each beat to four after) under this share of
// those half a beat later. On the lab's 751 tracks with their own grids
// the share was 0.474 at the lowest and 0.713 at the 1st percentile; the
// threshold sits well under them, and refuses none of those tracks.
// Beside the on-beat ratio it still refuses 17 of those 719 grids moved
// half a beat that the ratio does not (with the lookout above), and no
// grid of theirs unmoved.
constexpr double LowOnTheBeatBelow = 0.3;
// Judged only where those two places hold at least half of the 30 to
// 150 Hz rises (the two bands' pictures sum to 2): a track with no low
// end to speak of, or one whose low notes start elsewhere, says nothing
// about the grid (a guess).
constexpr double LowInBothPlacesAtLeast = 1.0;
// The steps of a beat the half-beat check above counts as the kick's: one
// before the beat (a step is centered on its place) to four after, the
// 80 ms body window at 125 BPM (a step is a 24th of a beat, 20 ms
// there); its 0.474 and 0.713 were measured with these.
constexpr int CheckStepsBefore = 1;
constexpr int CheckStepsAfter = 4;
// The on-beat ratio (MixMeasures::gridOnBeatRatio, judged against
// MixOnBeatRatioBelow): each band's rises in the picture within this many
// steps of the beats against those within as many of the half beats,
// over the bands from PictureFirstBand to PictureLastBand (70 to 1500
// Hz), the geometric mean of those that have rises in both places, where
// PictureFewestBands do. Left out: 30 to 70 Hz, where an off-beat bass
// rises on right grids more often than not (alone, 40 errors in 60
// grids of 30 heard recordings), and 1500 to 5000 Hz, the hats (12 in
// 60); the three bands chosen made none on those.
constexpr int PictureStepsAround = 2;
constexpr std::size_t PictureFirstBand = 1;
constexpr std::size_t PictureLastBand = 3;
constexpr int PictureFewestBands = 2;
// Where a kick's rises in the lowest groove band (30 to 70 Hz) end,
// measured on what the picture holds: that band's rises, folded from
// KickFoldBeforeMs before each kick's attack over a beat. The kick is the
// first burst: the fold's highest value between KickFoldBeforeMs before
// the attack and KickFirstBurstByMs after it, ending where the fold first
// falls to its floor (its lower quartile) plus KickBurstEndShare of that
// maximum; KickLowEndMarginMs is added, and the whole stays within
// KickLowEndCeilingMs of the attack: what still rises later is bass (a
// sub ducked by the kick swelling back, or kick and bass running into
// each other with no dip). Band 0's rises hold its filters' smear (95 %
// of a 45 Hz step's rises within 20 ms of the step, 48 ms at 35 Hz); the
// 30 to 150 Hz body lag does not, and with a fixed smear added it left
// kick in the kept steps of long kicks.
// Measured with this rule by another analysis on 181 tracks, the burst
// ending 50/66/91/103/119/132/143 ms after the click at 5/25/50/75/90/
// 95/99 % (later than 150 ms on 0.6 %, never later than 200 ms); on the
// lab's 751 tracks, those led by their kick (see KickBurstTopByMs),
// 54/79/100/116/137/149/150 ms with the margin, at the ceiling on 31 (in
// steps: median 5, 90 % 8, 99 % 9.5).
constexpr double KickFoldBeforeMs = 20.0;
constexpr double KickFirstBurstByMs = 120.0;
constexpr double KickBurstEndShare = 0.1;
constexpr double KickLowEndMarginMs = 10.0;
constexpr double KickLowEndCeilingMs = 150.0;
// A first burst that tops later than this after the attack is not the
// kick's: the lowest band is led by a bass note, and there is no kick's
// low end to leave out. Measured by another analysis: a kick's burst
// starts 20 ms after the click and tops at 57 ms at the median, by 102 ms
// on 99 %; on the 63 of its 722 tracks not led by their kick, the burst
// started at 75 ms and topped at 112 ms at the median (this analysis's
// ends there: 59/84/104/122/150/150/150 ms at 5/25/50/75/90/95/99 %,
// 10.7 % at the ceiling). On the lab's 751: of the 71 at the ceiling,
// the tops lay at 79/98/106/117/119 ms (5/25/50/75/95 %), 40 later than
// this; on the others at 56 ms at the median. 53 of the 751 are led so.
// The top, not the start, is the mark: on straight grids the burst
// started at -13/6/20/39/54/64/82 ms (5/25/50/75/90/95/99 %) when led by
// the kick and 47/70/85/100/108/111/115 ms when topping later than 105 ms,
// so a start later than 60 ms would take 7.7 % of the kick-led in, while
// a top later than 105 ms takes 0.6 %. 808s are led by their kick: on 51
// trap, hip-hop and halftime tracks the burst started at -14/-8/4/12/29,
// topped at 18/25/38/50/64 and ended at 50/62/79/102/122 ms (10/25/50/75/
// 90 %), none topping later than 105 ms (the test makes a synthetic one).
// A known limit: a kick whose burst in that band tops later than this is
// read as a bass note, and its low end is compared as bass.
constexpr double KickBurstTopByMs = 105.0;
// The steps grooveFit() leaves out of the lowest band's comparison, where
// a kick's low end sits: the step before each beat (a step is centered
// on its place) to the last step its low end reaches, the wider of the
// two tracks'. None reaches past KickLatestLastStep, half a beat less a
// step, and a track whose kick's end is unknown (too few kicks with a
// body, or no burst found) reaches it: cutting more loses only bass,
// cutting less lets a kick in. Every track's reaches KickSmallestLastStep
// at least (the step before the beat, the beat and the two after); one
// not led by its kick reaches that and no more.
constexpr int KickStepsBefore = 1;
constexpr int KickSmallestLastStep = 2;
constexpr int KickLatestLastStep = 11;

// A grid's times are taken up to this far from the audio's start, in ms;
// beyond it (or not a number) the grid is refused rather than rounded.
constexpr double FarthestBeatMs = 1.0e8;
// The resampler's tap table is refused above this many values (2 MB): a
// rate far from any multiple of 50 Hz would need one tap row for every
// fraction of a sample it falls at.
constexpr std::size_t MostResamplerTaps = std::size_t{1} << 18;

bool nearAKick(std::size_t step)
{
    const int inBeat = static_cast<int>(step % StepsPerBeat);
    return inBeat <= CheckStepsAfter || inBeat >= StepsPerBeat - CheckStepsBefore;
}

bool halfABeatAway(std::size_t step)
{
    const int inBeat = static_cast<int>((step + StepsPerBeat / 2) % StepsPerBeat);
    return inBeat <= CheckStepsAfter || inBeat >= StepsPerBeat - CheckStepsBefore;
}

using StepMask = std::array<bool, GrooveSteps>;

// The steps of a bar away from the kicks whose low end reaches `lastStep`.
StepMask awayFromTheKicks(int lastStep)
{
    StepMask away{};
    for (std::size_t s = 0; s < GrooveSteps; ++s) {
        const int inBeat = static_cast<int>(s % StepsPerBeat);
        away[s] = !(inBeat <= lastStep || inBeat >= StepsPerBeat - KickStepsBefore);
    }
    return away;
}


// Whether swing leaves out the step before each beat, the beat and the
// one after, where a kick's click sits in the upper bands: every four on
// the floor pair shares those spikes, so with them swing says more about
// the kick than the hats. On the lab's 4,489 pairs (tempi within 6 %),
// swing over all 96 steps ran 0.51/0.76/0.86/0.92/0.96 at 5/25/50/75/95 %,
// without those steps 0.10/0.59/0.72/0.81/0.90; the two correlate 0.70,
// and of a track's ten best partners by swing 7 change at the median (6
// to 8 on half the tracks); those 3 steps of 24 hold a third of the upper
// bands' rises (median 0.32 and 0.35). A switch, for a check on other
// tracks.
constexpr bool SwingLeavesTheClickOut = true;
constexpr StepMask SwingSteps = [] {
    StepMask kept{};
    for (std::size_t s = 0; s < GrooveSteps; ++s) {
        const std::size_t inBeat = s % StepsPerBeat;
        kept[s] = !SwingLeavesTheClickOut || !(inBeat == 0 || inBeat == 1 || inBeat == StepsPerBeat - 1);
    }
    return kept;
}();

constexpr std::array<std::array<double, 2>, GrooveBands> GrooveBandsHz{
    {{30.0, 70.0}, {70.0, 150.0}, {150.0, 400.0}, {400.0, 1500.0}, {1500.0, 5000.0}}};

// ------------------------------------------------------------- filters

// One second-order section as scipy's sosfilt runs it (transposed direct
// form II, the denominator's first coefficient 1).
struct Section
{
    double b0 = 0.0;
    double b1 = 0.0;
    double b2 = 0.0;
    double a1 = 0.0;
    double a2 = 0.0;
};
using Sections = std::vector<Section>;

// The analog prototype's edge as the bilinear transform needs it, for
// a frequency in Hz at `rate`: the transform then puts the edge exactly
// on that frequency.
double warped(double hz, double rate)
{
    return 4.0 * std::tan(std::numbers::pi * (2.0 * hz / rate) / 2.0);
}

// The poles of an analog Butterworth lowpass of `order`, edge 1.
std::vector<std::complex<double>> butterworthPoles(int order)
{
    std::vector<std::complex<double>> poles;
    for (int m = -order + 1; m < order; m += 2) {
        poles.push_back(-std::exp(std::complex<double>(0.0, std::numbers::pi * m / (2.0 * order))));
    }
    return poles;
}

std::complex<double> bilinear(std::complex<double> s)
{
    return (4.0 + s) / (4.0 - s);
}

// A Butterworth band-pass of order 4 (eight poles), as scipy's
// butter(4, [low, high], "bandpass") makes it. The sections differ from
// scipy's in how poles and zeros are paired; the filter they make
// together does not.
Sections bandPass(double lowHz, double highHz, double rate)
{
    const double w1 = warped(lowHz, rate);
    const double w2 = warped(highHz, rate);
    const double center = std::sqrt(w1 * w2);
    const double width = w2 - w1;
    std::vector<std::complex<double>> poles;
    for (const std::complex<double> p : butterworthPoles(4)) {
        const std::complex<double> scaled = p * width / 2.0;
        const std::complex<double> root = std::sqrt(scaled * scaled - center * center);
        poles.push_back(scaled + root);
        poles.push_back(scaled - root);
    }
    // Four zeros at 0 become four at z = 1, the four at infinity four
    // at z = -1.
    std::complex<double> denominator = 1.0;
    for (const std::complex<double> p : poles) {
        denominator *= 4.0 - p;
    }
    const double gain = std::pow(width, 4) * (std::pow(4.0, 4) / denominator).real();
    Sections sections;
    for (const std::complex<double> p : poles) {
        if (p.imag() <= 0.0) {
            continue;
        }
        const std::complex<double> z = bilinear(p);
        sections.push_back(Section{1.0, 0.0, -1.0, -2.0 * z.real(), std::norm(z)});
    }
    sections.front().b0 *= gain;
    sections.front().b1 *= gain;
    sections.front().b2 *= gain;
    return sections;
}

// A Butterworth lowpass of order 2, as scipy's butter(2, hz) makes it.
Sections lowPass(double hz, double rate)
{
    const double w = warped(hz, rate);
    std::complex<double> denominator = 1.0;
    std::complex<double> upper;
    for (const std::complex<double> p : butterworthPoles(2)) {
        denominator *= 4.0 - p * w;
        if (p.imag() > 0.0) {
            upper = bilinear(p * w);
        }
    }
    const double gain = w * w * (1.0 / denominator).real();
    return {Section{gain, 2.0 * gain, gain, -2.0 * upper.real(), std::norm(upper)}};
}

// Where each section's two states settle under a constant input of 1
// (scipy's sosfilt_zi): a filter started there on a signal's first value
// starts with no step.
std::vector<std::array<double, 2>> settledStates(const Sections &sections)
{
    std::vector<std::array<double, 2>> states;
    double scale = 1.0;
    for (const Section &s : sections) {
        const double first = s.b1 - s.a1 * s.b0;
        const double second = s.b2 - s.a2 * s.b0;
        const double determinant = 1.0 + s.a1 + s.a2;
        states.push_back({scale * (first + second) / determinant, scale * ((1.0 + s.a1) * second - s.a2 * first) / determinant});
        scale *= (s.b0 + s.b1 + s.b2) / (1.0 + s.a1 + s.a2);
    }
    return states;
}

class Cascade
{
public:
    Cascade(const Sections &sections, const std::vector<std::array<double, 2>> &settled, double start) : m_sections(sections)
    {
        for (const auto &state : settled) {
            m_states.push_back({state[0] * start, state[1] * start});
        }
    }
    double next(double x)
    {
        for (std::size_t i = 0; i < m_sections.size(); ++i) {
            const Section &s = m_sections[i];
            std::array<double, 2> &z = m_states[i];
            const double y = s.b0 * x + z[0];
            z[0] = s.b1 * x - s.a1 * y + z[1];
            z[1] = s.b2 * x - s.a2 * y;
            x = y;
        }
        return x;
    }

private:
    const Sections &m_sections;
    std::vector<std::array<double, 2>> m_states;
};

// The signal filtered forward and then backward, in place, as scipy's
// sosfiltfilt does it: each end extended by its own point reflection
// (three times the filter's length), and each pass started settled on
// its first value. Nothing is moved in time.
template<typename T>
void filterBothWays(const Sections &sections, std::vector<T> &x)
{
    const std::size_t n = x.size();
    if (n < 2) {
        return;
    }
    const std::size_t pad = std::min(n - 1, 3 * (2 * sections.size() + 1));
    const auto settled = settledStates(sections);
    const double first = x[0];
    const double last = x[n - 1];
    std::vector<double> rightIn(pad);
    for (std::size_t i = 0; i < pad; ++i) {
        rightIn[i] = 2.0 * last - static_cast<double>(x[n - 2 - i]);
    }
    Cascade forward(sections, settled, 2.0 * first - static_cast<double>(x[pad]));
    for (std::size_t i = 0; i < pad; ++i) {
        forward.next(2.0 * first - static_cast<double>(x[pad - i]));
    }
    for (std::size_t i = 0; i < n; ++i) {
        x[i] = static_cast<T>(forward.next(static_cast<double>(x[i])));
    }
    std::vector<double> rightOut(pad);
    for (std::size_t i = 0; i < pad; ++i) {
        rightOut[i] = forward.next(rightIn[i]);
    }
    Cascade backward(sections, settled, pad > 0 ? rightOut.back() : static_cast<double>(x[n - 1]));
    for (std::size_t i = pad; i-- > 0;) {
        backward.next(rightOut[i]);
    }
    for (std::size_t i = n; i-- > 0;) {
        x[i] = static_cast<T>(backward.next(static_cast<double>(x[i])));
    }
}

// The zeroth modified Bessel function, for the Kaiser window.
double besselI0(double x)
{
    double sum = 1.0;
    double term = 1.0;
    for (int k = 1; k < 64; ++k) {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
        if (term < sum * 1e-17) {
            break;
        }
    }
    return sum;
}

double kaiser(double position, double beta)
{
    // position from -1 to 1 across the window.
    const double inside = std::max(0.0, 1.0 - position * position);
    return besselI0(beta * std::sqrt(inside)) / besselI0(beta);
}

double sinc(double x)
{
    if (x == 0.0) {
        return 1.0;
    }
    const double angle = std::numbers::pi * x;
    return std::sin(angle) / angle;
}

// Every tenth value of a signal, lowpassed first, as scipy's
// resample_poly(x, 1, 10) makes it: 201 taps of a windowed sinc (Kaiser,
// beta 5) centered on each kept value, so it is not moved in time.
template<typename T>
std::vector<double> decimate(const std::vector<T> &x)
{
    constexpr int Half = 10 * EnvelopeDecimation;
    static const std::array<double, 2 * Half + 1> taps = [] {
        std::array<double, 2 * Half + 1> made{};
        double sum = 0.0;
        for (int i = 0; i <= 2 * Half; ++i) {
            const double m = i - Half;
            made[static_cast<std::size_t>(i)] = sinc(m / EnvelopeDecimation) / EnvelopeDecimation * kaiser(m / Half, 5.0);
            sum += made[static_cast<std::size_t>(i)];
        }
        for (double &tap : made) {
            tap /= sum;
        }
        return made;
    }();
    const auto n = static_cast<std::ptrdiff_t>(x.size());
    std::vector<double> out(static_cast<std::size_t>((n + EnvelopeDecimation - 1) / EnvelopeDecimation));
    for (std::size_t m = 0; m < out.size(); ++m) {
        const std::ptrdiff_t center = static_cast<std::ptrdiff_t>(m) * EnvelopeDecimation;
        const std::ptrdiff_t from = std::max<std::ptrdiff_t>(0, center - Half);
        const std::ptrdiff_t to = std::min<std::ptrdiff_t>(n - 1, center + Half);
        double sum = 0.0;
        for (std::ptrdiff_t i = from; i <= to; ++i) {
            sum += taps[static_cast<std::size_t>(center + Half - i)] * static_cast<double>(x[static_cast<std::size_t>(i)]);
        }
        out[m] = sum;
    }
    return out;
}

// The size of a signal's analytic signal (scipy's abs(hilbert(x, N)),
// N the power of two at or above its length): a level that has no ripple
// from the signal's own cycles.
std::vector<double> analyticSize(const std::vector<double> &x)
{
    const std::size_t n = x.size();
    std::size_t length = 1;
    while (length < n) {
        length <<= 1;
    }
    if (length < 2) {
        std::vector<double> out(n);
        for (std::size_t i = 0; i < n; ++i) {
            out[i] = std::abs(x[i]);
        }
        return out;
    }
    internal::Twiddles twiddles;
    internal::prepare(twiddles, length, false, false);
    std::vector<double> re(length);
    std::vector<double> im(length, 0.0);
    for (std::size_t i = 0; i < length; ++i) {
        const std::size_t from = twiddles.order[i];
        re[i] = from < n ? x[from] : 0.0;
    }
    internal::transformRows(re.data(), im.data(), length, twiddles);
    // The negative frequencies taken away, the positive ones doubled.
    for (std::size_t i = 1; i < length / 2; ++i) {
        re[i] *= 2.0;
        im[i] *= 2.0;
    }
    for (std::size_t i = length / 2 + 1; i < length; ++i) {
        re[i] = 0.0;
        im[i] = 0.0;
    }
    for (std::size_t i = 0; i < length; ++i) {
        const std::size_t other = twiddles.order[i];
        if (i < other) {
            std::swap(re[i], re[other]);
            std::swap(im[i], im[other]);
        }
    }
    internal::prepare(twiddles, length, true, false);
    internal::transformRows(re.data(), im.data(), length, twiddles);
    std::vector<double> out(n);
    const auto scale = static_cast<double>(length);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = std::hypot(re[i], im[i]) / scale;
    }
    return out;
}

// The audio at MixWorkingSampleRateHz, kept in blocks of a fixed size: one vector grown
// by doubling holds up to twice the audio at the moment it grows.
class HeldAudio
{
public:
    void push(float value)
    {
        if (m_blocks.empty() || m_blocks.back().size() == BlockValues) {
            m_blocks.emplace_back();
            m_blocks.back().reserve(BlockValues);
        }
        m_blocks.back().push_back(value);
        ++m_size;
    }
    void append(std::span<const float> values)
    {
        for (const float value : values) {
            push(value);
        }
    }
    std::size_t size() const { return m_size; }
    void copyTo(std::vector<float> &to) const
    {
        to.resize(m_size);
        auto at = to.begin();
        for (const std::vector<float> &block : m_blocks) {
            at = std::copy(block.begin(), block.end(), at);
        }
    }
    void clear()
    {
        m_blocks = {};
        m_size = 0;
    }

private:
    // 12 s at MixWorkingSampleRateHz.
    static constexpr std::size_t BlockValues = std::size_t{1} << 18;
    std::vector<std::vector<float>> m_blocks;
    std::size_t m_size = 0;
};

// A band's level at EnvelopeRate, smoothed below `smoothHz`. The band
// at MixWorkingSampleRateHz is let go before the analytic signal is made, so the two
// are never held at once beside the audio.
std::vector<double> envelope(const HeldAudio &audio, double lowHz, double highHz, double smoothHz)
{
    internal::checkCancelled();
    std::vector<float> work;
    audio.copyTo(work);
    filterBothWays(bandPass(lowHz, std::min(highHz, BandTopOfRate * MixWorkingSampleRateHz), MixWorkingSampleRateHz), work);
    internal::checkCancelled();
    std::vector<double> level;
    if (highHz <= AnalyticUpToHz) {
        std::vector<double> thin = decimate(work);
        work = {};
        level = analyticSize(thin);
    } else {
        for (float &value : work) {
            value = std::abs(value);
        }
        level = decimate(work);
    }
    internal::checkCancelled();
    filterBothWays(lowPass(smoothHz, EnvelopeRate), level);
    for (double &value : level) {
        value = std::max(value, 0.0);
    }
    return level;
}

std::vector<double> rises(const std::vector<double> &level)
{
    std::vector<double> out(level.size(), 0.0);
    for (std::size_t i = 1; i < level.size(); ++i) {
        out[i] = std::max(level[i] - level[i - 1], 0.0);
    }
    return out;
}

// The value at `q` (0 to 1) of what is given, between the two nearest
// where it falls between them (numpy's quantile).
double quantile(std::vector<double> values, double q)
{
    std::sort(values.begin(), values.end());
    const double position = q * static_cast<double>(values.size() - 1);
    const auto below = static_cast<std::size_t>(std::floor(position));
    const std::size_t above = std::min(below + 1, values.size() - 1);
    return values[below] + (values[above] - values[below]) * (position - static_cast<double>(below));
}

// Rounded to the nearest whole, a half to the even one (numpy's round).
std::ptrdiff_t nearest(double value)
{
    return static_cast<std::ptrdiff_t>(std::nearbyint(value));
}

// ------------------------------------------------------------ resampling

// Brings audio of any rate to MixWorkingSampleRateHz as it is fed: each value out is a
// windowed sinc (Kaiser, beta 8, 16 zero crossings either side) centered
// exactly on its time, so nothing is moved. Its place in the input is
// worked out from the value's number by whole-number arithmetic
// (n * rate / MixWorkingSampleRateHz), never by adding up a step, so that a long track
// does not drift; the fraction it falls at takes one of a few values,
// whose taps are made once.
class Resampler
{
public:
    // How many taps the table for `rate` holds: one row of them for each
    // fraction of an input sample a value out can fall at.
    static std::size_t tapsFor(int rate)
    {
        if (rate == MixWorkingSampleRateHz) {
            return 0;
        }
        const auto phases = static_cast<std::size_t>(MixWorkingSampleRateHz / std::gcd(rate, MixWorkingSampleRateHz));
        return phases * static_cast<std::size_t>(2 * halfFor(rate));
    }

    // The rate checked first (tapsFor(), MixLowestSampleRateHz and
    // MixHighestSampleRateHz): it is not here.
    explicit Resampler(int rate) : m_rate(rate)
    {
        if (rate == MixWorkingSampleRateHz) {
            return;
        }
        const auto common = static_cast<std::int64_t>(std::gcd(rate, MixWorkingSampleRateHz));
        m_unit = common;
        const auto phases = static_cast<std::size_t>(MixWorkingSampleRateHz / common);
        const double cutoff = cutoffFor(rate);
        m_half = halfFor(rate);
        const auto width = static_cast<std::size_t>(2 * m_half);
        m_taps.resize(phases * width);
        for (std::size_t phase = 0; phase < phases; ++phase) {
            const double fraction = static_cast<double>(phase) / static_cast<double>(phases);
            double sum = 0.0;
            for (std::size_t j = 0; j < width; ++j) {
                const double distance = static_cast<double>(static_cast<std::ptrdiff_t>(j) - m_half + 1) - fraction;
                const double tap = cutoff * sinc(cutoff * distance) * kaiser(distance / static_cast<double>(m_half), 8.0);
                m_taps[phase * width + j] = tap;
                sum += tap;
            }
            for (std::size_t j = 0; j < width; ++j) {
                m_taps[phase * width + j] /= sum;
            }
        }
    }

    // Every value out that the input so far decides.
    void feed(std::span<const float> samples, HeldAudio &out)
    {
        if (m_rate == MixWorkingSampleRateHz) {
            out.append(samples);
            m_received += static_cast<std::int64_t>(samples.size());
            return;
        }
        m_pending.insert(m_pending.end(), samples.begin(), samples.end());
        m_received += static_cast<std::int64_t>(samples.size());
        produce(out, false);
    }

    // The values out up to the end of the input, the input taken as
    // silence after its last value.
    void finish(HeldAudio &out)
    {
        if (m_rate != MixWorkingSampleRateHz) {
            produce(out, true);
        }
    }

    std::int64_t received() const { return m_received; }

private:
    // The edge at 0.45 of the lower of the two rates, relative to the
    // input's.
    static double cutoffFor(int rate) { return 0.9 * std::min(rate, MixWorkingSampleRateHz) / static_cast<double>(rate); }
    static std::ptrdiff_t halfFor(int rate) { return static_cast<std::ptrdiff_t>(std::ceil(16.0 / cutoffFor(rate))); }

    void produce(HeldAudio &out, bool atEnd)
    {
        const std::size_t width = static_cast<std::size_t>(2 * m_half);
        for (;;) {
            const std::int64_t place = m_next * m_rate;
            const std::int64_t base = place / MixWorkingSampleRateHz;
            if (atEnd ? base >= m_received : base + m_half >= m_received) {
                break;
            }
            const auto phase = static_cast<std::size_t>((place % MixWorkingSampleRateHz) / m_unit);
            const double *taps = m_taps.data() + phase * width;
            double sum = 0.0;
            const std::int64_t from = base - m_half + 1;
            for (std::size_t j = 0; j < width; ++j) {
                const std::int64_t at = from + static_cast<std::int64_t>(j);
                if (at < m_pendingStart || at >= m_received) {
                    continue;
                }
                sum += taps[j] * static_cast<double>(m_pending[static_cast<std::size_t>(at - m_pendingStart)]);
            }
            out.push(static_cast<float>(sum));
            ++m_next;
        }
        // What no value still to come reaches back to.
        const std::int64_t needed = (m_next * m_rate) / MixWorkingSampleRateHz - m_half + 1;
        if (needed - m_pendingStart > 65536) {
            const auto drop = static_cast<std::ptrdiff_t>(needed - m_pendingStart);
            m_pending.erase(m_pending.begin(), m_pending.begin() + drop);
            m_pendingStart = needed;
        }
    }

    std::int64_t m_rate;
    std::int64_t m_unit = 1;
    std::ptrdiff_t m_half = 0;
    std::vector<double> m_taps;
    std::vector<float> m_pending;
    std::int64_t m_pendingStart = 0;
    std::int64_t m_received = 0;
    std::int64_t m_next = 0;
};

// ------------------------------------------------------------- measuring

// Where the kicks' body reaches half its rise, in ms after the attacks:
// the body's envelope folded from the attacks over `after` values, and
// the first place it climbs halfway from its level at the attack to its
// peak. None where it does not climb.
std::optional<double> onsetAfter(const std::vector<double> &body, const std::vector<std::ptrdiff_t> &attacks,
                                 std::ptrdiff_t after)
{
    std::vector<double> fold(static_cast<std::size_t>(after), 0.0);
    for (const std::ptrdiff_t attack : attacks) {
        if (attack < 0 || attack + after > static_cast<std::ptrdiff_t>(body.size())) {
            continue;
        }
        for (std::ptrdiff_t i = 0; i < after; ++i) {
            fold[static_cast<std::size_t>(i)] += body[static_cast<std::size_t>(attack + i)];
        }
    }
    if (fold.empty()) {
        return std::nullopt;
    }
    const auto peak = std::max_element(fold.begin(), fold.end());
    if (!(*peak > fold.front())) {
        return std::nullopt;
    }
    const double half = fold.front() + 0.5 * (*peak - fold.front());
    const auto at = std::find_if(fold.begin(), peak + 1, [half](double v) { return v >= half; });
    return static_cast<double>(at - fold.begin()) / EnvelopeRate * 1000.0;
}

// Where the kick's first burst of rises in the lowest band ends after
// the attacks, in ms (see KickLowEndCeilingMs); none where no burst stands
// above the fold's floor.
std::optional<double> lowEndAfter(const std::vector<double> &rise, const std::vector<std::ptrdiff_t> &attacks,
                                  double beatIntervalMs)
{
    const auto before = static_cast<std::ptrdiff_t>(KickFoldBeforeMs / 1000.0 * EnvelopeRate);
    const auto span = static_cast<std::ptrdiff_t>(beatIntervalMs / 1000.0 * EnvelopeRate);
    const auto burstBy = static_cast<std::ptrdiff_t>(KickFirstBurstByMs / 1000.0 * EnvelopeRate);
    if (span <= burstBy) {
        return std::nullopt;
    }
    std::vector<double> fold(static_cast<std::size_t>(before + span), 0.0);
    int folded = 0;
    for (const std::ptrdiff_t attack : attacks) {
        if (attack - before < 0 || attack + span > static_cast<std::ptrdiff_t>(rise.size())) {
            continue;
        }
        for (std::ptrdiff_t i = -before; i < span; ++i) {
            fold[static_cast<std::size_t>(i + before)] += rise[static_cast<std::size_t>(attack + i)];
        }
        ++folded;
    }
    if (folded == 0) {
        return std::nullopt;
    }
    const double floor = quantile(fold, 0.25);
    const auto first = std::max_element(fold.begin(), fold.begin() + before + burstBy);
    if (!(*first > floor)) {
        return std::nullopt;
    }
    // Led by a bass note, not the kick: no kick's low end (0).
    if (static_cast<double>(first - fold.begin() - before) / EnvelopeRate * 1000.0 > KickBurstTopByMs) {
        return 0.0;
    }
    const double threshold = floor + KickBurstEndShare * *first;
    const auto end = std::find_if(first, fold.end(), [threshold](double v) { return v <= threshold; });
    const double endMs = static_cast<double>(end - fold.begin() - before) / EnvelopeRate * 1000.0;
    return std::min(endMs + KickLowEndMarginMs, KickLowEndCeilingMs);
}

// How far the level climbs in the `window` values after each of its
// values, above that value (0 where it does not): a running maximum.
// Where the window's maximum sits at its very end, the level is still
// rising there: the climb belongs to a later attack, not this one (a hat
// just before a kick is not given the kick's body behind it), and is 0
// (the same edge rule a beat's body is held to, BodyEdgeValues).
std::vector<double> climbAfter(const std::vector<double> &level, std::ptrdiff_t window)
{
    const auto n = static_cast<std::ptrdiff_t>(level.size());
    std::vector<double> climb(level.size(), 0.0);
    // From the end backwards: the places that can still be the window's
    // maximum, largest value first.
    std::deque<std::ptrdiff_t> held;
    for (std::ptrdiff_t i = n - 1; i >= 0; --i) {
        while (!held.empty() && level[static_cast<std::size_t>(held.back())] <= level[static_cast<std::size_t>(i)]) {
            held.pop_back();
        }
        held.push_back(i);
        while (held.front() >= i + window) {
            held.pop_front();
        }
        const std::ptrdiff_t lag = held.front() - i;
        climb[static_cast<std::size_t>(i)] = lag < window - BodyEdgeValues
                                                ? level[static_cast<std::size_t>(held.front())]
                                                      - level[static_cast<std::size_t>(i)]
                                                : 0.0;
    }
    return climb;
}

MixMeasures refused(AnalysisError why, const MixGridFit &fit = {})
{
    MixMeasures result;
    result.error = why;
    result.gridFit = fit;
    return result;
}

MixMeasures measure(const HeldAudio &audio, std::span<const Beat> grid)
{
    if (grid.size() < MixFewestBeats || static_cast<double>(audio.size()) < MixShortestSeconds * MixWorkingSampleRateHz) {
        return refused(AnalysisError::TooShort);
    }
    // Every time a number, in reach, and none before the one before it:
    // the rounding below and the steps between beats rely on it.
    for (std::size_t k = 0; k < grid.size(); ++k) {
        const double ms = grid[k].timeMs;
        if (!std::isfinite(ms) || std::abs(ms) > FarthestBeatMs || (k > 0 && ms < grid[k - 1].timeMs)) {
            return refused(AnalysisError::GridNotUsable);
        }
    }
    MixMeasures result;
    // What the grid-fit rules measured, and which of them refuse the grid:
    // decided at the end, so every rule's value is kept on a refused
    // result too.
    MixGridFit fit;
    std::vector<double> beats;
    beats.reserve(grid.size());
    result.hasDownbeat = true;
    {
        std::vector<double> intervals;
        for (std::size_t k = 1; k < grid.size(); ++k) {
            intervals.push_back(grid[k].timeMs - grid[k - 1].timeMs);
        }
        result.beatIntervalMs = quantile(intervals, 0.5);
        if (!(result.beatIntervalMs > 0.0)) {
            return refused(AnalysisError::GridNotUsable);
        }
    }
    for (const Beat &beat : grid) {
        beats.push_back(beat.timeMs / 1000.0);
        if (beat.beatInBar < 1 || beat.beatInBar > 4) {
            result.hasDownbeat = false;
        }
    }

    // Kick: where the attack band rises at each beat, and where the low
    // band peaks in the window after it. The two envelopes are let go
    // before the groove's are made.
    std::vector<bool> hasKick(beats.size(), false);
    // The attacks of the kicks that had a body, for where their low end
    // dies away.
    std::vector<std::ptrdiff_t> bodyAttacks;
    double offset = 0.0;
    {
        const std::vector<double> rise = rises(envelope(audio, AttackLowHz, AttackHighHz, AttackSmoothHz));
        const std::vector<double> body = envelope(audio, BodyLowHz, BodyHighHz, BodySmoothHz);
        const auto length = static_cast<std::ptrdiff_t>(rise.size());

        // The grid against the audio: where the attack rises most near
        // the beats, all beats stacked.
        const auto reach = static_cast<std::ptrdiff_t>(OffsetReachSeconds * EnvelopeRate);
        struct Placed
        {
            std::ptrdiff_t at;
            std::size_t beat;
        };
        std::vector<Placed> placed;
        for (std::size_t k = 0; k < beats.size(); ++k) {
            const std::ptrdiff_t at = nearest(beats[k] * EnvelopeRate);
            if (at > reach && at < length - static_cast<std::ptrdiff_t>(EndMarginSeconds * EnvelopeRate)) {
                placed.push_back({at, k});
            }
        }
        std::vector<double> stack(static_cast<std::size_t>(2 * reach + 1), 0.0);
        for (const Placed &p : placed) {
            for (std::ptrdiff_t d = -reach; d <= reach; ++d) {
                stack[static_cast<std::size_t>(d + reach)] += rise[static_cast<std::size_t>(p.at + d)];
            }
        }
        // Nothing rising near the beats (silence, a pad): no kick to look
        // for, and no offset to find.
        const bool anyRise = !placed.empty() && *std::max_element(stack.begin(), stack.end()) > 0.0;
        if (anyRise) {
            const auto after = static_cast<std::ptrdiff_t>(BodyWindowSeconds * EnvelopeRate);
            // Further out than the reach, the attacks are stacked too, as
            // they are (does anything stand out: no beat where nothing
            // does), and as kicks: each rise weighed by how far the low end
            // climbs in the body's window after it, so a loud hat a
            // sixteenth away, with no body behind it, is no kick.
            const std::vector<double> climb = climbAfter(body, after);
            const auto lookout = static_cast<std::ptrdiff_t>(AttackLookoutSeconds * EnvelopeRate);
            std::vector<double> wide(static_cast<std::size_t>(2 * lookout + 1), 0.0);
            std::vector<double> kicks(wide.size(), 0.0);
            for (const Placed &p : placed) {
                if (p.at - lookout < 0 || p.at + lookout >= length) {
                    continue;
                }
                for (std::ptrdiff_t d = -lookout; d <= lookout; ++d) {
                    const auto i = static_cast<std::size_t>(p.at + d);
                    wide[static_cast<std::size_t>(d + lookout)] += rise[i];
                    kicks[static_cast<std::size_t>(d + lookout)] += rise[i] * (i < climb.size() ? climb[i] : 0.0);
                }
            }
            double wideMean = 0.0;
            for (const double value : wide) {
                wideMean += value / static_cast<double>(wide.size());
            }
            if (!(*std::max_element(wide.begin(), wide.end()) >= AttacksStandOutAtLeast * wideMean)) {
                return refused(AnalysisError::NoBeatFound);
            }
            // The offset is where the attacks rise most within the reach,
            // unless the attacks there have little body behind them and the
            // kicks (attacks with one) rise most elsewhere within it with
            // an attack of their own: loud hats a 32nd off soft kicks do
            // not move the grid onto the hats.
            const auto kickAt = [&](std::ptrdiff_t d) { return kicks[static_cast<std::size_t>(d + lookout)]; };
            std::ptrdiff_t offsetSteps = (std::max_element(stack.begin(), stack.end()) - stack.begin()) - reach;
            std::ptrdiff_t kickSteps = offsetSteps;
            for (std::ptrdiff_t d = -reach; d <= reach; ++d) {
                kickSteps = kickAt(d) > kickAt(kickSteps) ? d : kickSteps;
            }
            if (kickAt(offsetSteps) < OffsetKickShareAtLeast * kickAt(kickSteps)
                && stack[static_cast<std::size_t>(kickSteps + reach)]
                       >= OffsetKickAttackAtLeast * stack[static_cast<std::size_t>(offsetSteps + reach)]) {
                offsetSteps = kickSteps;
            }
            const double within = kickAt(kickSteps);
            const double anywhere = *std::max_element(kicks.begin(), kicks.end());
            // At the edge of the reach, or the kicks far stronger further
            // out than anywhere within it, the attacks are further from the
            // grid than it looks: the grid is another track's, or wrong.
            fit.kicksWithinReach = anywhere > 0.0 ? std::optional<double>(within / anywhere) : std::nullopt;
            if (offsetSteps <= -reach || offsetSteps >= reach) {
                fit.refusals |= GridRefusal::AtReachEdge;
            }
            if (within < AttackWithinReachBelow * anywhere) {
                fit.refusals |= GridRefusal::KicksFurtherOut;
            }
            // The same kicks stacked halfway between each beat and the
            // next, within the same reach: kept for MixGridFit, not judged.
            // As a rule it fails both ways: an off-beat hat with a sub
            // note under it reads as a kick, and it refused right grids whose
            // kick's body sits in 70 to 150 Hz.
            std::vector<double> halfway(stack.size(), 0.0);
            for (std::size_t j = 0; j + 1 < placed.size(); ++j) {
                const std::size_t k = placed[j].beat;
                if (placed[j + 1].beat != k + 1) {
                    continue;
                }
                const std::ptrdiff_t mid = nearest(0.5 * (beats[k] + beats[k + 1]) * EnvelopeRate);
                if (mid - reach < 0 || mid + reach >= length) {
                    continue;
                }
                for (std::ptrdiff_t d = -reach; d <= reach; ++d) {
                    const auto i = static_cast<std::size_t>(mid + d);
                    halfway[static_cast<std::size_t>(d + reach)] += rise[i] * (i < climb.size() ? climb[i] : 0.0);
                }
            }
            const double halfwayBest = *std::max_element(halfway.begin(), halfway.end());
            fit.kicksOnTheBeat = halfwayBest > 0.0 ? std::optional<double>(within / halfwayBest) : std::nullopt;
            offset = static_cast<double>(offsetSteps) / EnvelopeRate;
            result.gridOffsetMs = offset * 1000.0;

            const auto near = static_cast<std::ptrdiff_t>(AttackNearSeconds * EnvelopeRate);
            struct Hit
            {
                std::size_t beat;
                std::ptrdiff_t attack;
                std::ptrdiff_t lagSteps;
                double peak;
                bool body;
            };
            std::vector<Hit> hits;
            for (const Placed &p : placed) {
                const std::ptrdiff_t center = p.at + offsetSteps;
                const std::ptrdiff_t from = std::max<std::ptrdiff_t>(0, center - near);
                const std::ptrdiff_t to = std::min(length, center + near + 1);
                if (from >= to) {
                    continue;
                }
                const std::ptrdiff_t attack =
                    from + (std::max_element(rise.begin() + from, rise.begin() + to) - (rise.begin() + from));
                if (attack + after > static_cast<std::ptrdiff_t>(body.size())) {
                    continue;
                }
                const auto window = body.begin() + attack;
                const std::ptrdiff_t lag = std::max_element(window, window + after) - window;
                const double peak = *(window + lag);
                const bool isBody = lag >= BodyEdgeValues && lag < after - BodyEdgeValues
                                    && peak > BodyAboveAttackLevel * *window;
                hits.push_back({p.beat, attack, lag, peak, isBody});
            }
            if (!hits.empty()) {
                std::vector<double> peaks;
                for (const Hit &h : hits) {
                    peaks.push_back(h.peak);
                }
                const double loud = quantile(peaks, KickPeakQuantile);
                std::vector<double> used;
                int kicks = 0;
                int withoutBody = 0;
                // A kick is a beat whose low end peaks loud among this
                // track's own, with no gate in absolute level: the same
                // track played quieter is the same track.
                for (const Hit &h : hits) {
                    if (!(h.peak > KickPeakShare * loud)) {
                        continue;
                    }
                    hasKick[h.beat] = true;
                    ++kicks;
                    if (h.body) {
                        used.push_back(static_cast<double>(h.lagSteps) / EnvelopeRate * 1000.0);
                        bodyAttacks.push_back(h.attack);
                    } else {
                        ++withoutBody;
                    }
                }
                result.kickWithoutBodyShare = static_cast<double>(withoutBody) / std::max(kicks, 1);
                if (used.size() >= FewestBodies) {
                    result.kickLagMs = quantile(used, 0.5);
                    result.kickSpreadMs = quantile(used, 0.75) - quantile(used, 0.25);
                    result.kickOnsetMs = onsetAfter(body, bodyAttacks, after);
                }
            }
        }
    }
    result.isKickSteady = result.kickLagMs.has_value() && *result.kickSpreadMs <= SteadySpreadMs
                        && result.kickWithoutBodyShare < SteadyWithoutBodyBelow;

    // Groove: each band's rises summed into 24 steps a beat, over the
    // beats that have a kick (a breakdown has another groove, or none),
    // beat by beat so a grid whose spacing changes is followed. A step is
    // centered on its place: step 0 is the beat itself.
    GrooveProfile groove{};
    bool hasGroove = false;
    for (std::size_t band = 0; band < GrooveBands; ++band) {
        internal::checkCancelled();
        const std::vector<double> r =
            rises(envelope(audio, GrooveBandsHz[band][0], GrooveBandsHz[band][1], GrooveSmoothHz));
        if (band == 0 && bodyAttacks.size() >= FewestBodies) {
            result.kickLowEndMs = lowEndAfter(r, bodyAttacks, result.beatIntervalMs);
        }
        std::vector<double> sums(r.size() + 1, 0.0);
        for (std::size_t i = 0; i < r.size(); ++i) {
            sums[i + 1] = sums[i] + r[i];
        }
        const auto last = static_cast<std::ptrdiff_t>(r.size());
        std::array<double, GrooveSteps> row{};
        for (std::size_t k = 0; k + 1 < beats.size(); ++k) {
            if (!hasKick[k]) {
                continue;
            }
            const std::size_t slot = result.hasDownbeat ? static_cast<std::size_t>(grid[k].beatInBar - 1) : k % 4;
            const double a = beats[k] + offset;
            const double b = beats[k + 1] + offset;
            std::array<std::ptrdiff_t, StepsPerBeat + 1> edges{};
            for (int s = 0; s <= StepsPerBeat; ++s) {
                const double edge = a + (b - a) * ((s - 0.5) / StepsPerBeat);
                edges[static_cast<std::size_t>(s)] = std::clamp<std::ptrdiff_t>(nearest(edge * EnvelopeRate), 0, last);
            }
            for (std::size_t s = 0; s < StepsPerBeat; ++s) {
                const double between = sums[static_cast<std::size_t>(edges[s + 1])] - sums[static_cast<std::size_t>(edges[s])];
                row[slot * StepsPerBeat + s] += between;
            }
        }
        double total = 0.0;
        for (const double value : row) {
            total += value;
        }
        for (std::size_t s = 0; s < GrooveSteps; ++s) {
            groove[band][s] = static_cast<float>(total > 0.0 ? row[s] / total : 0.0);
        }
        if (total > 0.0) {
            hasGroove = true;
        }
    }
    if (hasGroove) {
        result.groove = groove;
    }

    // The picture's rises near the beats against those near the half
    // beats, in the bands from 70 to 1500 Hz: on the beat the kick's body,
    // the snare and the chords' attacks; half a beat away the hats and an
    // off-beat bass, whose rises sit in the lowest band and the highest.
    if (hasGroove) {
        double logs = 0.0;
        int bands = 0;
        for (std::size_t band = 0; band < GrooveBands; ++band) {
            double near = 0.0;
            double half = 0.0;
            for (std::size_t s = 0; s < GrooveSteps; ++s) {
                const int inBeat = static_cast<int>(s % StepsPerBeat);
                const int fromBeat = std::min(inBeat, StepsPerBeat - inBeat);
                near += fromBeat <= PictureStepsAround ? groove[band][s] : 0.0f;
                half += std::abs(inBeat - StepsPerBeat / 2) <= PictureStepsAround ? groove[band][s] : 0.0f;
            }
            if (!(near > 0.0) || !(half > 0.0)) {
                continue;
            }
            fit.bandOnTheBeat[band] = near / half;
            if (band >= PictureFirstBand && band <= PictureLastBand) {
                logs += std::log(near / half);
                ++bands;
            }
        }
        if (bands >= PictureFewestBands) {
            result.gridOnBeatRatio = std::exp(logs / bands);
        }
        if (isGridHalfBeatOut(result)) {
            fit.refusals |= GridRefusal::OnBeatRatio;
        }
    }

    // The kick's body belongs on the beat. Where the low end rises far
    // more half a beat away, the grid is half a beat out, and the picture
    // would be turned by it.
    if (hasGroove) {
        double onTheBeat = 0.0;
        double halfAway = 0.0;
        for (std::size_t s = 0; s < GrooveSteps; ++s) {
            const double low = groove[0][s] + groove[1][s];
            onTheBeat += nearAKick(s) ? low : 0.0;
            halfAway += halfABeatAway(s) ? low : 0.0;
        }
        fit.lowOnTheBeat = halfAway > 0.0 ? std::optional<double>(onTheBeat / halfAway) : std::nullopt;
        fit.lowInBothPlaces = onTheBeat + halfAway;
        if (onTheBeat + halfAway >= LowInBothPlacesAtLeast && onTheBeat < LowOnTheBeatBelow * halfAway) {
            fit.refusals |= GridRefusal::LowEndHalfBeatOut;
        }
    }
    if (fit.refusals != GridRefusal::None) {
        MixMeasures out = refused(AnalysisError::GridDoesNotFit, fit);
        out.gridOnBeatRatio = result.gridOnBeatRatio;
        return out;
    }
    result.gridFit = fit;
    return result;
}

// The correlation of two rows of a picture, the second turned by `turn`
// steps (a whole number of beats), over the steps `counted` says, each
// row centered and scaled over those alone.
double correlation(const std::array<float, GrooveSteps> &a, const std::array<float, GrooveSteps> &b, std::size_t turn,
                   const StepMask &counted)
{
    double meanA = 0.0;
    double meanB = 0.0;
    double n = 0.0;
    for (std::size_t s = 0; s < GrooveSteps; ++s) {
        if (counted[s]) {
            meanA += a[s];
            meanB += b[(s + turn) % GrooveSteps];
            n += 1.0;
        }
    }
    meanA /= n;
    meanB /= n;
    double product = 0.0;
    double squaresA = 0.0;
    double squaresB = 0.0;
    for (std::size_t s = 0; s < GrooveSteps; ++s) {
        if (!counted[s]) {
            continue;
        }
        const double x = a[s] - meanA;
        const double y = b[(s + turn) % GrooveSteps] - meanB;
        product += x * y;
        squaresA += x * x;
        squaresB += y * y;
    }
    const double d = std::sqrt(squaresA * squaresB);
    return d > 0.0 ? product / d : 0.0;
}

// Whether a picture holds anything: one of a refused or silent result
// does not.
bool hasAny(const GrooveProfile &picture)
{
    for (const auto &row : picture) {
        for (const float value : row) {
            if (value > 0.0f) {
                return true;
            }
        }
    }
    return false;
}

// A row's share on the steps `counted` says.
double shareOn(const std::array<float, GrooveSteps> &row, const StepMask &counted)
{
    double on = 0.0;
    double all = 0.0;
    for (std::size_t s = 0; s < GrooveSteps; ++s) {
        all += row[s];
        on += counted[s] ? row[s] : 0.0;
    }
    return all > 0.0 ? on / all : 0.0;
}

}  // namespace

namespace
{

bool rateTaken(int rate)
{
    return rate >= MixLowestSampleRateHz && rate <= MixHighestSampleRateHz && Resampler::tapsFor(rate) <= MostResamplerTaps;
}

}  // namespace

class MixMeter::State
{
public:
    State(int rate, double longestSeconds)
        : resampler(rateTaken(rate) ? rate : MixWorkingSampleRateHz),
          rate(rate),
          taken(rateTaken(rate)),
          // A limit that is no number, none, or more than MixLongestSeconds
          // is MixLongestSeconds: no caller can switch it off.
          longestSeconds(longestSeconds > 0.0 && longestSeconds < MixLongestSeconds ? longestSeconds : MixLongestSeconds)
    {
    }

    Resampler resampler;
    int rate;
    bool taken;
    double longestSeconds;
    HeldAudio audio;
    // A piece of what is fed, cleaned, before the resampler takes it.
    std::vector<float> clean;
    bool tooLong = false;
    bool finished = false;
};

MixMeter::MixMeter(int sampleRateHz, double longestSeconds)
    : m_state(std::make_unique<State>(sampleRateHz, longestSeconds))
{
}
MixMeter::~MixMeter() = default;
MixMeter::MixMeter(MixMeter &&other) noexcept
    : m_state(std::move(other.m_state))
    , m_cancelled(other.m_cancelled.load(std::memory_order_relaxed))
{
}
MixMeter &MixMeter::operator=(MixMeter &&other) noexcept
{
    m_state = std::move(other.m_state);
    m_cancelled.store(other.m_cancelled.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return *this;
}

void MixMeter::cancel() noexcept
{
    m_cancelled.store(true, std::memory_order_relaxed);
}

void MixMeter::feed(std::span<const float> samples)
{
    // A meter moved from holds nothing, and takes nothing.
    if (!m_state) {
        return;
    }
    State &s = *m_state;
    // A sample that is no number (a decoder's slip) counts as silence:
    // left in, the filters would carry it through the rest of the track.
    // Cleaned a piece at a time, so a whole track handed over is not
    // copied whole.
    constexpr std::size_t Piece = 65536;
    std::vector<float> &clean = s.clean;
    clean.resize(std::min(Piece, samples.size()));
    // A cancel leaves the meter spent: what it held is let go.
    const bool done = internal::runUnlessCancelled(m_cancelled, [&] {
        for (std::size_t from = 0; from < samples.size(); from += Piece) {
            internal::checkCancelled();
            if (s.tooLong || !s.taken || s.finished) {
                return;
            }
            const std::size_t count = std::min(Piece, samples.size() - from);
            for (std::size_t i = 0; i < count; ++i) {
                const float value = samples[from + i];
                // A finite sample far out of range is held to SampleHeldWithin,
                // so no filter's sum of it overflows a float.
                clean[i] = std::isfinite(value) ? std::clamp(value, -SampleHeldWithin, SampleHeldWithin) : 0.0f;
            }
            s.resampler.feed(std::span<const float>(clean.data(), count), s.audio);
            if (static_cast<double>(s.resampler.received()) > s.longestSeconds * s.rate) {
                s.tooLong = true;
                s.audio.clear();
                s.resampler = Resampler(MixWorkingSampleRateHz);
            }
        }
    });
    if (!done) {
        s.audio.clear();
        s.resampler = Resampler(MixWorkingSampleRateHz);
    }
}

MixMeasures MixMeter::finish(std::span<const Beat> beats)
{
    if (!m_state) {
        return refused(AnalysisError::AlreadyFinished);
    }
    State &s = *m_state;
    MixMeasures result;
    if (m_cancelled.load(std::memory_order_relaxed)) {
        result.error = AnalysisError::Cancelled;
    } else if (s.finished) {
        result.error = AnalysisError::AlreadyFinished;
    } else if (!s.taken) {
        result.error = AnalysisError::SampleRateUnsupported;
    } else if (s.tooLong) {
        result.error = AnalysisError::TooLong;
    } else if (!internal::runUnlessCancelled(m_cancelled, [&] {
                   s.resampler.finish(s.audio);
                   result = measure(s.audio, beats);
               })) {
        result = refused(AnalysisError::Cancelled);
    }
    s.finished = true;
    s.audio.clear();
    return result;
}

bool MixMeasures::isValid() const
{
    return error == AnalysisError::None;
}

bool isMixSampleRateSupported(int sampleRateHz)
{
    return rateTaken(sampleRateHz);
}

MixMeasures measureMix(std::span<const float> samples, int sampleRateHz, std::span<const Beat> beats, std::stop_token stop)
{
    // Refused before anything is held of it.
    if (rateTaken(sampleRateHz) && static_cast<double>(samples.size()) > MixLongestSeconds * sampleRateHz) {
        return refused(AnalysisError::TooLong);
    }
    MixMeter meter(sampleRateHz);
    const std::stop_callback cancelOnStop(stop, [&meter] { meter.cancel(); });
    meter.feed(samples);
    return meter.finish(beats);
}

bool isGridHalfBeatOut(const MixMeasures &measures)
{
    return measures.gridOnBeatRatio && *measures.gridOnBeatRatio < MixOnBeatRatioBelow;
}

int kickLastStep(const MixMeasures &measures)
{
    if (!measures.kickLowEndMs || !(measures.beatIntervalMs > 0.0)) {
        return KickLatestLastStep;
    }
    // Held in range before it is a whole number, so a value from a file
    // edited by hand cannot overflow the cast; one that is no number, of
    // no size or before the attack is no end known.
    const double steps = std::ceil(*measures.kickLowEndMs / (measures.beatIntervalMs / StepsPerBeat));
    if (!std::isfinite(steps) || steps < 0.0) {
        return KickLatestLastStep;
    }
    return static_cast<int>(std::clamp<double>(steps, KickSmallestLastStep, KickLatestLastStep));
}

GrooveFit grooveFit(const GrooveProfile &a, const GrooveProfile &b, int lastKickStep)
{
    const StepMask away = awayFromTheKicks(std::clamp(lastKickStep, KickSmallestLastStep, KickLatestLastStep));
    GrooveFit best;
    if (!hasAny(a) || !hasAny(b)) {
        return best;
    }
    best.isCompared = true;
    best.swingShareFirst = std::min(shareOn(a[3], SwingSteps), shareOn(a[4], SwingSteps));
    best.swingShareSecond = std::min(shareOn(b[3], SwingSteps), shareOn(b[4], SwingSteps));
    best.isSwingCompared = best.swingShareFirst >= MixNoSwingBelow && best.swingShareSecond >= MixNoSwingBelow;
    if (!best.isSwingCompared) {
        return best;
    }
    best.bassShareFirst = shareOn(a[0], away);
    best.bassShareSecond = shareOn(b[0], away);
    best.isLowEndCompared = best.bassShareFirst >= MixNoBassBelow && best.bassShareSecond >= MixNoBassBelow;
    bool first = true;
    for (std::size_t turn = 0; turn < 4; ++turn) {
        const std::size_t steps = turn * StepsPerBeat;
        const double swing =
            0.5 * (correlation(a[3], b[3], steps, SwingSteps) + correlation(a[4], b[4], steps, SwingSteps));
        const double low = best.isLowEndCompared ? correlation(a[0], b[0], steps, away) : 0.0;
        const double score = swing - low;
        if (first || score > best.score) {
            best.score = score;
            best.swing = swing;
            best.lowApart = -low;
            first = false;
        }
    }
    return best;
}

GrooveFit grooveFit(const MixMeasures &a, const MixMeasures &b)
{
    // A result without a groove compares as an empty one: not compared.
    return grooveFit(a.groove.value_or(GrooveProfile{}), b.groove.value_or(GrooveProfile{}), std::max(kickLastStep(a), kickLastStep(b)));
}

double lowAwayFromTheKicks(const MixMeasures &measures)
{
    return measures.groove ? shareOn((*measures.groove)[0], awayFromTheKicks(kickLastStep(measures))) : 0.0;
}

bool areKicksAlike(const MixMeasures &a, const MixMeasures &b, double toleranceMs)
{
    return a.isKickSteady && b.isKickSteady && a.kickLagMs && b.kickLagMs
           && std::abs(*a.kickLagMs - *b.kickLagMs) <= toleranceMs;
}

}  // namespace musicanalyze::experimental
