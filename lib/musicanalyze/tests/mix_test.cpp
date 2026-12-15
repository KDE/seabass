// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// The mix measures (mix.hpp) on audio made here: a kick whose body
// trails its click by a known time, hats between the beats, a bass on
// the beats or between them. Every sound is a formula of time, so the
// same track can be made at any sample rate.
//
// The results on a few of these tracks are also held to
// tests/mix_results.txt, written under the MixRevision it names: a
// result that changes while MixRevision does not is a failure.
//
//   musicanalyze_mix_test <mix_results.txt>           check
//   musicanalyze_mix_test --write <mix_results.txt>   write it again,
//                                                      refused where a
//                                                      result changed and
//                                                      the revision did not

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <chrono>
#if defined(__linux__)
#include <sys/resource.h>
#endif
#include <fstream>
#include <memory>
#include <functional>
#include <iomanip>
#include <iostream>
#include <array>
#include <limits>
#include <map>
#include <sstream>
#include <numbers>
#include <span>
#include <string>
#include <vector>

#include "musicanalyze/experimental/mix.hpp"

namespace
{

using namespace musicanalyze;
using namespace musicanalyze::experimental;

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

std::string number(double value)
{
    return std::to_string(value);
}

// ---------------------------------------------------------------- audio

struct Track
{
    std::vector<float> samples;
    int rate = 0;
    std::vector<Beat> beats;
};

struct Recipe
{
    int rate = 44100;
    double bpm = 125.0;
    double seconds = 40.0;
    double firstBeat = 0.25;
    // How long after its click the kick's body is loudest.
    double lagMs = 40.0;
    // The body's pitch: 55 Hz lies in the lowest groove band, 100 Hz in
    // the next.
    double bodyHz = 55.0;
    // A bass note of 45 Hz halfway between the beats, at this gain (the
    // kick's body has 0.8).
    bool bassBetween = false;
    double bassGain = 0.8;
    // A hat on every off-beat, or on the second sixteenth.
    bool hats = true;
    double hatAt = 0.5;
    double hatGain = 0.3;
    // No body after the click: a kick of clicks only.
    bool body = true;
    // The body rising fast and dying slowly (a real kick's shape) rather
    // than a bell; it is loudest lagMs after the click all the same.
    bool slowDecay = false;
    // A low note of 45 Hz begun 50 ms before every beat and dying
    // through it: the low end only falls after each attack.
    bool fallingSub = false;
    // The tempo at the end, where it changes along the track (from bpm,
    // evenly in time); 0, it does not.
    double endBpm = 0.0;
    // How long a slowly dying body takes to fall to 1/e.
    double decayMs = 60.0;
    // The click's gain.
    double clickGain = 0.5;
    // Where in the beat the 45 Hz bass note between the beats is
    // loudest (from its start, 30 ms before).
    double bassAt = 0.5;
    // Hats on the three sixteenths after every beat as well, at this
    // gain (0: none).
    double sixteenthHats = 0.0;
    // No click and no kick at all: a steady chord of low tones, held from
    // the first sample to the last; with padSwell, the chord of before
    // this was refused, swelling slowly and with a high tone in it.
    bool padOnly = false;
    bool padSwell = false;
    // With padOnly, clicks of this gain on the beats (0: none), and no
    // body after them.
    double padClicks = 0.0;
    // With padOnly, a noise of this gain instead of the chord (0: none),
    // the same on every run.
    double padNoise = 0.0;
    // The kick's knock: tones of 300 and 900 Hz with the click, dying in
    // a few ms, at this gain (0: none). A real kick has its beater's knock
    // and its body's sweep between 70 and 1500 Hz, where the picture tells
    // the beat from the off-beat; a pure low tone and a click above 2 kHz
    // have nothing there, and under these hats (a partial at 1.1 kHz) such
    // a kick reads 0.78 on its own grid, just under MixOnBeatRatioBelow.
    double knockGain = 0.3;
    // An 808-like kick instead of the body: a long tone whose pitch falls
    // from 110 Hz towards 45 Hz, crossing 70 Hz (into the lowest groove
    // band) 60 ms after the click and settling there by about 120 ms.
    bool eightOhEight = false;
};

void add(Track &track, double from, double to, const std::function<double(double)> &sound)
{
    const auto first = static_cast<std::ptrdiff_t>(std::ceil(from * track.rate));
    const auto last = std::min(static_cast<std::ptrdiff_t>(to * track.rate), static_cast<std::ptrdiff_t>(track.samples.size()) - 1);
    for (std::ptrdiff_t i = std::max<std::ptrdiff_t>(first, 0); i <= last; ++i) {
        track.samples[static_cast<std::size_t>(i)] += static_cast<float>(sound(static_cast<double>(i) / track.rate));
    }
}

// A click of 4 and 6.3 kHz that starts at once and is gone in a few ms.
void addClick(Track &track, double at, double gain = 0.5)
{
    add(track, at, at + 0.02, [at, gain](double t) {
        const double since = t - at;
        return gain * std::exp(-since / 0.002)
               * (std::sin(2.0 * std::numbers::pi * 4000.0 * since) + std::sin(2.0 * std::numbers::pi * 6300.0 * since));
    });
}

// A tone whose level is a bell 12 ms wide, loudest at `peak`.
void addBody(Track &track, double peak, double hz, double gain)
{
    constexpr double Width = 0.012;
    add(track, peak - 4.0 * Width, peak + 4.0 * Width, [=](double t) {
        const double from = (t - peak) / Width;
        return gain * std::exp(-0.5 * from * from) * std::sin(2.0 * std::numbers::pi * hz * t);
    });
}

// A tone loudest `peak` after `at`: rising over 3 ms to there, then
// dying away over 60 ms.
void addSlowBody(Track &track, double at, double peak, double hz, double gain, double decay = 0.06)
{
    add(track, at + peak - 0.003, at + peak + 5.0 * decay, [=](double t) {
        const double from = t - (at + peak);
        const double level = from < 0.0 ? 1.0 + from / 0.003 : std::exp(-from / decay);
        return gain * level * std::sin(2.0 * std::numbers::pi * hz * t);
    });
}

// A low note begun 50 ms before `at` and dying through it.
void addFallingSub(Track &track, double at)
{
    const double begun = at - 0.05;
    add(track, begun, at + 0.3, [=](double t) {
        const double since = t - begun;
        return 0.9 * std::min(1.0, since / 0.005) * std::exp(-since / 0.08) * std::sin(2.0 * std::numbers::pi * 45.0 * t);
    });
}

void addEightOhEight(Track &track, double at)
{
    constexpr double Fall = 0.063;
    add(track, at, at + 0.4, [at](double t) {
        const double since = t - at;
        // The phase of a pitch of 45 + 65 e^(-since / Fall) Hz.
        const double phase = 2.0 * std::numbers::pi * (45.0 * since + 65.0 * Fall * (1.0 - std::exp(-since / Fall)));
        const double level = std::min(1.0, since / 0.002) * std::exp(-since / 0.25);
        return 0.8 * level * std::sin(phase);
    });
}

// The knock of a kick's beater: 300 and 900 Hz, gone in about 20 ms.
void addKnock(Track &track, double at, double gain)
{
    add(track, at, at + 0.03, [at, gain](double t) {
        const double since = t - at;
        return gain * std::exp(-since / 0.005)
               * (std::sin(2.0 * std::numbers::pi * 300.0 * since) + std::sin(2.0 * std::numbers::pi * 900.0 * since));
    });
}

void addHat(Track &track, double at, double gain = 0.3)
{
    add(track, at, at + 0.06, [at, gain](double t) {
        const double since = t - at;
        return gain * std::exp(-since / 0.01)
               * (std::sin(2.0 * std::numbers::pi * 1100.0 * since) + std::sin(2.0 * std::numbers::pi * 3100.0 * since));
    });
}

Track make(const Recipe &recipe)
{
    Track track;
    track.rate = recipe.rate;
    track.samples.assign(static_cast<std::size_t>(recipe.seconds * recipe.rate), 0.0f);
    double at = recipe.firstBeat;
    for (;;) {
        const double bpm = recipe.endBpm > 0.0 ? recipe.bpm + (recipe.endBpm - recipe.bpm) * at / recipe.seconds
                                               : recipe.bpm;
        const double period = 60.0 / bpm;
        if (at + period > recipe.seconds) {
            break;
        }
        track.beats.push_back(Beat{at * 1000.0, 0});
        if (recipe.padOnly) {
            if (recipe.padClicks > 0.0) {
                addClick(track, at, recipe.padClicks);
            }
            at += period;
            continue;
        }
        addClick(track, at, recipe.clickGain);
        if (recipe.knockGain > 0.0) {
            addKnock(track, at, recipe.knockGain);
        }
        if (recipe.eightOhEight) {
            addEightOhEight(track, at);
        } else if (recipe.body && recipe.slowDecay) {
            addSlowBody(track, at, recipe.lagMs / 1000.0, recipe.bodyHz, 0.8, recipe.decayMs / 1000.0);
        } else if (recipe.body) {
            addBody(track, at + recipe.lagMs / 1000.0, recipe.bodyHz, 0.8);
        }
        if (recipe.fallingSub) {
            addFallingSub(track, at);
        }
        if (recipe.hats) {
            addHat(track, at + recipe.hatAt * period, recipe.hatGain);
        }
        if (recipe.bassBetween) {
            addBody(track, at + recipe.bassAt * period + 0.03, 45.0, recipe.bassGain);
        }
        if (recipe.sixteenthHats > 0.0) {
            for (const double sixteenth : {0.25, 0.5, 0.75}) {
                addHat(track, at + sixteenth * period, recipe.sixteenthHats);
            }
        }
        at += period;
    }
    if (recipe.padOnly) {
        if (recipe.padNoise > 0.0) {
            std::uint32_t seed = 12345;
            for (float &sample : track.samples) {
                seed = seed * 1664525u + 1013904223u;
                sample += static_cast<float>(recipe.padNoise * (static_cast<double>(seed >> 8) / 16777216.0 - 0.5));
            }
        } else if (recipe.padSwell) {
            add(track, 0.0, recipe.seconds, [](double t) {
                const double swell = 0.75 + 0.25 * std::sin(2.0 * std::numbers::pi * 0.1 * t);
                return 0.2 * swell
                       * (std::sin(2.0 * std::numbers::pi * 55.0 * t) + std::sin(2.0 * std::numbers::pi * 82.4 * t)
                          + std::sin(2.0 * std::numbers::pi * 3300.0 * t));
            });
        } else {
            add(track, 0.0, recipe.seconds, [](double t) {
                return 0.3 * (std::sin(2.0 * std::numbers::pi * 55.0 * t) + std::sin(2.0 * std::numbers::pi * 82.4 * t));
            });
        }
    }
    return track;
}

std::vector<Beat> shifted(const std::vector<Beat> &beats, double ms)
{
    std::vector<Beat> moved = beats;
    for (Beat &beat : moved) {
        beat.timeMs += ms;
    }
    return moved;
}

MixMeasures measured(const Track &track)
{
    return measureMix(track.samples, track.rate, track.beats);
}

// The correlation of one band of two pictures, as they lie.
// A result's groove, or an empty one where it has none.
GrooveProfile profileOf(const MixMeasures &m)
{
    return m.groove.value_or(GrooveProfile{});
}

double bandCorrelation(const GrooveProfile &a, const GrooveProfile &b, std::size_t band)
{
    double meanA = 0.0;
    double meanB = 0.0;
    for (std::size_t s = 0; s < GrooveSteps; ++s) {
        meanA += a[band][s] / GrooveSteps;
        meanB += b[band][s] / GrooveSteps;
    }
    double product = 0.0;
    double squaresA = 0.0;
    double squaresB = 0.0;
    for (std::size_t s = 0; s < GrooveSteps; ++s) {
        product += (a[band][s] - meanA) * (b[band][s] - meanB);
        squaresA += (a[band][s] - meanA) * (a[band][s] - meanA);
        squaresB += (b[band][s] - meanB) * (b[band][s] - meanB);
    }
    return squaresA * squaresB > 0.0 ? product / std::sqrt(squaresA * squaresB) : 0.0;
}

double lowest(const GrooveProfile &a, const GrooveProfile &b)
{
    double least = 1.0;
    for (std::size_t band = 0; band < GrooveBands; ++band) {
        least = std::min(least, bandCorrelation(a, b, band));
    }
    return least;
}

std::string lagText(const MixMeasures &m)
{
    return m.kickLagMs ? number(*m.kickLagMs) : std::string("none");
}

// ---------------------------------------------------------------- tests

void theLagIsTheBodyAfterTheClick()
{
    for (const double lag : {10.0, 15.0, 22.0, 35.0, 50.0, 65.0}) {
        Recipe recipe;
        recipe.lagMs = lag;
        const MixMeasures m = measured(make(recipe));
        check(m.isValid(), "lag " + number(lag) + ": measured (" + std::string(errorString(m.error)) + ")");
        check(m.kickLagMs && std::abs(*m.kickLagMs - lag) <= 2.0, "lag " + number(lag) + " ms measured as " + lagText(m));
        check(m.isKickSteady, "lag " + number(lag) + ": a steady kick");
    }
}

// A body that rises in 3 ms and dies over 60 ms, a real kick's shape, is
// measured late: 6.7 ms after its true peak at every lag tried (26.8,
// 46.7, 66.7 ms for 20, 40, 60). The band filter (30 to 150 Hz) and the
// 80 Hz smoothing spread the sudden rise over the next cycle of a 55 Hz
// tone, and the slow fall keeps the envelope up behind it; a body shaped
// like a bell is measured where it peaks. Two kicks of one shape are
// biased alike, which is what comparing lags needs.
void aSlowlyDyingBodyIsMeasuredLate()
{
    for (const double lag : {20.0, 40.0, 60.0}) {
        Recipe recipe;
        recipe.lagMs = lag;
        recipe.slowDecay = true;
        const MixMeasures m = measured(make(recipe));
        check(m.kickLagMs && *m.kickLagMs >= lag + 5.5 && *m.kickLagMs <= lag + 8.0,
              "a slowly dying body loudest at " + number(lag) + " ms: measured " + lagText(m));
        check(m.isKickSteady, "a slowly dying body at " + number(lag) + " ms: steady");
    }
}

// A low note dying through every attack peaks at the window's start: no
// body, so no lag and no steady kick, where it once read as a steady
// kick 0 ms after its click.
void aFallingLowNoteIsNoKick()
{
    Recipe recipe;
    recipe.body = false;
    recipe.fallingSub = true;
    const MixMeasures m = measured(make(recipe));
    check(m.isValid(), "measured (" + std::string(errorString(m.error)) + ")");
    check(!m.isKickSteady && !m.kickLagMs, "a falling low note: no kick (lag " + lagText(m) + ")");
    check(m.kickWithoutBodyShare > 0.8, "no body on the beats (share " + number(m.kickWithoutBodyShare) + ")");
}

void clicksAloneAreNoKick()
{
    Recipe recipe;
    recipe.body = false;
    const MixMeasures m = measured(make(recipe));
    check(m.isValid() && !m.isKickSteady, "clicks without a body: no steady kick (lag " + lagText(m) + ")");
}

void silenceIsNothing()
{
    Recipe recipe;
    Track track = make(recipe);
    std::fill(track.samples.begin(), track.samples.end(), 0.0f);
    const MixMeasures m = measured(track);
    check(m.isValid(), "silence: no error (" + std::string(errorString(m.error)) + ")");
    check(!m.kickLagMs && !m.isKickSteady && !m.groove, "silence: no kick and no groove");
}

void aChangingTempoIsFollowed()
{
    Recipe recipe;
    recipe.bpm = 118.0;
    recipe.endBpm = 132.0;
    recipe.lagMs = 38.0;
    const MixMeasures m = measured(make(recipe));
    check(m.kickLagMs && std::abs(*m.kickLagMs - 38.0) <= 2.0, "118 to 132 BPM: the lag (" + lagText(m) + ")");
    check(m.isKickSteady, "118 to 132 BPM: steady");
    // The hats stay between the beats, beat by beat.
    double between = 0.0;
    for (std::size_t s = 0; s < GrooveSteps; ++s) {
        const int inBeat = static_cast<int>(s % 24);
        between += inBeat >= 10 && inBeat <= 14 ? profileOf(m)[4][s] : 0.0;
    }
    check(between > 0.6, "118 to 132 BPM: the hats between the beats (" + number(between) + ")");
}

void theGridMayBeOffTheAttacks()
{
    Recipe recipe;
    recipe.lagMs = 42.0;
    const Track track = make(recipe);
    const MixMeasures on = measured(track);
    for (const double ms : {5.0, 20.0, -20.0}) {
        const std::vector<Beat> beats = shifted(track.beats, ms);
        const MixMeasures off = measureMix(track.samples, track.rate, beats);
        check(on.kickLagMs && off.kickLagMs && std::abs(*on.kickLagMs - *off.kickLagMs) <= 0.5,
              "grid moved by " + number(ms) + " ms: the same lag");
        check(std::abs(off.gridOffsetMs - on.gridOffsetMs + ms) <= 1.0,
              "grid moved by " + number(ms) + " ms: the offset found moves with it (" + number(off.gridOffsetMs) + ")");
        check(lowest(profileOf(on), profileOf(off)) > 0.99,
              "grid moved by " + number(ms) + " ms: the same picture (" + number(lowest(profileOf(on), profileOf(off))) + ")");
    }
}

void aGridThatDoesNotFitIsRefused()
{
    Recipe recipe;
    const Track track = make(recipe);
    for (const double ms : {75.0, -75.0, 120.0}) {
        const MixMeasures m = measureMix(track.samples, track.rate, shifted(track.beats, ms));
        check(m.error == AnalysisError::GridDoesNotFit && !m.kickLagMs && !m.groove,
              "grid " + number(ms) + " ms from the attacks: refused (" + std::string(errorString(m.error)) + ")");
        check(hasAnyRefusal(m.gridFit.refusals) && !hasRefusal(m.gridFit.refusals, GridRefusal::OnBeatRatio)
                  && (hasRefusal(m.gridFit.refusals, GridRefusal::AtReachEdge) || hasRefusal(m.gridFit.refusals, GridRefusal::KicksFurtherOut)),
              "grid " + number(ms) + " ms from the attacks: refused by the attacks' reach or the lookout, not by the ratio");
    }
    // Half a beat out: the clicks of the hats are where the grid is, and
    // the kicks' bodies half a beat away from it.
    const double half = 30000.0 / recipe.bpm;
    const MixMeasures m = measureMix(track.samples, track.rate, shifted(track.beats, half));
    check(m.error == AnalysisError::GridDoesNotFit, "a grid half a beat out: refused (" + std::string(errorString(m.error)) + ")");
    check(measureMix(track.samples, track.rate, track.beats).gridFit.refusals == GridRefusal::None, "a grid on the attacks: no refusal");
}

// The refusals are flags: any of them in one value, each found again.
void refusalsAreFlags()
{
    GridRefusal both = GridRefusal::AtReachEdge | GridRefusal::OnBeatRatio;
    check(hasRefusal(both, GridRefusal::AtReachEdge) && hasRefusal(both, GridRefusal::OnBeatRatio)
              && !hasRefusal(both, GridRefusal::KicksFurtherOut) && !hasRefusal(both, GridRefusal::LowEndHalfBeatOut),
          "two refusals together: each is found, the others are not");
    check(hasAnyRefusal(both) && !hasAnyRefusal(GridRefusal::None), "hasAnyRefusal() asks whether there is any");
    check(!hasRefusal(both, GridRefusal::None) && !hasRefusal(GridRefusal::None, GridRefusal::None),
          "None is no refusal: no set holds it");
    both |= GridRefusal::LowEndHalfBeatOut;
    check(hasRefusal(both, GridRefusal::LowEndHalfBeatOut) && (both & GridRefusal::KicksFurtherOut) == GridRefusal::None,
          "a refusal added is there, one not added is not");
}

// Whether the on-beat ratio refused a grid and the older rules did not:
// the reach's edge, the lookout (kicks stronger out to 150 ms) and the
// low end half a beat away, each judged by the meter on its own cut; and
// the statistics those judged by kept on the result.
bool refusedByTheRatioAlone(const MixMeasures &m)
{
    const MixGridFit &f = m.gridFit;
    return m.error == AnalysisError::GridDoesNotFit && isGridHalfBeatOut(m) && f.refusals == GridRefusal::OnBeatRatio
           && f.kicksWithinReach && f.lowOnTheBeat && f.lowInBothPlaces;
}

std::string gridFitText(const MixMeasures &m)
{
    const MixGridFit &f = m.gridFit;
    return "ratio " + number(m.gridOnBeatRatio.value_or(-1.0)) + ", lookout " + number(f.kicksWithinReach.value_or(-1.0))
           + ", low end " + number(f.lowOnTheBeat.value_or(-1.0)) + " of " + number(f.lowInBothPlaces.value_or(-1.0))
           + ", refused by edge/lookout/low/ratio " + std::to_string(hasRefusal(f.refusals, GridRefusal::AtReachEdge))
           + std::to_string(hasRefusal(f.refusals, GridRefusal::KicksFurtherOut))
           + std::to_string(hasRefusal(f.refusals, GridRefusal::LowEndHalfBeatOut))
           + std::to_string(hasRefusal(f.refusals, GridRefusal::OnBeatRatio)) + "; " + std::string(errorString(m.error));
}

// Four on the floor with a hat AND a bass note on every off-beat, the
// bass as loud as the kick's body: half a beat out, the grid's beats fall
// on the hats with the bass's rise behind them, so the low end rises as
// much on the beat as half a beat away and that alone does not tell, nor
// do the kicks (attacks with the low end climbing after them: 0.59 of
// those halfway). The picture does: from 70 to 1500 Hz the kick's knock
// is on the beat and the hat's lower partial off it. Measured on its
// grid, refused half a beat out either way, at every tempo tried.
void aGridHalfABeatOutOnOffBeatBassIsRefused()
{
    for (const double bpm : {122.0, 128.0, 140.0}) {
        Recipe recipe;
        recipe.bpm = bpm;
        recipe.bassBetween = true;
        const Track track = make(recipe);
        const MixMeasures on = measured(track);
        check(on.isValid() && on.isKickSteady && on.gridOnBeatRatio && *on.gridOnBeatRatio > 1.0,
              number(bpm) + " BPM, off-beat hats and bass, on its grid: measured, on the beat ("
                  + number(on.gridOnBeatRatio.value_or(-1.0)) + "; " + std::string(errorString(on.error)) + ")");
        const double half = 30000.0 / bpm;
        for (const double ms : {half, -half}) {
            const MixMeasures out = measureMix(track.samples, track.rate, shifted(track.beats, ms));
            check(refusedByTheRatioAlone(out) && !out.kickLagMs && !out.groove,
                  number(bpm) + " BPM, off-beat hats and bass, grid " + number(ms)
                      + " ms out: refused by the on-beat ratio alone, its ratio kept (" + gridFitText(out) + ")");
        }
    }
}

// A thin kick whose body is in 70 to 150 Hz (100 Hz) on the beat, and a
// clean sub note (45 Hz) on every off-beat under the off-beat hat: the
// attack with the sub's climb behind it is what the kicks' stack takes
// for the kick, half a beat from it. The picture's 70 to 1500 Hz say the
// beat is where the kick is: measured on its grid, refused half a beat
// out.
void aSubUnderTheOffBeatHatIsNoKick()
{
    Recipe recipe;
    recipe.bodyHz = 100.0;
    recipe.bassBetween = true;
    const Track track = make(recipe);
    const MixMeasures on = measured(track);
    check(on.isValid() && on.gridOnBeatRatio && *on.gridOnBeatRatio > 1.0,
          "a thin kick and an off-beat sub, on its grid: measured (" + number(on.gridOnBeatRatio.value_or(-1.0)) + "; "
              + std::string(errorString(on.error)) + ")");
    const MixMeasures out = measureMix(track.samples, track.rate, shifted(track.beats, 240.0));
    check(refusedByTheRatioAlone(out),
          "a thin kick and an off-beat sub, half a beat out: refused by the on-beat ratio alone (" + gridFitText(out) + ")");
}

void aGridThatIsNoGridIsRefused()
{
    Recipe recipe;
    const Track track = make(recipe);
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    for (const auto &[name, value] : {std::pair<std::string, double>{"not a number", nan}, {"infinite", inf}, {"far", 1e300}}) {
        std::vector<Beat> beats = track.beats;
        beats[10].timeMs = value;
        check(measureMix(track.samples, track.rate, beats).error == AnalysisError::GridNotUsable, "a beat " + name + ": refused");
    }
    std::vector<Beat> unsorted = track.beats;
    std::swap(unsorted[20], unsorted[21]);
    check(measureMix(track.samples, track.rate, unsorted).error == AnalysisError::GridNotUsable, "beats out of order: refused");
}

bool same(const MixMeasures &a, const MixMeasures &b)
{
    return a.kickLagMs == b.kickLagMs && a.kickSpreadMs == b.kickSpreadMs && a.kickWithoutBodyShare == b.kickWithoutBodyShare
           && a.isKickSteady == b.isKickSteady && a.gridOffsetMs == b.gridOffsetMs && a.groove == b.groove
           && a.hasDownbeat == b.hasDownbeat && a.error == b.error && a.beatIntervalMs == b.beatIntervalMs
           && a.kickLowEndMs == b.kickLowEndMs && a.kickOnsetMs == b.kickOnsetMs;
}

void piecesGiveTheWhole()
{
    for (const int rate : {22050, 44100, 48000}) {
        Recipe recipe;
        recipe.rate = rate;
        recipe.bassBetween = true;
        const Track track = make(recipe);
        const MixMeasures whole = measured(track);
        MixMeter meter(rate);
        const std::span<const float> all(track.samples);
        std::size_t at = 0;
        for (const std::size_t piece : {std::size_t{1}, std::size_t{7}, std::size_t{4097}}) {
            meter.feed(all.subspan(at, piece));
            at += piece;
        }
        meter.feed(all.subspan(at));
        check(same(meter.finish(track.beats), whole), "at " + std::to_string(rate) + " Hz, pieces of 1, 7, 4097 and the rest give the whole");
        // Many pieces, so the meter lets go of audio it no longer needs
        // between them.
        MixMeter many(rate);
        for (std::size_t from = 0; from < all.size(); from += 4097) {
            many.feed(all.subspan(from, std::min<std::size_t>(4097, all.size() - from)));
        }
        check(same(many.finish(track.beats), whole), "at " + std::to_string(rate) + " Hz, pieces of 4097 give the whole");
    }
}

void everyRateGivesTheLag()
{
    Recipe recipe;
    recipe.lagMs = 47.0;
    recipe.bassBetween = true;
    const MixMeasures at44 = measured(make(recipe));
    // 37800 Hz: an unusual rate, taken (its table is 7 rows).
    for (const int rate : {32000, 48000, 96000, 192000, 37800}) {
        recipe.rate = rate;
        const MixMeasures other = measured(make(recipe));
        const std::string name = std::to_string(rate);
        check(other.isValid(), name + " Hz: measured (" + std::string(errorString(other.error)) + ")");
        check(at44.kickLagMs && other.kickLagMs && std::abs(*at44.kickLagMs - *other.kickLagMs) <= 0.5,
              "44100 and " + name + " Hz: the same lag (" + lagText(other) + ")");
        check(lowest(profileOf(at44), profileOf(other)) > 0.99, "44100 and " + name + " Hz: the same picture");
    }
}

void aRateNotTakenIsRefused()
{
    Recipe recipe;
    const Track track = make(recipe);
    // Below 22050 Hz, above 192 kHz, nothing, and 44101 Hz, whose
    // resampling table would hold 22050 rows (12 MB).
    for (const int rate : {8000, 16000, 384000, 0, -44100, 44101}) {
        check(!isMixSampleRateSupported(rate), std::to_string(rate) + " Hz: not supported, and the library says so before");
        MixMeter meter(rate);
        meter.feed(track.samples);
        check(meter.finish(track.beats).error == AnalysisError::SampleRateUnsupported, std::to_string(rate) + " Hz: refused");
        check(measureMix(track.samples, rate, track.beats).error == AnalysisError::SampleRateUnsupported,
              std::to_string(rate) + " Hz whole: refused");
    }
}

// The share of a band's picture within two steps of step `at` of each
// beat.
double near(const GrooveProfile &picture, std::size_t band, int at)
{
    double sum = 0.0;
    for (int beat = 0; beat < 4; ++beat) {
        for (int s = at - 2; s <= at + 2; ++s) {
            sum += picture[band][static_cast<std::size_t>((beat * 24 + s + 96) % 96)];
        }
    }
    return sum;
}

void aBassBetweenTheBeatsIsBetweenThem()
{
    Recipe recipe;
    recipe.bodyHz = 100.0;
    recipe.bassBetween = true;
    const MixMeasures m = measured(make(recipe));
    check(m.groove.has_value(), "a picture");
    // The note is loudest 30 ms after the off-beat, and rises before that.
    check(near(profileOf(m), 0, 12) > 0.6, "the lowest band rises between the beats (" + number(near(profileOf(m), 0, 12)) + ")");
    check(near(profileOf(m), 0, 0) < 0.15, "and not on them (" + number(near(profileOf(m), 0, 0)) + ")");
    check(near(profileOf(m), 1, 0) > 0.6, "the kick's 100 Hz body rises on the beats (" + number(near(profileOf(m), 1, 0)) + ")");
    check(near(profileOf(m), 4, 12) > 0.6, "the hats rise between the beats (" + number(near(profileOf(m), 4, 12)) + ")");
}

// The kicks of both tracks sit in the lowest band (55 Hz): their bodies
// on the beats must not count as bass that collides.
void groovesThatInterlockFitBetter()
{
    Recipe recipe;
    const MixMeasures kickOnly = measured(make(recipe));
    const GrooveFit self = grooveFit(kickOnly, kickOnly);
    check(self.swing > 0.95, "a track with itself: the same swing (" + number(self.swing) + ")");

    recipe.bpm = 124.0;
    recipe.firstBeat = 0.4;
    recipe.bassBetween = true;
    const MixMeasures withBass = measured(make(recipe));
    recipe.bpm = 126.0;
    recipe.firstBeat = 0.3;
    const MixMeasures alsoWithBass = measured(make(recipe));
    recipe.hatAt = 0.25;
    const MixMeasures otherSwing = measured(make(recipe));
    const GrooveFit interlock = grooveFit(kickOnly, withBass);
    const GrooveFit collide = grooveFit(withBass, alsoWithBass);
    const GrooveFit swingApart = grooveFit(kickOnly, otherSwing);
    check(interlock.lowApart > -0.2,
          "a kick against a kick and a bass between: the kicks do not collide (low apart " + number(interlock.lowApart) + ")");
    check(swingApart.swing < 0.9, "swing apart");
    check(collide.lowApart < -0.8, "two basses between the beats collide (low apart " + number(collide.lowApart) + ")");
    check(interlock.score > collide.score + 0.5,
          "bass between the other's kicks fits better (" + number(interlock.score) + ") than bass on the other's bass ("
              + number(collide.score) + ")");
    check(lowAwayFromTheKicks(kickOnly) < 0.15,
          "a kick alone: little low end away from the kick (" + number(lowAwayFromTheKicks(kickOnly)) + ")");
    check(lowAwayFromTheKicks(withBass) > 0.4, "a bass between: much (" + number(lowAwayFromTheKicks(withBass)) + ")");
    check(!interlock.isLowEndCompared && interlock.lowApart == 0.0, "a kick alone has no bass to compare");
    check(collide.isLowEndCompared, "two basses are compared");
    check(swingApart.swing < interlock.swing - 0.3,
          "hats on another sixteenth are another swing (" + number(swingApart.swing) + " against " + number(interlock.swing) + ")");
}

void aKnownBarStartsThePicture()
{
    Recipe recipe;
    recipe.bassBetween = true;
    Track track = make(recipe);
    // An accent on one beat in four, so the four beats of the picture
    // differ.
    for (std::size_t k = 0; k < track.beats.size(); k += 4) {
        addHat(track, track.beats[k].timeMs / 1000.0 + 0.1);
    }
    const MixMeasures unknown = measured(track);
    check(!unknown.hasDownbeat, "a grid that does not say the bar: not known");
    std::vector<Beat> barred = track.beats;
    for (std::size_t k = 0; k < barred.size(); ++k) {
        barred[k].beatInBar = static_cast<int>((k + 2) % 4) + 1;
    }
    const MixMeasures known = measureMix(track.samples, track.rate, barred);
    check(known.hasDownbeat, "a grid with every beat's place in the bar: known");
    bool turned = true;
    for (std::size_t band = 0; band < GrooveBands; ++band) {
        for (std::size_t s = 0; s < GrooveSteps; ++s) {
            turned = turned && profileOf(known)[band][(s + 48) % GrooveSteps] == profileOf(unknown)[band][s];
        }
    }
    check(turned, "the first beat, the bar's third, lies at the picture's third beat");
    check(known.kickLagMs == unknown.kickLagMs, "the bar does not change the kick");
    // Known or not, the four turns are tried: a known bar scores against
    // an unknown one as the unknown does against itself.
    check(std::abs(grooveFit(known, unknown).score - grooveFit(unknown, unknown).score) < 1e-9,
          "turns are tried whether or not a bar is known");
    std::vector<Beat> barredLater = track.beats;
    for (std::size_t k = 0; k < barredLater.size(); ++k) {
        barredLater[k].beatInBar = static_cast<int>((k + 3) % 4) + 1;
    }
    const MixMeasures knownLater = measureMix(track.samples, track.rate, barredLater);
    check(std::abs(grooveFit(known, knownLater).score - grooveFit(known, known).score) < 1e-9,
          "two known bars a beat apart: turned to fit, as unknown ones are");
}

void whatCannotBeMeasuredSaysSo()
{
    Recipe recipe;
    recipe.seconds = 25.0;
    recipe.bpm = 180.0;
    const Track tooShort = make(recipe);
    check(tooShort.beats.size() >= 64, "the short track has beats enough");
    check(measured(tooShort).error == AnalysisError::TooShort, "under 30 s: too short");

    recipe.seconds = 40.0;
    recipe.bpm = 90.0;
    const Track fewBeats = make(recipe);
    check(fewBeats.beats.size() < 64, "the slow track has under 64 beats");
    check(measured(fewBeats).error == AnalysisError::TooShort, "under 64 beats: too short");

    // Past the meter's limit, fed in pieces as a decoder gives them: a
    // limit of 40 s here, so the test holds 40 s and not half an hour.
    recipe.bpm = 125.0;
    recipe.seconds = 45.0;
    const Track long45 = make(recipe);
    MixMeter limited(long45.rate, 40.0);
    const std::span<const float> all(long45.samples);
    for (std::size_t from = 0; from < all.size(); from += 44100) {
        limited.feed(all.subspan(from, std::min<std::size_t>(44100, all.size() - from)));
    }
    check(limited.finish(long45.beats).error == AnalysisError::TooLong, "past the limit: too long");
    MixMeter enough(long45.rate, 50.0);
    enough.feed(all);
    const MixMeasures measuredWithin = enough.finish(long45.beats);
    check(measuredWithin.isValid(), "within the limit: measured (" + std::string(errorString(measuredWithin.error)) + ")");
    // Spent: nothing more is taken, and a second answer says so.
    enough.feed(all);
    check(enough.finish(long45.beats).error == AnalysisError::AlreadyFinished, "finish() twice: says so");
}

void kicksAlikeAreWithinTheTolerance()
{
    MixMeasures a;
    a.kickLagMs = 40.0;
    a.kickSpreadMs = 3.0;
    a.isKickSteady = true;
    MixMeasures b = a;
    b.kickLagMs = 44.0;
    check(areKicksAlike(a, b, 5.0), "4 ms apart, within 5");
    check(!areKicksAlike(a, b, 3.0), "4 ms apart, not within 3");
    b.isKickSteady = false;
    check(!areKicksAlike(a, b, 5.0), "an unsteady kick is alike to none");
    b.isKickSteady = true;
    b.kickLagMs.reset();
    check(!areKicksAlike(a, b, 5.0), "steady but no lag (a stored result gone wrong): alike to none");
}

// Kicks whose low end lasts: a body 65 ms after the click at 140 BPM
// (a step is 17.9 ms) rises into step 4 of the beat. Two such tracks with
// their basses in different places do not collide on their kicks, and
// one without a bass has none to compare.
void longKicksAreLeftOutWhereTheyLast()
{
    Recipe recipe;
    recipe.bpm = 140.0;
    recipe.lagMs = 65.0;
    recipe.bassBetween = true;
    recipe.bassAt = 0.5;
    const MixMeasures offBeat = measured(make(recipe));
    recipe.bassAt = 0.7;
    recipe.firstBeat = 0.4;
    const MixMeasures later = measured(make(recipe));
    recipe.bassBetween = false;
    const MixMeasures kickOnly = measured(make(recipe));
    check(kickLastStep(offBeat) >= 4 && kickLastStep(offBeat) <= 6,
          "the long kick's low end reaches step " + std::to_string(kickLastStep(offBeat)));
    const GrooveFit apart = grooveFit(offBeat, later);
    check(apart.isLowEndCompared, "two basses: compared");
    check(apart.lowApart > -0.3, "basses in different places do not collide (low apart " + number(apart.lowApart) + ")");
    check(lowAwayFromTheKicks(kickOnly) < 0.15,
          "a long kick alone reads as no bass (" + number(lowAwayFromTheKicks(kickOnly)) + ")");
    check(!grooveFit(offBeat, kickOnly).isLowEndCompared, "and is not compared");
}

// The lowest band led by a bass note rising from about 90 ms after each
// beat to its top at 125 ms, the kick's body above that band (100 Hz): no
// kick's low end but the smallest window is left out, and the note is
// bass.
void aBassLedLowBandIsBass()
{
    Recipe recipe;
    recipe.bodyHz = 100.0;
    recipe.bassBetween = true;
    recipe.bassAt = 0.095 / (60.0 / recipe.bpm);
    const MixMeasures m = measured(make(recipe));
    check(m.kickLowEndMs && *m.kickLowEndMs == 0.0,
          "not led by the kick (low end " + (m.kickLowEndMs ? number(*m.kickLowEndMs) : std::string("none")) + ")");
    check(kickLastStep(m) == 2, "the smallest window: " + std::to_string(kickLastStep(m)));
    check(lowAwayFromTheKicks(m) >= MixNoBassBelow, "the note is bass (" + number(lowAwayFromTheKicks(m)) + ")");
}

// A track whose kicks have no body to fold: where they stop rising in the
// lowest band is unknown, and the cautious window is taken.
void anUnknownKickEndIsCautious()
{
    Recipe recipe;
    recipe.body = false;
    const MixMeasures m = measured(make(recipe));
    check(!m.kickLowEndMs, "clicks without a body: no end measured");
    check(kickLastStep(m) == 11, "the cautious window: " + std::to_string(kickLastStep(m)));
}

// A kick with a long tail (falling over 150 ms) and a bass note starting
// under it: the bass is seen, the tail is not taken for kick.
void aBassUnderALongTailIsSeen()
{
    Recipe recipe;
    recipe.slowDecay = true;
    recipe.decayMs = 150.0;
    recipe.lagMs = 30.0;
    recipe.bassBetween = true;
    const MixMeasures tail = measured(make(recipe));
    recipe = Recipe{};
    recipe.bassBetween = true;
    recipe.bassAt = 0.7;
    recipe.firstBeat = 0.4;
    const MixMeasures other = measured(make(recipe));
    check(tail.kickLowEndMs.has_value(), "the tail's kick measured");
    check(lowAwayFromTheKicks(tail) >= 0.15, "the bass under the tail is bass (" + number(lowAwayFromTheKicks(tail)) + ")");
    const GrooveFit fit = grooveFit(other, tail);
    check(fit.isLowEndCompared && fit.lowApart >= 0.0,
          "compared, and apart from the other's bass (low apart " + number(fit.lowApart) + ")");
}

// The body rising in 3 ms and falling over 30, 60 or 120 ms, loudest
// 40 ms after the click, is measured 4.9, 6.7 and 12.2 ms late: the
// envelope's smoothing spreads the sudden rise, and the longer the fall
// the more of it lies after the peak. Two kicks of one lag whose bodies
// die 30 and 120 ms long read 7 ms apart, more than KickAlikeToleranceMs
// (5 ms): kicks alike are kicks of a like shape. Measuring at the steepest
// rise instead would part from the lab's lags by more than that, so the
// peak stays (mix.hpp says so).
void theFastRiseBiasByDecay()
{
    std::vector<double> lags;
    for (const double decay : {30.0, 60.0, 120.0}) {
        Recipe recipe;
        recipe.slowDecay = true;
        recipe.decayMs = decay;
        recipe.lagMs = 40.0;
        const MixMeasures m = measured(make(recipe));
        check(m.kickLagMs.has_value(), "decay " + number(decay) + ": a lag");
        lags.push_back(m.kickLagMs.value_or(0.0));
    }
    const double expected[] = {44.9, 46.7, 52.2};
    for (std::size_t i = 0; i < lags.size(); ++i) {
        check(std::abs(lags[i] - expected[i]) <= 1.0, "the bias at each decay as measured: " + number(lags[i]));
    }
}

// Soft kicks under loud hats on every sixteenth: the hats a sixteenth
// away rise far more than the kicks' clicks, and the grid is still taken.
void softKicksUnderLoudSixteenthsAreTaken()
{
    Recipe recipe;
    recipe.clickGain = 0.15;
    recipe.sixteenthHats = 0.6;
    const MixMeasures m = measured(make(recipe));
    check(m.isValid(), "soft kicks, loud sixteenths: measured (" + std::string(errorString(m.error)) + ")");
}

// Soft kicks under loud hats a 32nd after them (62.5 ms at 120 BPM,
// inside the reach): the offset is the kicks', not the hats', so the grid
// is on the beat and the picture is not moved.
void loudThirtySecondsDoNotMoveTheGrid()
{
    Recipe recipe;
    recipe.bpm = 120.0;
    recipe.clickGain = 0.15;
    recipe.hatGain = 0.6;
    recipe.hatAt = 0.125;
    const MixMeasures m = measured(make(recipe));
    check(m.isValid() && std::abs(m.gridOffsetMs) <= 2.0,
          "soft kicks, loud 32nds: the grid on the kicks (offset " + number(m.gridOffsetMs) + " ms, " + std::string(errorString(m.error)) + ")");
    recipe.hatGain = 0.0;
    const MixMeasures plain = measured(make(recipe));
    check(m.groove.has_value() && plain.groove.has_value() && bandCorrelation(profileOf(m), profileOf(plain), 0) > 0.95,
          "and the kicks' picture where it is without the hats ("
              + number(bandCorrelation(profileOf(m), profileOf(plain), 0)) + ")");
}

// The same hats a 32nd before the kicks (62.5 ms at 120 BPM, inside the
// reach): the climb that says which attacks are kicks looks 80 ms ahead,
// and there it must not credit the hats with the kick's body behind
// them, so the offset is the kicks', not the hats', and the picture is
// not moved.
void loudThirtySecondsBeforeTheBeatDoNotMoveTheGrid()
{
    Recipe recipe;
    recipe.bpm = 120.0;
    recipe.clickGain = 0.15;
    recipe.hatGain = 0.6;
    recipe.hatAt = 0.875;
    const MixMeasures m = measured(make(recipe));
    check(m.isValid() && std::abs(m.gridOffsetMs) <= 2.0,
          "soft kicks, loud 32nds before: the grid on the kicks (offset " + number(m.gridOffsetMs) + " ms, "
              + std::string(errorString(m.error)) + ")");
    recipe.hatGain = 0.0;
    const MixMeasures plain = measured(make(recipe));
    check(m.groove.has_value() && plain.groove.has_value() && bandCorrelation(profileOf(m), profileOf(plain), 0) > 0.95,
          "and the kicks' picture where it is without the hats ("
              + number(bandCorrelation(profileOf(m), profileOf(plain), 0)) + ")");
}

// The offset an MP3 decoder can put between a grid and its audio (52 ms
// measured) and a few ms more are inside the reach: the same as none.
void aDecoderOffsetIsInsideTheReach()
{
    Recipe recipe;
    const Track track = make(recipe);
    const MixMeasures on = measured(track);
    for (const double ms : {52.0, 56.0, 58.0, 59.0, 64.0, -52.0, -56.0, -58.0, -59.0, -64.0}) {
        const MixMeasures off = measureMix(track.samples, track.rate, shifted(track.beats, ms));
        check(off.isValid() && off.kickLagMs && on.kickLagMs && std::abs(*off.kickLagMs - *on.kickLagMs) <= 0.5
                  && lowest(profileOf(on), profileOf(off)) > 0.99,
              "grid " + number(ms) + " ms off: the same as on it (" + std::string(errorString(off.error)) + ")");
    }
}

// A held chord has no beat: refused as such, never blamed on the grid,
// and no kick or groove read into it.
void noBeatIsSaid()
{
    Recipe recipe;
    recipe.padOnly = true;
    const Track pad = make(recipe);
    for (const double ms : {0.0, 75.0}) {
        const MixMeasures m = measureMix(pad.samples, pad.rate, shifted(pad.beats, ms));
        check(m.error == AnalysisError::NoBeatFound && !m.kickLagMs && !m.groove,
              "a held chord, grid moved " + number(ms) + " ms: no beat found (" + std::string(errorString(m.error)) + ")");
    }
    // Where the line lies (AttacksStandOutAtLeast, 1.25): four minutes of
    // noise with faint clicks on the beats, which stand out 1.22 at a
    // gain of 0.02 and 1.27 at 0.024.
    Recipe noisy;
    noisy.padOnly = true;
    noisy.seconds = 240.0;
    noisy.padNoise = 0.5;
    noisy.padClicks = 0.02;
    check(measured(make(noisy)).error == AnalysisError::NoBeatFound, "clicks standing out just under the line: no beat");
    noisy.padClicks = 0.024;
    const MixMeasures over = measured(make(noisy));
    check(over.error != AnalysisError::NoBeatFound, "and just over it: measured (" + std::string(errorString(over.error)) + ")");
}

// An 808-like kick, whose pitch falls into the lowest band 60 ms after
// the click: its burst there tops before 105 ms, so it is read as led by
// its kick, and its low end is left out rather than read as bass.
void anEightOhEightIsAKick()
{
    Recipe recipe;
    recipe.eightOhEight = true;
    const MixMeasures m = measured(make(recipe));
    check(m.isValid() && m.kickLowEndMs && *m.kickLowEndMs > 0.0,
          "an 808: led by its kick (low end " + (m.kickLowEndMs ? number(*m.kickLowEndMs) : std::string("none")) + ")");
    check(kickLastStep(m) >= 5, "its window reaches past the click: " + std::to_string(kickLastStep(m)));
    check(lowAwayFromTheKicks(m) < MixNoBassBelow, "and it is no bass (" + number(lowAwayFromTheKicks(m)) + ")");
}

// The weak side of that test: a held chord with a slow swell and a high
// tone stands out more than the line, and is measured (a known limit;
// the results file holds it as measured).
void aSwellingChordIsStillMeasured()
{
    Recipe recipe;
    recipe.padOnly = true;
    recipe.padSwell = true;
    const MixMeasures m = measured(make(recipe));
    check(m.isValid(), "a swelling chord: measured, a known weakness (" + std::string(errorString(m.error)) + ")");
}

// The kick's window is in steps of the track's own beat: at 60 BPM a
// step is 42 ms, at 180 BPM 14 ms, so the same kick reaches fewer steps
// at the slower tempo, and at both its low end is left out whole and a
// bass between the beats is seen.
void theCutFollowsTheTempo()
{
    std::array<int, 2> lastSteps{};
    for (const double bpm : {60.0, 180.0}) {
        Recipe recipe;
        recipe.bpm = bpm;
        recipe.seconds = bpm < 100.0 ? 70.0 : 40.0;
        const MixMeasures kickOnly = measured(make(recipe));
        recipe.bassBetween = true;
        const MixMeasures withBass = measured(make(recipe));
        check(kickOnly.isValid() && kickOnly.kickLowEndMs,
              "at " + number(bpm) + " BPM: measured (" + std::string(errorString(kickOnly.error)) + ")");
        check(lowAwayFromTheKicks(kickOnly) < MixNoBassBelow,
              "at " + number(bpm) + " BPM a kick alone is no bass (" + number(lowAwayFromTheKicks(kickOnly)) + ")");
        check(lowAwayFromTheKicks(withBass) >= MixNoBassBelow,
              "at " + number(bpm) + " BPM a bass between is bass (" + number(lowAwayFromTheKicks(withBass)) + ")");
        lastSteps[bpm < 100.0 ? 0 : 1] = kickLastStep(kickOnly);
    }
    check(lastSteps[0] < lastSteps[1],
          "fewer steps at 60 BPM (" + std::to_string(lastSteps[0]) + ") than at 180 (" + std::to_string(lastSteps[1]) + ")");
}

// A kick whose body is under 45 Hz: its lag is read, and its low end is
// left out as a higher kick's is.
void aDeepKickIsAKick()
{
    Recipe recipe;
    recipe.bodyHz = 40.0;
    const MixMeasures m = measured(make(recipe));
    check(m.kickLagMs && std::abs(*m.kickLagMs - recipe.lagMs) <= 6.0,
          "a 40 Hz body: its lag (" + (m.kickLagMs ? number(*m.kickLagMs) : std::string("none")) + ")");
    check(m.kickLowEndMs && *m.kickLowEndMs > 0.0, "a 40 Hz body leads the lowest band");
    check(lowAwayFromTheKicks(m) < MixNoBassBelow, "and is no bass (" + number(lowAwayFromTheKicks(m)) + ")");
}

// The onset is where the body is halfway up: before its peak, and the
// same for kicks of one start whatever their decay.
void theOnsetIsBeforeThePeak()
{
    Recipe recipe;
    recipe.slowDecay = true;
    recipe.decayMs = 30.0;
    const MixMeasures fast = measured(make(recipe));
    recipe.decayMs = 120.0;
    const MixMeasures slow = measured(make(recipe));
    check(fast.kickOnsetMs && slow.kickOnsetMs && fast.kickLagMs && slow.kickLagMs, "onsets measured");
    if (fast.kickOnsetMs && slow.kickOnsetMs && fast.kickLagMs && slow.kickLagMs) {
        check(*fast.kickOnsetMs < *fast.kickLagMs && *slow.kickOnsetMs < *slow.kickLagMs,
              "the onset is before the peak (" + number(*fast.kickOnsetMs) + " and " + number(*fast.kickLagMs) + ")");
        check(std::abs(*fast.kickOnsetMs - *slow.kickOnsetMs) < std::abs(*fast.kickLagMs - *slow.kickLagMs),
              "the onset moves less with the decay than the peak (" + number(*fast.kickOnsetMs) + " "
                  + number(*slow.kickOnsetMs) + " against " + number(*fast.kickLagMs) + " " + number(*slow.kickLagMs)
                  + ")");
    }
}

// Swing is the hats', not the kick's click: hats on another place in
// the beat are another swing although the kicks, loud clicks, are the
// same.
void swingIsNotTheClick()
{
    Recipe recipe;
    recipe.clickGain = 2.0;
    const MixMeasures offBeat = measured(make(recipe));
    recipe.hatAt = 0.25;
    recipe.firstBeat = 0.4;
    const MixMeasures sixteenth = measured(make(recipe));
    const GrooveFit apart = grooveFit(offBeat, sixteenth);
    check(apart.swing < 0.3, "the same kicks, hats apart: little swing in common (" + number(apart.swing) + ")");
    check(grooveFit(offBeat, offBeat).swing > 0.95, "a track with itself: the same swing");
}

// Kicks and bass with nothing in the upper bands but the click: no swing
// of their own to compare, so no score, however the click's smear
// correlates; a track with hats against it is not compared either.
void noSwingIsNoScore()
{
    Recipe recipe;
    recipe.hats = false;
    recipe.bassBetween = true;
    const MixMeasures bare = measured(make(recipe));
    recipe.firstBeat = 0.4;
    recipe.clickGain = 2.0;
    const MixMeasures loudClick = measured(make(recipe));
    const GrooveFit fit = grooveFit(bare, loudClick);
    check(fit.isCompared && !fit.isSwingCompared && fit.score == 0.0 && fit.swing == 0.0,
          "no upper bands of their own: swing not compared, no score (share " + number(fit.swingShareFirst) + ")");
    Recipe withHats;
    const MixMeasures hats = measured(make(withHats));
    check(!grooveFit(hats, bare).isSwingCompared, "nor against a track with hats");
    check(grooveFit(hats, hats).isSwingCompared && hats.groove.has_value(), "two with hats: compared");
}

// A fit with a refused or silent result is no fit: flagged, and all 0.
void aFitWithNothingSaysSo()
{
    Recipe recipe;
    const MixMeasures house = measured(make(recipe));
    const MixMeasures nothing = measureMix(std::vector<float>(44100 * 40, 0.0f), 44100, make(recipe).beats);
    const GrooveFit none = grooveFit(house, nothing);
    check(!none.isCompared && none.score == 0.0 && none.swing == 0.0 && !none.isLowEndCompared, "nothing to compare: says so");
    check(grooveFit(house, house).isCompared, "two pictures: compared");
}

// Samples near a float's largest are held, so nothing overflows; a
// window from a value edited by hand stays in range.
void hugeValuesStayInRange()
{
    Recipe recipe;
    Track track = make(recipe);
    // Runs of the largest either way: the resampler's ripple at each
    // step from one to the other would pass it.
    for (std::size_t i = 0; i < track.samples.size(); ++i) {
        if (i % 44100 < 2000) {
            track.samples[i] = (i / 200) % 2 == 0 ? std::numeric_limits<float>::max() : -std::numeric_limits<float>::max();
        }
    }
    const MixMeasures m = measured(track);
    bool finite = std::isfinite(m.gridOffsetMs) && std::isfinite(m.kickWithoutBodyShare);
    for (const auto &row : profileOf(m)) {
        for (const float value : row) {
            finite = finite && std::isfinite(value);
        }
    }
    check(finite && (!m.kickLagMs || std::isfinite(*m.kickLagMs)), "samples near a float's largest: all finite");
    check(m.isValid() && m.groove.has_value(), "and measured as audio (" + std::string(errorString(m.error)) + ")");
    MixMeasures edited = measured(make(recipe));
    edited.kickLowEndMs = 1.0e300;
    check(kickLastStep(edited) == 11, "a low end past any beat: the latest window");
    edited.kickLowEndMs = std::numeric_limits<double>::quiet_NaN();
    check(kickLastStep(edited) == 11, "a low end that is no number: the latest window");
    edited.kickLowEndMs = -1.0e300;
    check(kickLastStep(edited) == 11, "a low end before the beat: the latest window");
    edited.kickLowEndMs = -std::numeric_limits<double>::infinity();
    check(kickLastStep(edited) == 11, "and one of no size before it: the same");
    edited.kickLowEndMs = std::numeric_limits<double>::infinity();
    check(kickLastStep(edited) == 11, "one of no size after it: the latest");
    // A window asked of the picture alone is held to the same range: 0
    // and 1 leave out what 2 does.
    MixMeasures bass = measured(make([] {
        Recipe r;
        r.bassBetween = true;
        return r;
    }()));
    check(grooveFit(profileOf(bass), profileOf(bass), 0).bassShareFirst == grooveFit(profileOf(bass), profileOf(bass), 2).bassShareFirst
              && grooveFit(profileOf(bass), profileOf(bass), 99).bassShareFirst == grooveFit(profileOf(bass), profileOf(bass), 11).bassShareFirst,
          "a window asked out of range is held to 2 to 11");
}

// A sub ducked by every kick and swelling back after it, on both tracks:
// their basses rise in the same place, and that is read as colliding, not
// as no bass, nor left out with the kick.
void duckedSubsCollide()
{
    Recipe recipe;
    Track one = make(recipe);
    recipe.bpm = 126.0;
    recipe.firstBeat = 0.4;
    Track two = make(recipe);
    for (Track *track : {&one, &two}) {
        const std::vector<Beat> beats = track->beats;
        add(*track, 0.0, static_cast<double>(track->samples.size()) / track->rate, [beats](double t) {
            // The level since the last beat: down at the kick, back over
            // 120 ms.
            double since = 1.0;
            for (const Beat &b : beats) {
                if (b.timeMs / 1000.0 <= t) {
                    since = t - b.timeMs / 1000.0;
                }
            }
            return 0.5 * (1.0 - std::exp(-since / 0.06)) * std::sin(2.0 * std::numbers::pi * 40.0 * t);
        });
    }
    const MixMeasures a = measured(one);
    const MixMeasures b = measured(two);
    check(lowAwayFromTheKicks(a) >= MixNoBassBelow, "the swelling sub is bass (" + number(lowAwayFromTheKicks(a)) + ")");
    const GrooveFit fit = grooveFit(a, b);
    check(fit.isLowEndCompared && fit.lowApart <= -0.5,
          "two ducked subs: compared and together (low apart " + number(fit.lowApart) + ")");
}

// A steady low drone under the clicks: its level at every attack is
// already as high as anywhere after, so nothing rises to a body there.
void aDroneIsNoBody()
{
    Recipe recipe;
    recipe.body = false;
    Track track = make(recipe);
    add(track, 0.0, recipe.seconds, [](double t) { return 0.5 * std::sin(2.0 * std::numbers::pi * 50.0 * t); });
    const MixMeasures m = measured(track);
    check(m.kickWithoutBodyShare > 0.8, "a drone: no body on most kicks (" + number(m.kickWithoutBodyShare) + ")");
    check(!m.isKickSteady, "and no steady kick");
}

void samplesThatAreNoNumberAreSilence()
{
    Recipe recipe;
    Track clean = make(recipe);
    Track spoilt = clean;
    for (std::size_t i = 1000; i < spoilt.samples.size(); i += 44100) {
        spoilt.samples[i] = std::numeric_limits<float>::quiet_NaN();
        spoilt.samples[i + 1] = std::numeric_limits<float>::infinity();
        spoilt.samples[i + 2] = -std::numeric_limits<float>::infinity();
        clean.samples[i] = clean.samples[i + 1] = clean.samples[i + 2] = 0.0f;
    }
    check(same(measured(spoilt), measured(clean)), "a sample that is no number counts as silence");
}

// A whole track over the limit is refused before a sample of it is read:
// the buffer below is never touched, so it costs nothing.
void aWholeTrackTooLongIsRefusedAtOnce()
{
    const std::size_t count = static_cast<std::size_t>(MixLongestSeconds + 1.0) * MixWorkingSampleRateHz;
#if defined(__linux__)
    struct rusage before {};
    getrusage(RUSAGE_SELF, &before);
#endif
    const std::unique_ptr<float[]> untouched(new float[count]);
    std::vector<Beat> beats{{0.0, 0}};
    const auto started = std::chrono::steady_clock::now();
    const MixMeasures m = measureMix(std::span<const float>(untouched.get(), count), MixWorkingSampleRateHz, beats);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    check(m.error == AnalysisError::TooLong && seconds < 0.5, "over half an hour whole: refused at once (" + number(seconds) + " s)");
#if defined(__linux__)
    // Nothing of it held either: the process grew by far less than the
    // 159 MB it is (kB on Linux).
    struct rusage after {};
    getrusage(RUSAGE_SELF, &after);
    check(after.ru_maxrss - before.ru_maxrss < 50 * 1024,
          "and nothing of it held (" + std::to_string(after.ru_maxrss - before.ru_maxrss) + " kB more at most)");
#endif
}

// The linked library says which revision made its measures, and a
// result carries it: a caller compares a stored result with that, not
// with the number in the header it was built with.
void theLinkedRevisionIsSaid()
{
    check(mixRevision() == MixRevision, "mixRevision() is the MixRevision the library was built with");
    Recipe recipe;
    const Track track = make(recipe);
    check(measureMix(track.samples, track.rate, track.beats).revision == mixRevision(), "a result carries mixRevision()");
}

void aMeterIsSafeToMisuse()
{
    MixMeter meter(44100);
    MixMeter moved = std::move(meter);
    const std::vector<float> some(1000, 0.1f);
    meter.feed(some);
    check(meter.finish({}).error == AnalysisError::AlreadyFinished, "a meter moved from: says it is spent");
    // A limit that is no number, or none, is the longest.
    for (const double limit : {std::numeric_limits<double>::quiet_NaN(), -1.0, 0.0}) {
        Recipe recipe;
        const Track track = make(recipe);
        MixMeter limited(track.rate, limit);
        limited.feed(track.samples);
        check(limited.finish(track.beats).isValid(), "a limit of " + number(limit) + " is no limit of nothing");
    }
}

// ------------------------------------------------------- written results

// The cases whose results are written down: one line each, every number
// to 5 decimals, the groove's 480 values last.
std::vector<std::pair<std::string, MixMeasures>> resultsNow()
{
    std::vector<std::pair<std::string, MixMeasures>> now;
    Recipe recipe;
    now.emplace_back("house", measured(make(recipe)));
    recipe.rate = 48000;
    recipe.bassBetween = true;
    recipe.bodyHz = 100.0;
    recipe.lagMs = 28.0;
    now.emplace_back("bass-between-48k", measured(make(recipe)));
    recipe = Recipe{};
    recipe.slowDecay = true;
    recipe.lagMs = 55.0;
    recipe.bpm = 118.0;
    recipe.endBpm = 130.0;
    now.emplace_back("slow-body-tempo-change", measured(make(recipe)));
    recipe = Recipe{};
    recipe.body = false;
    recipe.fallingSub = true;
    now.emplace_back("falling-sub", measured(make(recipe)));
    recipe = Recipe{};
    recipe.bpm = 140.0;
    recipe.lagMs = 65.0;
    recipe.bassBetween = true;
    now.emplace_back("long-kick-140", measured(make(recipe)));
    // Refusals, so a threshold moving across one of them is seen.
    recipe = Recipe{};
    const Track house = make(recipe);
    now.emplace_back("refused-grid-75ms", measureMix(house.samples, house.rate, shifted(house.beats, 75.0)));
    now.emplace_back("refused-half-beat", measureMix(house.samples, house.rate, shifted(house.beats, 240.0)));
    recipe.bassBetween = true;
    const Track offBeatBass = make(recipe);
    now.emplace_back("refused-half-beat-off-beat-bass",
                     measureMix(offBeatBass.samples, offBeatBass.rate, shifted(offBeatBass.beats, 240.0)));
    recipe = Recipe{};
    recipe.padOnly = true;
    now.emplace_back("refused-no-beat", measured(make(recipe)));
    // Measured though it has no beat: the no-beat test's known weakness.
    recipe.padSwell = true;
    now.emplace_back("measured-swelling-chord-weakness", measured(make(recipe)));
    recipe = Recipe{};
    recipe.clickGain = 0.15;
    recipe.sixteenthHats = 0.6;
    now.emplace_back("soft-kick-loud-sixteenths", measured(make(recipe)));
    recipe = Recipe{};
    recipe.bpm = 120.0;
    recipe.clickGain = 0.15;
    recipe.hatGain = 0.6;
    recipe.hatAt = 0.125;
    now.emplace_back("soft-kick-loud-32nds", measured(make(recipe)));
    recipe.hatAt = 0.875;
    now.emplace_back("soft-kick-loud-32nds-before", measured(make(recipe)));
    recipe = Recipe{};
    recipe.eightOhEight = true;
    now.emplace_back("eight-oh-eight", measured(make(recipe)));
    return now;
}

std::string lineFor(const std::string &name, const MixMeasures &m)
{
    std::ostringstream out;
    out << std::setprecision(9);
    out << name << " error=" << (m.isValid() ? "-" : errorString(m.error)) << " lag=";
    if (m.kickLagMs) {
        out << *m.kickLagMs << " spread=" << *m.kickSpreadMs;
    } else {
        out << "- spread=-";
    }
    out << " noBody=" << m.kickWithoutBodyShare << " steady=" << m.isKickSteady << " offset=" << m.gridOffsetMs
        << " beat=" << m.beatIntervalMs << " lowEnd=" << (m.kickLowEndMs ? *m.kickLowEndMs : -1.0)
        << " onset=" << (m.kickOnsetMs ? *m.kickOnsetMs : -1.0)
        << " onBeat=" << (m.gridOnBeatRatio ? *m.gridOnBeatRatio : -1.0) << " groove=" << m.groove.has_value();
    for (const auto &band : profileOf(m)) {
        for (const float value : band) {
            out << ' ' << value;
        }
    }
    return out.str();
}

struct Written
{
    int revision = -1;
    std::map<std::string, std::string> lines;
};

Written readResults(const std::string &path)
{
    Written written;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        if (line.rfind("revision mix ", 0) == 0) {
            written.revision = std::stoi(line.substr(13));
            continue;
        }
        written.lines[line.substr(0, line.find(' '))] = line;
    }
    return written;
}

// Whether two lines say the same, each number within a millionth of
// itself (and 1e-9 near 0): a little room for another compiler's
// arithmetic, far less than any value the groove holds.
bool sameLine(const std::string &a, const std::string &b)
{
    std::istringstream x(a);
    std::istringstream y(b);
    std::string p;
    std::string q;
    while (true) {
        const bool more = static_cast<bool>(x >> p);
        if (more != static_cast<bool>(y >> q)) {
            return false;
        }
        if (!more) {
            return true;
        }
        const auto value = [](const std::string &word) {
            const std::size_t at = word.find('=');
            return word.substr(at == std::string::npos ? 0 : at + 1);
        };
        const std::string vp = value(p);
        const std::string vq = value(q);
        char *endP = nullptr;
        char *endQ = nullptr;
        const double dp = std::strtod(vp.c_str(), &endP);
        const double dq = std::strtod(vq.c_str(), &endQ);
        const bool numbers = !vp.empty() && !vq.empty() && *endP == '\0' && *endQ == '\0';
        // Words are the same as written; numbers within the room, never
        // where one is no number or of no size (the same text or not).
        if (!numbers) {
            if (p != q) {
                return false;
            }
            continue;
        }
        if (p.substr(0, p.size() - vp.size()) != q.substr(0, q.size() - vq.size()) || !std::isfinite(dp)
            || !std::isfinite(dq) || !(std::abs(dp - dq) <= std::max(1e-9, 1e-6 * std::max(std::abs(dp), std::abs(dq))))) {
            return false;
        }
    }
}

std::vector<std::string> changes(const std::vector<std::pair<std::string, MixMeasures>> &now, const Written &written)
{
    std::vector<std::string> changed;
    for (const auto &[name, m] : now) {
        const auto found = written.lines.find(name);
        if (found == written.lines.end() || !sameLine(found->second, lineFor(name, m))) {
            changed.push_back(name);
        }
    }
    return changed;
}

// A value that is no number, or none at all, is never the same as one.
void sameLineRefusesWhatIsNoNumber()
{
    check(sameLine("a x=1.5 y=2", "a x=1.5000001 y=2"), "within a millionth: the same");
    check(!sameLine("a x=nan", "a x=nan"), "no number is not the same as no number");
    check(!sameLine("a x=1", "a x=nan") && !sameLine("a x=nan", "a x=1"), "a number is not no number");
    check(!sameLine("a x=inf", "a x=inf") && !sameLine("a x=1", "a x=inf"), "nor is a value of no size");
}

void checkResults(const std::string &path)
{
    sameLineRefusesWhatIsNoNumber();
    const Written written = readResults(path);
    if (written.revision < 0) {
        check(false, path + ": no results written (musicanalyze_mix_test --write " + path + ")");
        return;
    }
    const auto changed = changes(resultsNow(), written);
    if (written.revision != MixRevision) {
        check(false, "MixRevision is " + std::to_string(MixRevision) + ", the results were written under "
                         + std::to_string(written.revision) + ": write them again (--write)");
        return;
    }
    for (const std::string &name : changed) {
        check(false, name + ": the result changed and MixRevision did not: raise it (mix.hpp), then --write");
    }
}

int writeResults(const std::string &path)
{
    const auto now = resultsNow();
    const Written written = readResults(path);
    if (written.revision == MixRevision) {
        const auto changed = changes(now, written);
        if (!changed.empty()) {
            std::cerr << "refused: " << changed.front() << " changed under the same MixRevision (" << MixRevision
                      << "); raise it first\n";
            return 1;
        }
    }
    std::ofstream out(path);
    out << "# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>\n"
           "# SPDX-License-Identifier: CC0-1.0\n"
           "#\n"
           "# The mix measures of the audio musicanalyze_mix_test makes, under the revision\n"
           "# below (include/musicanalyze/experimental/mix.hpp). Written by musicanalyze_mix_test --write.\n"
        << "revision mix " << MixRevision << "\n";
    for (const auto &[name, m] : now) {
        out << lineFor(name, m) << "\n";
    }
    return out ? 0 : 1;
}

}  // namespace

int main(int argc, char **argv)
{
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    if (arguments.size() == 2 && arguments[0] == "--write") {
        return writeResults(arguments[1]);
    }
    if (arguments.size() != 1 || arguments[0].rfind("--", 0) == 0) {
        std::cerr << "usage: musicanalyze_mix_test <mix_results.txt> | --write <mix_results.txt>\n";
        return 2;
    }
    theLagIsTheBodyAfterTheClick();
    aSlowlyDyingBodyIsMeasuredLate();
    aFallingLowNoteIsNoKick();
    clicksAloneAreNoKick();
    silenceIsNothing();
    aChangingTempoIsFollowed();
    theGridMayBeOffTheAttacks();
    aGridThatDoesNotFitIsRefused();
    aGridHalfABeatOutOnOffBeatBassIsRefused();
    aSubUnderTheOffBeatHatIsNoKick();
    aGridThatIsNoGridIsRefused();
    piecesGiveTheWhole();
    everyRateGivesTheLag();
    aRateNotTakenIsRefused();
    aBassBetweenTheBeatsIsBetweenThem();
    groovesThatInterlockFitBetter();
    aKnownBarStartsThePicture();
    whatCannotBeMeasuredSaysSo();
    kicksAlikeAreWithinTheTolerance();
    longKicksAreLeftOutWhereTheyLast();
    aBassUnderALongTailIsSeen();
    aBassLedLowBandIsBass();
    anUnknownKickEndIsCautious();
    theFastRiseBiasByDecay();
    softKicksUnderLoudSixteenthsAreTaken();
    loudThirtySecondsDoNotMoveTheGrid();
    loudThirtySecondsBeforeTheBeatDoNotMoveTheGrid();
    aDecoderOffsetIsInsideTheReach();
    noBeatIsSaid();
    aSwellingChordIsStillMeasured();
    anEightOhEightIsAKick();
    theCutFollowsTheTempo();
    aDeepKickIsAKick();
    theOnsetIsBeforeThePeak();
    swingIsNotTheClick();
    aFitWithNothingSaysSo();
    noSwingIsNoScore();
    hugeValuesStayInRange();
    duckedSubsCollide();
    aDroneIsNoBody();
    samplesThatAreNoNumberAreSilence();
    aWholeTrackTooLongIsRefusedAtOnce();
    aMeterIsSafeToMisuse();
    theLinkedRevisionIsSaid();
    refusalsAreFlags();
    checkResults(arguments[0]);
    if (failures != 0) {
        std::cerr << failures << " failed\n";
        return 1;
    }
    std::cout << "musicanalyze mix (revision " << MixRevision << "): all passed\n";
    return 0;
}
