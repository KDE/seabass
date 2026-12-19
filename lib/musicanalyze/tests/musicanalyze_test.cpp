// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// The library's own test, with nothing but the library and audio made
// here: the interface (the one call gives what the parts give, pieces
// give what the whole gives, what cannot be analyzed says so), and the
// results on that audio against tests/results.txt, which is what ties a
// result to its revision (version.hpp): a result that has changed under
// a revision that has not fails here.
//
//   musicanalyze_test <results.txt>           check
//   musicanalyze_test --write <results.txt>   write the file again, which
//                                             is refused for a part whose
//                                             results changed and whose
//                                             revision did not
//
// (Where it is the audio made here that was changed and not the library,
// remove the file and write it anew.)

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <numbers>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "musicanalyze/analysis.hpp"
#include "musicanalyze/experimental/mix.hpp"
#include "musicanalyze/version.hpp"

namespace
{

using namespace musicanalyze;

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

// ---------------------------------------------------------------- audio

// Noise that is the same on every machine: the standard library's
// distributions are not.
class Noise
{
public:
    explicit Noise(std::uint32_t seed) : m_state(seed) {}
    double next()
    {
        m_state = m_state * 1664525u + 1013904223u;
        return static_cast<double>(static_cast<std::int32_t>(m_state)) / 2147483648.0;
    }

private:
    std::uint32_t m_state;
};

struct Audio
{
    std::vector<float> samples;
    int rate = 0;
};

Audio silence(int rate, double seconds)
{
    return Audio{std::vector<float>(static_cast<std::size_t>(seconds * rate), 0.0f), rate};
}

// A kick drum: a tone falling from 140 to 50 Hz, gone in a fifth of a
// second.
void addKick(Audio &audio, double atSeconds, double gain)
{
    const auto start = static_cast<std::size_t>(atSeconds * audio.rate);
    const auto length = static_cast<std::size_t>(0.2 * audio.rate);
    double phase = 0.0;
    for (std::size_t i = 0; i < length && start + i < audio.samples.size(); ++i) {
        const double t = static_cast<double>(i) / audio.rate;
        phase += 2.0 * std::numbers::pi * (50.0 + 90.0 * std::exp(-t / 0.03)) / audio.rate;
        audio.samples[start + i] += static_cast<float>(gain * std::sin(phase) * std::exp(-t / 0.06));
    }
}

// A burst of noise: bright (a hat) or with a body at 190 Hz (a snare).
void addBurst(Audio &audio, double atSeconds, double gain, double seconds, bool body, Noise &noise)
{
    const auto start = static_cast<std::size_t>(atSeconds * audio.rate);
    const auto length = static_cast<std::size_t>(seconds * audio.rate);
    double before = 0.0;
    for (std::size_t i = 0; i < length && start + i < audio.samples.size(); ++i) {
        const double t = static_cast<double>(i) / audio.rate;
        const double now = noise.next();
        double value = body ? 0.6 * now + 0.6 * std::sin(2.0 * std::numbers::pi * 190.0 * t) : (now - before) / 2.0;
        before = now;
        value *= std::exp(-t / (seconds / 4.0));
        audio.samples[start + i] += static_cast<float>(gain * value);
    }
}

// A kick on every beat and a hat between the beats.
Audio house(int rate, double bpm, double seconds, double firstBeat)
{
    Audio audio = silence(rate, seconds);
    Noise noise(1);
    const double beat = 60.0 / bpm;
    for (double at = firstBeat; at < seconds - 0.5; at += beat) {
        addKick(audio, at, 0.7);
        addBurst(audio, at + beat / 2.0, 0.15, 0.05, false, noise);
    }
    return audio;
}

// A click: a millisecond of a tone, swelling and fading. At 8 kHz it is
// above the bands the onset function is made of (the highest ends at
// 5 kHz and lets a fortieth of it through), so that it has next to no
// say in where the beats are looked for, and at the top of the band a
// grid is set on its hits by.
void addClick(Audio &audio, double atSeconds, double gain, double hz = 8000.0)
{
    const auto start = static_cast<std::size_t>(atSeconds * audio.rate);
    const auto length = static_cast<std::size_t>(0.001 * audio.rate);
    for (std::size_t i = 0; i < length && start + i < audio.samples.size(); ++i) {
        const double t = static_cast<double>(i) / audio.rate;
        const double swell = 0.5 - 0.5 * std::cos(2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(length));
        audio.samples[start + i] += static_cast<float>(gain * swell * std::sin(2.0 * std::numbers::pi * hz * t));
    }
}

// house() with a click on every kick, `clickAfterMs` after the kick
// begins; with `scatterMs`, each click up to that much earlier or later
// than that, differently at every beat. The clicks stop at
// `clicksUntil` seconds, and are tones at `hz`.
Audio clicking(int rate, double bpm, double seconds, double firstBeat, double clickAfterMs, double scatterMs,
               double clicksUntil = 1e9, double hz = 8000.0)
{
    Audio audio = house(rate, bpm, seconds, firstBeat);
    Noise noise(4);
    const double beat = 60.0 / bpm;
    for (double at = firstBeat; at < seconds - 0.5 && at < clicksUntil; at += beat) {
        addClick(audio, at + (clickAfterMs + scatterMs * noise.next()) / 1000.0, 0.25, hz);
    }
    return audio;
}

// A kick and a snare taking turns, a hat on every beat between: the
// rhythm that can be counted at the tempo or at its half.
Audio kickAndSnare(int rate, double bpm, double seconds, double firstBeat)
{
    Audio audio = silence(rate, seconds);
    Noise noise(2);
    const double beat = 60.0 / bpm;
    int count = 0;
    for (double at = firstBeat; at < seconds - 0.5; at += beat, ++count) {
        if (count % 2 == 0) {
            addKick(audio, at, 0.7);
        } else {
            addBurst(audio, at, 0.45, 0.12, true, noise);
        }
        addBurst(audio, at + beat / 2.0, 0.1, 0.04, false, noise);
    }
    return audio;
}

// A kick on every beat of a tempo that climbs evenly from one to the
// other: what a straight grid cannot follow. With `clickAfterMs`, a
// click that long after every kick begins.
Audio climbing(int rate, double fromBpm, double toBpm, double seconds, double firstBeat, std::optional<double> clickAfterMs = std::nullopt)
{
    Audio audio = silence(rate, seconds);
    Noise noise(3);
    for (double at = firstBeat; at < seconds - 0.5;) {
        const double bpm = fromBpm + (toBpm - fromBpm) * at / seconds;
        addKick(audio, at, 0.7);
        if (clickAfterMs) {
            addClick(audio, at + *clickAfterMs / 1000.0, 0.25);
        }
        addBurst(audio, at + 30.0 / bpm, 0.15, 0.05, false, noise);
        at += 60.0 / bpm;
    }
    return audio;
}

// A passage as a band plays it: a soft kick on every beat of a tempo that
// swings by 2 percent either way, every kick up to 12 ms early or late,
// a hat between them up to 12 ms off its kick, and under louder hits
// (two a second) that keep no time at all. `beats` gets the moments of
// the kicks, in ms.
Audio looselyPlayed(int rate, double seconds, std::vector<double> &beats)
{
    Audio audio = silence(rate, seconds);
    Noise early(7);
    Noise sound(8);
    for (double at = 0.4; at < seconds - 0.6;) {
        const double bpm = 104.0 * (1.0 + 0.02 * std::sin(2.0 * std::numbers::pi * at / 23.0));
        const double hit = at + 0.012 * early.next();
        beats.push_back(hit * 1000.0);
        addKick(audio, hit, 0.35);
        addBurst(audio, hit + 30.0 / bpm + 0.012 * early.next(), 0.175, 0.05, false, sound);
        at += 60.0 / bpm;
    }
    Noise where(9);
    for (int i = 0; i < static_cast<int>(2.0 * seconds); ++i) {
        addBurst(audio, 0.5 * (where.next() + 1.0) * (seconds - 1.0), 0.6, 0.12, true, sound);
    }
    return audio;
}

// Machine drums at 126 BPM (a kick on every beat, a hat between) with a
// second line of hits beside them that a hand plays on a clock of its
// own: 3 ms a beat slower than the drums, every hit up to 10 ms early or
// late. After a minute a passage of two minutes with no beat in it, only
// a held tone; then the drums and the second line again for 40 s, the
// kicks exactly where the beat would be; and to the end the drums alone
// and half a percent slower, so that no straight grid is the track's.
// `kicks` gets the moments of the kicks before the passage and in the
// 40 s after it, `leftOut` those of the beats the passage has no kick
// on, in ms.
Audio drumsAcrossAPassage(int rate, std::uint32_t seed, std::vector<double> &kicks, std::vector<double> &leftOut)
{
    constexpr double Drums = 60.0;
    constexpr double Passage = 120.0;
    constexpr double DrumsAgain = 40.0;
    constexpr double Slower = 60.0;
    const double seconds = Drums + Passage + DrumsAgain + Slower;
    Audio audio = silence(rate, seconds);
    Noise sound(1);
    const double beat = 60.0 / 126.0;
    double at = 0.3;
    for (; at < Drums + Passage + DrumsAgain - 0.3; at += beat) {
        if (at >= Drums && at < Drums + Passage) {
            leftOut.push_back(at * 1000.0);
            continue;
        }
        kicks.push_back(at * 1000.0);
        addKick(audio, at, 0.7);
        addBurst(audio, at + beat / 2.0, 0.15, 0.05, false, sound);
    }
    for (const double slowerBeat = 60.0 / 125.37; at < seconds - 0.6; at += slowerBeat) {
        addKick(audio, at, 0.7);
        addBurst(audio, at + slowerBeat / 2.0, 0.15, 0.05, false, sound);
    }
    for (auto i = static_cast<std::size_t>(Drums * rate); i < static_cast<std::size_t>((Drums + Passage) * rate); ++i) {
        audio.samples[i] += static_cast<float>(0.1 * std::sin(2.0 * std::numbers::pi * 220.0 * static_cast<double>(i) / rate));
    }
    Noise hand(12);
    Noise when(seed + 100);
    for (double hit = 0.45; hit < Drums + Passage + DrumsAgain - 0.3; hit += 0.4792) {
        if (hit < Drums - 0.2 || hit >= Drums + Passage) {
            addBurst(audio, hit + 0.010 * when.next(), 0.5, 0.04, true, hand);
        }
    }
    return audio;
}

// A stretch of a track's tempo: so many seconds, the tempo moving evenly
// from one to the other.
struct Stretch
{
    double seconds = 0.0;
    double fromBpm = 0.0;
    double toBpm = 0.0;
};

// A track by its tempo map: a kick on every beat (the first of four
// louder), a clap on the second and the fourth, a hat between the beats,
// the beats where the tempo of each stretch puts them, the count going
// on across a jump. `kicks` gets their moments in ms.
Audio byTempoMap(int rate, const std::vector<Stretch> &map, std::vector<double> &kicks)
{
    double seconds = 0.5;
    for (const Stretch &stretch : map) {
        seconds += stretch.seconds;
    }
    // The beats, by adding up the tempo a millisecond at a time.
    std::vector<double> beats;
    double from = 0.0;
    double counted = 1.0;
    for (const Stretch &stretch : map) {
        const auto steps = static_cast<std::size_t>(stretch.seconds * 1000.0);
        for (std::size_t i = 0; i < steps; ++i) {
            const double bpm = stretch.fromBpm + (stretch.toBpm - stretch.fromBpm) * static_cast<double>(i) / static_cast<double>(steps);
            const double next = counted + bpm / 60000.0;
            if (std::floor(next) > std::floor(counted)) {
                beats.push_back(from + (static_cast<double>(i) + (std::floor(next) - counted) / (next - counted)) / 1000.0);
            }
            counted = next;
        }
        from += stretch.seconds;
    }
    Audio audio = silence(rate, seconds);
    Noise noise(6);
    for (std::size_t n = 0; n < beats.size(); ++n) {
        addKick(audio, beats[n], n % 4 == 0 ? 0.7 : 0.56);
        if (n % 4 == 1 || n % 4 == 3) {
            addBurst(audio, beats[n], 0.3, 0.12, true, noise);
        }
        if (n + 1 < beats.size()) {
            addBurst(audio, (beats[n] + beats[n + 1]) / 2.0, 0.15, 0.05, false, noise);
        }
        kicks.push_back(beats[n] * 1000.0);
    }
    return audio;
}

// A drum machine whose loudest hits lie between the beats for a third of
// the track: a kick on every beat, and in one stretch of 32 beats in
// three a snare on the off-beat. Over the last `outro` of the track (a
// share of its length) the kicks are gone and the snare goes on alone.
// Its tempo never moves. `kicks` gets where the kicks are, in ms.
Audio snareBetweenTheBeats(int rate, double bpm, double seconds, double firstBeat, double snareGain, double outro, std::uint32_t seed,
                           std::vector<double> &kicks)
{
    Audio audio = silence(rate, seconds);
    Noise noise(seed);
    const double beat = 60.0 / bpm;
    std::size_t count = 0;
    for (double at = firstBeat; at < seconds - 0.5; at += beat, ++count) {
        if (at >= (1.0 - outro) * seconds) {
            addBurst(audio, at + beat / 2.0, snareGain, 0.08, true, noise);
            continue;
        }
        addKick(audio, at, 0.7);
        kicks.push_back(at * 1000.0);
        if ((count / 32) % 3 == 1) {
            addBurst(audio, at + beat / 2.0, snareGain, 0.08, true, noise);
        }
    }
    return audio;
}

// A drum machine that stops, `pauseAfter` of the way through, for a pause
// which is no whole number of beats long, and goes on at the tempo it
// had: a kick on every beat, with a hat between the beats where `hats`
// says so.
Audio pausedOffTheBeat(int rate, double bpm, double seconds, double firstBeat, double pauseBeats, bool hats, std::vector<double> &kicks,
                       double pauseAfter = 0.5)
{
    Audio audio = silence(rate, seconds);
    Noise noise(1);
    const double beat = 60.0 / bpm;
    bool paused = false;
    for (double at = firstBeat; at < seconds - 0.5; at += beat) {
        if (!paused && at > seconds * pauseAfter) {
            at += pauseBeats * beat;
            paused = true;
        }
        addKick(audio, at, 0.7);
        kicks.push_back(at * 1000.0);
        if (hats) {
            addBurst(audio, at + beat / 2.0, 0.15, 0.05, false, noise);
        }
    }
    return audio;
}

// A drum machine whose kicks are nudged off the beat for stretches: of
// every nine stretches of 16 beats the first `nudged` have their kicks
// `byMs` early and late in turn, the others have them on the beat, with a
// hat between. `beats` gets where the beats are, in ms.
Audio nudgedForStretches(int rate, double bpm, double seconds, double byMs, std::size_t nudged, std::vector<double> &beats)
{
    Audio audio = silence(rate, seconds);
    Noise noise(1);
    const double beat = 60.0 / bpm;
    std::size_t count = 0;
    for (double at = 0.25; at < seconds - 0.5; at += beat, ++count) {
        const std::size_t stretch = (count / 16) % 9;
        beats.push_back(at * 1000.0);
        if (stretch < nudged) {
            addKick(audio, at + (stretch % 2 == 0 ? -byMs : byMs) / 1000.0, 0.7);
        } else {
            addKick(audio, at, 0.7);
            addBurst(audio, at + beat / 2.0, 0.15, 0.05, false, noise);
        }
    }
    return audio;
}

// Four chords, two seconds each, round and round: each note a tone with
// two overtones, the chord's root an octave down under it. The notes are
// MIDI numbers.
Audio chords(int rate, const std::vector<std::vector<int>> &progression, double seconds)
{
    Audio audio = silence(rate, seconds);
    const double chordSeconds = 2.0;
    for (std::size_t i = 0; i < audio.samples.size(); ++i) {
        const double t = static_cast<double>(i) / rate;
        const std::vector<int> &chord = progression[static_cast<std::size_t>(t / chordSeconds) % progression.size()];
        const double into = std::fmod(t, chordSeconds);
        const double envelope = std::min(1.0, into / 0.02) * std::exp(-into / 1.5);
        double value = 0.0;
        for (std::size_t n = 0; n < chord.size(); ++n) {
            const double f = 440.0 * std::pow(2.0, (chord[n] - 69) / 12.0);
            value += std::sin(2.0 * std::numbers::pi * f * t) + 0.4 * std::sin(4.0 * std::numbers::pi * f * t)
                     + 0.2 * std::sin(6.0 * std::numbers::pi * f * t);
            if (n == 0) {
                value += std::sin(std::numbers::pi * f * t);
            }
        }
        audio.samples[i] = static_cast<float>(0.12 * envelope * value);
    }
    return audio;
}

// -------------------------------------------------------------- results

// A beat may be this far from where the file has it, in ms. Four builds
// (GCC with and without optimization, Clang, Clang with fused
// multiply-add as on ARM) put every beat of the file on the same
// thousandth of a millisecond, and wrote the same digits for every other
// number in it; the room here and in room() is a few times the last
// digit written.
constexpr double GridTimeRoomMs = 0.005;

// How far before the click of its hits the library sets a straight grid:
// its own calibration, private to grid.cpp since 0.9. A change there is a
// change of GridRevision, and this follows it.
constexpr double HitBeforeTheClickMs = 0.7;

// One line of results.txt: a part, a name, and what was found.
struct Line
{
    std::string part;
    std::string name;
    std::vector<std::pair<std::string, std::string>> fields;
};

std::string number(double value, int digits)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(digits) << value;
    return out.str();
}

// How far a number may be from the one written down and count as the
// same result: the room another compiler's or another machine's
// arithmetic needs, and no more. 0: to the digit.
double room(const std::string &part, const std::string &field, double written)
{
    if (part == "grid") {
        if (field == "times") {
            return GridTimeRoomMs;
        }
        return field == "bpm" || field == "confidence" ? 5e-5 : 0.0;
    }
    if (part == "key") {
        return field == "margin" ? 5e-5 : 0.0;
    }
    return field == "entries" ? 0.0 : 1e-5 * std::abs(written) + 5e-9;
}

// A grid's line holds every beat, so that one beat moved shows.
Line gridLine(const std::string &name, const Audio &audio, const GridOptions &options = {})
{
    const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate, options);
    std::string times;
    for (const Beat &beat : grid.beats) {
        times += (times.empty() ? "" : ",") + number(beat.timeMs, 3);
    }
    return Line{"grid",
                name,
                {{"beats", std::to_string(grid.beats.size())},
                 {"bpm", number(usualBpm(grid.beats), 5)},
                 {"confidence", number(grid.confidence, 5)},
                 {"follows", (grid.shape == GridShape::FollowTempo) ? "1" : "0"},
                 {"times", times.empty() ? std::string("none") : times}}};
}

Line keyLine(const std::string &name, const Audio &audio)
{
    const KeyAnalysis key = analyzeKey(audio.samples, audio.rate);
    return Line{"key", name, {{"key", key.key ? keyName(*key.key) : std::string("none")}, {"margin", number(key.margin, 5)}}};
}

Line waveformLine(const std::string &name, const Audio &audio)
{
    const Waveform waveform = measureWaveform(audio.samples, audio.rate);
    double low = 0.0, mid = 0.0, high = 0.0, overall = 0.0;
    for (const WaveformEntry &entry : waveform.entries) {
        low += entry.low;
        mid += entry.mid;
        high += entry.high;
        overall += entry.overall;
    }
    const double n = std::max<double>(1.0, static_cast<double>(waveform.entries.size()));
    // The waveform in seven columns, and of those the middle one.
    const std::vector<WaveformEntry> seven = reduceWaveform(waveform.entries, 7);
    const double reduced = seven.size() == 7 ? seven[3].low + seven[3].mid + seven[3].high + seven[3].overall : 0.0;
    return Line{"waveform",
                name,
                {{"entries", std::to_string(waveform.entries.size())},
                 {"low", number(low / n, 9)},
                 {"mid", number(mid / n, 9)},
                 {"high", number(high / n, 9)},
                 {"overall", number(overall / n, 9)},
                 {"reduced", number(reduced, 9)}}};
}

std::vector<Line> resultsNow()
{
    const Audio house126 = house(44100, 126.0, 60.0, 0.25);
    const Audio house126at48 = house(48000, 126.0, 60.0, 0.25);
    const Audio turns170 = kickAndSnare(44100, 170.0, 60.0, 0.4);
    const Audio climb = climbing(44100, 118.0, 128.0, 90.0, 0.3);
    std::vector<double> played;
    const Audio loose = looselyPlayed(44100, 100.0, played);
    std::vector<double> kicks;
    std::vector<double> leftOut;
    const Audio passage = drumsAcrossAPassage(44100, 5, kicks, leftOut);
    // Tempo maps a grid does not follow, kept as it makes them: a tempo a
    // third and more off the track's own is outside what the tempo curve
    // looks at, and is held at a tempo two thirds or three quarters of it.
    // And one on the edge of what it looks at: 100 after 128 is a beat
    // 1.28 times as long.
    std::vector<double> unused;
    const Audio jumpFarOff = byTempoMap(44100, {{40.0, 140.0, 140.0}, {40.0, 90.0, 90.0}}, unused);
    const Audio jumpToTheEdge = byTempoMap(44100, {{32.0, 128.0, 128.0}, {32.0, 100.0, 100.0}}, unused);
    const Audio climbToTheDouble = byTempoMap(44100, {{24.0, 90.0, 90.0}, {32.0, 90.0, 174.0}, {24.0, 174.0, 174.0}}, unused);
    const Audio awayAndBack = byTempoMap(44100, {{32.0, 124.0, 124.0}, {32.0, 90.0, 90.0}, {32.0, 124.0, 124.0}}, unused);
    // A minor, D minor, E, A minor; and E flat, A flat, B flat, E flat.
    const Audio aMinor = chords(44100, {{57, 60, 64}, {50, 53, 57}, {52, 56, 59}, {57, 60, 64}}, 40.0);
    const Audio eFlat = chords(44100, {{51, 55, 58}, {56, 60, 63}, {58, 62, 65}, {51, 55, 58}}, 40.0);
    // Where their kicks are is not asked here.
    std::vector<double> kickPlaces;
    const Audio snare = snareBetweenTheBeats(44100, 124.0, 300.0, 0.25, 1.0, 0.0, 1, kickPlaces);
    const Audio paused = pausedOffTheBeat(44100, 124.0, 240.0, 0.25, 8.3, true, kickPlaces);
    const Audio nudged = nudgedForStretches(44100, 124.0, 240.0, 30.0, 3, kickPlaces);
    return {gridLine("house-126", house126),
            gridLine("house-126-at-48-khz", house126at48),
            gridLine("kick-and-snare-170", turns170),
            gridLine("kick-and-snare-170-range-60-110", turns170, GridOptions{.tempoRange = {.lowestBpm = 60.0, .highestBpm = 110.0}}),
            gridLine("climbing-118-to-128", climb),
            gridLine("loosely-played", loose),
            gridLine("snare-between-the-beats", snare),
            gridLine("paused-off-the-beat", paused),
            gridLine("nudged-for-stretches", nudged),
            gridLine("nudged-for-stretches-whole-bpm", nudged, GridOptions{.shape = GridShape::PreferWholeBpm}),
            gridLine("drums-across-a-passage", passage),
            gridLine("tempo-map-140-then-90", jumpFarOff),
            gridLine("tempo-map-128-then-100", jumpToTheEdge),
            gridLine("tempo-map-90-climbing-to-174", climbToTheDouble),
            gridLine("tempo-map-124-then-90-then-124", awayAndBack),
            keyLine("chords-a-minor", aMinor),
            keyLine("chords-e-flat", eFlat),
            waveformLine("house-126", house126),
            waveformLine("chords-a-minor", aMinor)};
}

int revisionOf(const std::string &part)
{
    return part == "grid" ? GridRevision : part == "key" ? KeyRevision : WaveformRevision;
}

const char *revisionName(const std::string &part)
{
    return part == "grid" ? "GridRevision" : part == "key" ? "KeyRevision" : "WaveformRevision";
}

struct Written
{
    bool there = false;
    std::map<std::string, int> revisions;
    // "part name" to its fields.
    std::map<std::string, std::map<std::string, std::string>> lines;
};

Written readResults(const std::string &path)
{
    Written written;
    std::ifstream in(path);
    written.there = in.good();
    std::string text;
    while (std::getline(in, text)) {
        if (text.empty() || text[0] == '#') {
            continue;
        }
        std::istringstream words(text);
        std::string part, name, field;
        words >> part >> name;
        if (part == "revision") {
            int revision = 0;
            words >> revision;
            written.revisions[name] = revision;
            continue;
        }
        while (words >> field) {
            const std::size_t equals = field.find('=');
            if (equals != std::string::npos) {
                written.lines[part + " " + name][field.substr(0, equals)] = field.substr(equals + 1);
            }
        }
    }
    return written;
}

std::vector<double> numbers(const std::string &text)
{
    std::vector<double> found;
    std::istringstream in(text);
    std::string one;
    while (std::getline(in, one, ',')) {
        char *end = nullptr;
        const double value = std::strtod(one.c_str(), &end);
        if (end != one.c_str()) {
            found.push_back(value);
        }
    }
    return found;
}

// What of `now` is not what is written, one sentence each; empty when
// the part's results are the same.
std::vector<std::string> changes(const std::string &part, const std::vector<Line> &now, const Written &written)
{
    std::vector<std::string> found;
    std::size_t lines = 0;
    for (const Line &line : now) {
        if (line.part != part) {
            continue;
        }
        ++lines;
        const auto at = written.lines.find(line.part + " " + line.name);
        if (at == written.lines.end()) {
            found.push_back(line.name + ": not in the file");
            continue;
        }
        for (const auto &[field, value] : line.fields) {
            const auto was = at->second.find(field);
            if (was == at->second.end()) {
                found.push_back(line.name + ": no " + field + " in the file");
                continue;
            }
            if (was->second == value) {
                continue;
            }
            if (field == "key") {
                found.push_back(line.name + ": key was " + was->second + " and is " + value);
                continue;
            }
            // A number, or numbers with commas between: each against its own.
            const std::vector<double> before = numbers(was->second);
            const std::vector<double> after = numbers(value);
            if (before.size() != after.size()) {
                found.push_back(line.name + ": " + field + " had " + std::to_string(before.size()) + " numbers and has "
                                + std::to_string(after.size()));
                continue;
            }
            std::size_t apart = 0;
            std::size_t worst = 0;
            for (std::size_t i = 0; i < before.size(); ++i) {
                if (std::abs(after[i] - before[i]) > room(part, field, before[i])) {
                    ++apart;
                    worst = std::abs(after[i] - before[i]) > std::abs(after[worst] - before[worst]) ? i : worst;
                }
            }
            if (apart > 0) {
                found.push_back(line.name + ": " + field + " was " + number(before[worst], 6) + " and is " + number(after[worst], 6)
                                + (before.size() > 1 ? " at number " + std::to_string(worst + 1) + ", " + std::to_string(apart) + " of "
                                                           + std::to_string(before.size()) + " changed"
                                                     : ""));
            }
        }
    }
    std::size_t writtenLines = 0;
    for (const auto &entry : written.lines) {
        writtenLines += entry.first.rfind(part + " ", 0) == 0 ? 1 : 0;
    }
    if (writtenLines != lines) {
        found.push_back("the file has " + std::to_string(writtenLines) + " lines for it, the test " + std::to_string(lines));
    }
    return found;
}

const std::vector<std::string> Parts{"grid", "key", "waveform"};

void checkResults(const std::string &path)
{
    const Written written = readResults(path);
    check(written.there, "no results file at " + path);
    if (!written.there) {
        return;
    }
    const std::vector<Line> now = resultsNow();
    for (const std::string &part : Parts) {
        const auto revision = written.revisions.find(part);
        const int writtenWith = revision == written.revisions.end() ? 0 : revision->second;
        const std::vector<std::string> changed = changes(part, now, written);
        for (const std::string &change : changed) {
            std::cerr << "  " << part << " " << change << "\n";
        }
        if (writtenWith != revisionOf(part)) {
            check(false, "results.txt was written with " + std::string(revisionName(part)) + " " + std::to_string(writtenWith)
                             + " and the library is at " + std::to_string(revisionOf(part))
                             + ": write the file again (musicanalyze_test --write)");
        } else {
            check(changed.empty(), "the " + part + "'s results have changed and " + revisionName(part) + " is still "
                                       + std::to_string(revisionOf(part))
                                       + ": raise it in version.hpp, then write the file again (musicanalyze_test --write)");
        }
    }
}

int writeResults(const std::string &path)
{
    const Written written = readResults(path);
    const std::vector<Line> now = resultsNow();
    if (written.there) {
        for (const std::string &part : Parts) {
            const auto revision = written.revisions.find(part);
            if (revision != written.revisions.end() && revision->second == revisionOf(part) && !changes(part, now, written).empty()) {
                for (const std::string &change : changes(part, now, written)) {
                    std::cerr << "  " << part << " " << change << "\n";
                }
                std::cerr << "not written: the " << part << "'s results have changed and " << revisionName(part) << " is still "
                          << revisionOf(part) << ". Raise it in version.hpp first.\n";
                return 1;
            }
        }
    }
    std::ofstream out(path);
    out << "# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>\n"
        << "# SPDX-License-Identifier: CC0-1.0\n"
        << "#\n"
        << "# What each part of the library makes of the audio its test generates, under the\n"
        << "# revision it was written with (include/musicanalyze/version.hpp). Written by\n"
        << "# musicanalyze_test --write, never by hand.\n";
    for (const std::string &part : Parts) {
        out << "revision " << part << " " << revisionOf(part) << "\n";
    }
    for (const Line &line : now) {
        out << line.part << " " << line.name;
        for (const auto &[field, value] : line.fields) {
            out << " " << field << "=" << value;
        }
        out << "\n";
    }
    std::cout << "written: " << path << "\n";
    return out.good() ? 0 : 1;
}

// ------------------------------------------------------------ interface

void theOneCallIsItsParts()
{
    const Audio audio = house(44100, 126.0, 30.0, 0.25);
    const Analysis all = analyze(audio.samples, audio.rate);
    const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
    check(all.grid.isValid() && all.grid.beats.size() > 50, "the one call finds the beats of a kick on every beat");
    bool sameBeats = all.grid.beats.size() == grid.beats.size();
    for (std::size_t i = 0; sameBeats && i < grid.beats.size(); ++i) {
        sameBeats = all.grid.beats[i].timeMs == grid.beats[i].timeMs && all.grid.beats[i].beatInBar == grid.beats[i].beatInBar;
    }
    check(sameBeats, "the one call's grid is analyzeBeatGrid()'s");
    check(grid.usualBpm == usualBpm(grid.beats) && grid.usualBpm > 0.0, "a grid's usualBpm is usualBpm() of its beats");
    check(grid.shape == GridShape::StraightOnly, "a steady kick's grid is said to be straight");
    check(grid.revision == GridRevision && all.grid.revision == revisions().grid, "a grid says which revision made it");
    check(std::abs(all.grid.usualBpm - 126.0) < 0.05, "the one call's tempo is the track's, 126: " + number(all.grid.usualBpm, 3));
    const KeyAnalysis key = analyzeKey(audio.samples, audio.rate);
    check(all.key.key == key.key && all.key.margin == key.margin, "the one call's key is analyzeKey()'s");
    check(key.revision == KeyRevision && all.key.revision == revisions().key, "a key says which revision made it");
    check(key.pitchProfile && all.key.pitchProfile == key.pitchProfile, "a key read has its pitch profile, the one call's too");
    double profileSum = 0.0;
    for (const double share : key.pitchProfile.value_or(PitchProfile{})) {
        profileSum += share;
    }
    check(std::abs(profileSum - 1.0) < 1e-9, "a pitch profile adds up to 1: " + number(profileSum, 12));
    const Waveform waveform = measureWaveform(audio.samples, audio.rate);
    check(all.waveform.entries.size() == waveform.entries.size() && all.waveform.sampleCount == audio.samples.size(),
          "the one call's waveform is measureWaveform()'s");
    check(waveform.revision == WaveformRevision && all.waveform.revision == revisions().waveform, "a waveform says which revision made it");
    check(all.revisions == revisions() && all.revisions.grid == GridRevision && all.revisions.key == KeyRevision
              && all.revisions.waveform == WaveformRevision,
          "the one call says which revisions made its result");

    const Analysis ranged = analyze(audio.samples, audio.rate, GridOptions{.tempoRange = {.lowestBpm = 60.0, .highestBpm = 110.0}});
    check(std::abs(ranged.grid.usualBpm - 63.0) < 0.05, "a range that has no place for 126 gives its half: " + number(ranged.grid.usualBpm, 3));
}

void whatCannotBeAnalyzedSaysSo()
{
    const std::vector<float> some(44100, 0.1f);
    check(analyzeBeatGrid({}, 44100).error == AnalysisError::NoSamples, "no samples: the grid says so, and does not blame the sample rate");
    check(analyzeBeatGrid(some, 0).error == AnalysisError::NoSampleRate, "no sample rate: the grid says so");
    check(analyzeBeatGrid(some, -44100).error == AnalysisError::NoSampleRate, "a sample rate under 0: the grid says so");
    check(analyzeBeatGrid({}, 0).error == AnalysisError::NoSampleRate, "no sample rate and no samples: the grid names the rate");
    check(analyzeBeatGrid(some, 4000).error == AnalysisError::SampleRateTooLow, "4 kHz: the grid says so");
    check(analyzeBeatGrid(some, GridLowestSampleRateHz - 1).error == AnalysisError::SampleRateTooLow,
          "one under the lowest rate: the grid says so");
    check(analyzeBeatGrid(std::vector<float>(8000 * 20, 0.0f), GridLowestSampleRateHz).isValid(), "8 kHz: a grid is looked for");
    check(analyzeKey({}, 44100).error == AnalysisError::NoSamples, "no samples: the key says so, and does not blame the sample rate");
    check(analyzeKey(some, 0).error == AnalysisError::NoSampleRate, "no sample rate: the key says so");
    check(analyzeKey({}, 0).error == AnalysisError::NoSampleRate, "no sample rate and no samples: the key names the rate");
    check(analyzeKey(some, 4000).error == AnalysisError::SampleRateTooLow, "4 kHz: the key says so");
    check(analyzeKey(some, KeyLowestSampleRateHz - 1).error == AnalysisError::SampleRateTooLow,
          "one under the lowest rate: the key says so");
    check(analyzeKey(some, KeyLowestSampleRateHz).isValid(), "8 kHz: a key is looked for");
    check(!isKeySampleRateSupported(KeyLowestSampleRateHz - 1) && isKeySampleRateSupported(KeyLowestSampleRateHz),
          "a key is read from KeyLowestSampleRateHz up, and the library says so before");
    check(!isBeatGridSampleRateSupported(GridLowestSampleRateHz - 1) && isBeatGridSampleRateSupported(GridLowestSampleRateHz),
          "a grid is looked for from GridLowestSampleRateHz up, and the library says so before");
    check(!analyzeKey(some, 4000).pitchProfile, "4 kHz: no pitch profile");
    check(keyName(MusicalKey{.tonic = PitchClass::Gb, .mode = Mode::Minor}) == "F#m" && keyName(MusicalKey{.tonic = PitchClass::Bb}) == "Bb",
          "keys are named as rekordbox names them, major unless said");
    const Waveform low = measureWaveform(some, 4000);
    check(low.entries.empty() && low.error == AnalysisError::SampleRateTooLow, "4 kHz: no waveform, and it says why");
    const Waveform justUnder = measureWaveform(some, WaveformLowestSampleRateHz - 1);
    const Waveform lowest = measureWaveform(some, WaveformLowestSampleRateHz);
    check(justUnder.entries.empty() && justUnder.error == AnalysisError::SampleRateTooLow && !lowest.entries.empty() && lowest.isValid(),
          "a waveform from the lowest rate on, and none one under it");
    check(measureWaveform(some, 0).error == AnalysisError::NoSampleRate, "no sample rate: the waveform says so");
    check(measureWaveform({}, 0).error == AnalysisError::NoSampleRate, "no sample rate and no samples: the waveform names the rate");
    check(measureWaveform({}, 44100).error == AnalysisError::NoSamples, "no samples: the waveform says so");
    check(measureWaveform(std::vector<float>(44100, 0.0f), 44100).isValid(), "silence: a waveform, and no error");
    // Three seconds of a kick on every beat: too short to repeat itself,
    // which is no beats and nobody's error.
    const Audio shortTrack = house(44100, 126.0, 3.0, 0.25);
    const BeatGridAnalysis tooShort = analyzeBeatGrid(shortTrack.samples, shortTrack.rate);
    check(tooShort.isValid() && tooShort.beats.empty(), "three seconds of music: no beats, and no error");
    const Analysis nothing = analyze({}, 44100);
    check(!nothing.grid.isValid() && nothing.grid.usualBpm == 0.0 && !nothing.key.key && nothing.waveform.entries.empty(),
          "the one call on no samples: an error, and nothing made up");
    const Analysis quiet = analyze(std::vector<float>(44100 * 20, 0.0f), 44100);
    check(quiet.grid.isValid() && quiet.grid.beats.empty() && !quiet.key.key, "silence: no beats, no key, and no error");
}

// A spent analyzer says so the same way in every part: a second
// finish(), a finish() after a feed() that came after the first, and a
// finish() of one moved from all give AlreadyFinished, and never a
// result that reads as music without beats or key.
void aSpentAnalyzerSaysSo()
{
    const Audio audio = house(44100, 126.0, 10.0, 0.25);
    const std::span<const float> samples(audio.samples);
    {
        BeatGridAnalyzer grid(audio.rate);
        grid.feed(samples);
        check(grid.finish().isValid(), "grid: the first finish() analyzes");
        check(grid.finish().error == AnalysisError::AlreadyFinished, "grid: a second finish() says the analyzer is spent");
        grid.feed(samples);
        check(grid.finish().error == AnalysisError::AlreadyFinished, "grid: a feed() after finish() changes nothing");
        BeatGridAnalyzer from(audio.rate);
        BeatGridAnalyzer to = std::move(from);
        from.feed(samples);
        check(from.finish().error == AnalysisError::AlreadyFinished, "grid: one moved from is spent");
    }
    {
        KeyAnalyzer key(audio.rate);
        key.feed(samples);
        check(key.finish().isValid(), "key: the first finish() reads the key");
        check(key.finish().error == AnalysisError::AlreadyFinished, "key: a second finish() says the analyzer is spent");
        key.feed(samples);
        check(key.finish().error == AnalysisError::AlreadyFinished, "key: a feed() after finish() changes nothing");
        KeyAnalyzer from(audio.rate);
        KeyAnalyzer to = std::move(from);
        from.feed(samples);
        check(from.finish().error == AnalysisError::AlreadyFinished, "key: one moved from is spent");
    }
    {
        WaveformMeter waveform(audio.rate);
        waveform.feed(samples);
        const Waveform first = waveform.finish();
        check(first.isValid() && !first.entries.empty(), "waveform: the first finish() measures");
        const Waveform second = waveform.finish();
        check(second.error == AnalysisError::AlreadyFinished && second.entries.empty(),
              "waveform: a second finish() says the meter is spent");
        waveform.feed(samples);
        check(waveform.finish().error == AnalysisError::AlreadyFinished, "waveform: a feed() after finish() changes nothing");
        WaveformMeter from(audio.rate);
        WaveformMeter to = std::move(from);
        from.feed(samples);
        check(from.finish().error == AnalysisError::AlreadyFinished, "waveform: one moved from is spent");
    }
    {
        Analyzer all(audio.rate);
        all.feed(samples);
        const Analysis first = all.finish();
        check(first.grid.isValid() && first.key.isValid() && first.waveform.isValid(), "the one analyzer: the first finish() analyzes");
        const Analysis second = all.finish();
        check(second.grid.error == AnalysisError::AlreadyFinished && second.key.error == AnalysisError::AlreadyFinished
                  && second.waveform.error == AnalysisError::AlreadyFinished,
              "the one analyzer: a second finish() says every part is spent");
    }
}

void anErrorHasAText()
{
    check(std::string(errorString(AnalysisError::None)).empty(), "no error: no text");
    for (const AnalysisError error : {AnalysisError::NoSampleRate, AnalysisError::SampleRateTooLow, AnalysisError::SampleRateUnsupported,
                                      AnalysisError::NoSamples, AnalysisError::TooShort, AnalysisError::TooLong, AnalysisError::GridNotUsable,
                                      AnalysisError::NoBeatFound, AnalysisError::GridDoesNotFit, AnalysisError::AlreadyFinished}) {
        check(!std::string(errorString(error)).empty(), "every error has a text for a log (" + std::to_string(static_cast<int>(error)) + ")");
    }
}

void theRangeIsMadeValid()
{
    const TempoRange standard = TempoRange{}.normalized();
    check(standard.lowestBpm == 70.0 && standard.highestBpm == 180.0, "the default range is 70 to 180");
    const TempoRange widened = TempoRange{.lowestBpm = 100.0, .highestBpm = 110.0}.normalized();
    check(widened.lowestBpm == 100.0 && widened.highestBpm == 200.0, "a range under an octave is widened at the top");
    const TempoRange clamped = TempoRange{.lowestBpm = 5.0, .highestBpm = 1000.0}.normalized();
    check(clamped.lowestBpm == 40.0 && clamped.highestBpm == 240.0, "a range is kept between 40 and 240");
    const TempoRange none = TempoRange{.lowestBpm = -1.0, .highestBpm = 0.0}.normalized();
    check(none.lowestBpm == 70.0 && none.highestBpm == 180.0, "what is no range is the default one");
    check(GridOptions{}.shape == GridShape::FollowTempo, "a whole BPM and straight grids only when asked for");

    // No range resets the range alone, never the shape asked for beside
    // it: kicks nudged for stretches are followed in the default shape,
    // and with no range and StraightOnly the grid is straight, in the
    // default range.
    {
        std::vector<double> beats;
        const Audio nudged = nudgedForStretches(44100, 124.0, 240.0, 30.0, 2, beats);
        check(analyzeBeatGrid(nudged.samples, nudged.rate).shape == GridShape::FollowTempo,
              "no range keeps what was asked beside it: followed when nothing is asked");
        const BeatGridAnalysis straight =
            analyzeBeatGrid(nudged.samples, nudged.rate, {.tempoRange = {.lowestBpm = -1.0, .highestBpm = 0.0}, .shape = GridShape::StraightOnly});
        check(straight.isValid() && straight.shape == GridShape::StraightOnly, "no range keeps what was asked beside it: straight only");
        check(straight.tempoRange == TempoRange{}, "no range keeps what was asked beside it: the default range");
    }

    // The result says which range it was found in: the one asked for, made
    // valid, and the default from an analyzer that is spent.
    const Audio audio = house(44100, 126.0, 12.0, 0.25);
    const BeatGridAnalysis ranged = analyzeBeatGrid(audio.samples, audio.rate, {.tempoRange = {.lowestBpm = 100.0, .highestBpm = 110.0}});
    check(ranged.tempoRange == TempoRange{.lowestBpm = 100.0, .highestBpm = 200.0}, "a result carries the range it was found in, made valid");
    check(analyzeBeatGrid(audio.samples, audio.rate).tempoRange == TempoRange{}, "a result of the default range carries it");
    const BeatGridAnalysis refused = analyzeBeatGrid(audio.samples, 4000, {.tempoRange = {.lowestBpm = 5.0, .highestBpm = 1000.0}});
    check(!refused.isValid() && refused.tempoRange == TempoRange{.lowestBpm = 40.0, .highestBpm = 240.0},
          "a refused result carries the range all the same");
}

void piecesGiveTheWhole()
{
    const Audio audio = house(44100, 126.0, 12.0, 0.25);
    const Waveform whole = measureWaveform(audio.samples, audio.rate);
    WaveformMeter meter(audio.rate);
    // Pieces of uneven length, one of them empty.
    std::size_t at = 0;
    for (std::size_t length = 1; at < audio.samples.size(); length = length * 7 % 9973 + 1) {
        const std::size_t take = std::min(length, audio.samples.size() - at);
        meter.feed(std::span<const float>(audio.samples.data() + at, take));
        meter.feed({});
        at += take;
    }
    const Waveform pieces = meter.finish();
    bool same = pieces.entries.size() == whole.entries.size() && pieces.sampleCount == whole.sampleCount
                && pieces.sampleRateHz == whole.sampleRateHz && !whole.entries.empty();
    for (std::size_t i = 0; same && i < whole.entries.size(); ++i) {
        same = pieces.entries[i].low == whole.entries[i].low && pieces.entries[i].mid == whole.entries[i].mid
               && pieces.entries[i].high == whole.entries[i].high && pieces.entries[i].overall == whole.entries[i].overall;
    }
    check(same, "a waveform fed in pieces is the waveform of the whole, to the digit");
    check(whole.entries.size() == waveformEntryCount(audio.samples.size(), audio.rate), "a waveform has the entries its length makes");
    WaveformMeter slow(4000);
    slow.feed(audio.samples);
    check(slow.finish().entries.empty(), "a meter at 4 kHz measures nothing");
    check(reduceWaveform(whole.entries, 400).size() == 400 && reduceWaveform({}, 400).empty(), "a waveform is reduced to the columns asked for");
    // Any run of entries reduces, not only a whole vector: the first half
    // of the waveform alone, without a copy.
    const std::span<const WaveformEntry> firstHalf(whole.entries.data(), whole.entries.size() / 2);
    const std::vector<WaveformEntry> ofHalf = reduceWaveform(firstHalf, 7);
    const std::vector<WaveformEntry> ofCopy = reduceWaveform(std::vector<WaveformEntry>(firstHalf.begin(), firstHalf.end()), 7);
    bool sameHalf = ofHalf.size() == 7 && ofCopy.size() == 7;
    for (std::size_t i = 0; sameHalf && i < ofHalf.size(); ++i) {
        sameHalf = ofHalf[i].low == ofCopy[i].low && ofHalf[i].overall == ofCopy[i].overall;
    }
    check(sameHalf, "a part of a waveform reduces as a copy of it does");
    check(!isWaveformSampleRateSupported(WaveformLowestSampleRateHz - 1) && isWaveformSampleRateSupported(WaveformLowestSampleRateHz),
          "a waveform is measured from WaveformLowestSampleRateHz up, and the library says so before");
}

// `audio` handed over in pieces of uneven length, one of them empty.
template <typename Fed>
void inPieces(const Audio &audio, Fed &fed)
{
    std::size_t at = 0;
    for (std::size_t length = 1; at < audio.samples.size(); length = length * 7 % 99991 + 1) {
        const std::size_t take = std::min(length, audio.samples.size() - at);
        fed.feed(std::span<const float>(audio.samples.data() + at, take));
        fed.feed({});
        at += take;
    }
}

bool sameGrid(const BeatGridAnalysis &a, const BeatGridAnalysis &b)
{
    bool same = a.beats.size() == b.beats.size() && a.shape == b.shape && a.tempoRange == b.tempoRange && a.usualBpm == b.usualBpm && a.confidence == b.confidence && a.error == b.error;
    for (std::size_t i = 0; same && i < a.beats.size(); ++i) {
        same = a.beats[i].timeMs == b.beats[i].timeMs && a.beats[i].beatInBar == b.beats[i].beatInBar;
    }
    return same;
}

void audioInPiecesIsTheAudioWhole()
{
    // Long enough for the filters that run backwards to do so in several
    // blocks, at a rate that is halved first and at one that is not.
    // And a track whose grid is set on its clicks, so that the band the
    // clicks are read in is in it.
    for (const Audio &audio :
         {climbing(44100, 118.0, 128.0, 75.0, 0.3), house(32000, 126.0, 50.0, 0.25), clicking(44100, 126.0, 50.0, 0.25, 1.0, 0.0)}) {
        const std::string at = " at " + std::to_string(audio.rate) + " Hz";
        const BeatGridAnalysis whole = analyzeBeatGrid(audio.samples, audio.rate);
        BeatGridAnalyzer grid(audio.rate);
        inPieces(audio, grid);
        const BeatGridAnalysis pieces = grid.finish();
        check(whole.beats.size() > 80 && sameGrid(whole, pieces), "a grid fed in pieces is the grid of the whole, to the digit" + at);
        check(!grid.finish().isValid(), "a grid analyzer that has given its grid is spent" + at);
    }
    const Audio tune = chords(44100, {{57, 60, 64}, {50, 53, 57}, {52, 56, 59}, {57, 60, 64}}, 30.0);
    const KeyAnalysis wholeKey = analyzeKey(tune.samples, tune.rate);
    KeyAnalyzer key(tune.rate);
    inPieces(tune, key);
    const KeyAnalysis piecesKey = key.finish();
    check(wholeKey.key && wholeKey.key == piecesKey.key && wholeKey.margin == piecesKey.margin, "a key fed in pieces is the key of the whole, to the digit");

    const Audio track = house(44100, 126.0, 40.0, 0.25);
    const Analysis whole = analyze(track.samples, track.rate, GridOptions{.tempoRange = {.lowestBpm = 88.0, .highestBpm = 175.0}});
    Analyzer analyzer(track.rate, GridOptions{.tempoRange = {.lowestBpm = 88.0, .highestBpm = 175.0}});
    inPieces(track, analyzer);
    const Analysis pieces = analyzer.finish();
    bool sameWaveform = whole.waveform.entries.size() == pieces.waveform.entries.size() && whole.waveform.sampleCount == pieces.waveform.sampleCount;
    for (std::size_t i = 0; sameWaveform && i < whole.waveform.entries.size(); ++i) {
        sameWaveform = whole.waveform.entries[i].low == pieces.waveform.entries[i].low && whole.waveform.entries[i].overall == pieces.waveform.entries[i].overall;
    }
    check(sameGrid(whole.grid, pieces.grid) && whole.grid.usualBpm == pieces.grid.usualBpm && whole.key.key == pieces.key.key && whole.key.margin == pieces.key.margin
              && sameWaveform && pieces.revisions == revisions(),
          "an analysis fed in pieces is the analysis of the whole, to the digit");

    BeatGridAnalyzer none(44100);
    check(none.finish().error == AnalysisError::NoSamples, "a grid analyzer fed nothing says so");
    BeatGridAnalyzer noRate(0);
    noRate.feed(track.samples);
    check(noRate.finish().error == AnalysisError::NoSampleRate, "a grid analyzer without a sample rate says so");
    KeyAnalyzer noRateKey(0);
    noRateKey.feed(track.samples);
    check(noRateKey.finish().error == AnalysisError::NoSampleRate, "a key analyzer without a sample rate says so");
    // Fed again after it has given its result, each is as one fed
    // nothing: an error or an empty result, and never the old one again.
    BeatGridAnalyzer spentGrid(track.rate);
    spentGrid.feed(track.samples);
    check(spentGrid.finish().beats.size() > 50, "a grid analyzer at 44.1 kHz finds the beats");
    spentGrid.feed(track.samples);
    const BeatGridAnalysis afterSpent = spentGrid.finish();
    const BeatGridAnalysis andAgain = spentGrid.finish();
    check(afterSpent.error == AnalysisError::AlreadyFinished && afterSpent.beats.empty() && andAgain.error == AnalysisError::AlreadyFinished
              && andAgain.beats.empty(),
          "a grid analyzer that has given its grid is spent, fed again or not");
    WaveformMeter spentMeter(track.rate);
    spentMeter.feed(track.samples);
    check(!spentMeter.finish().entries.empty(), "a meter at 44.1 kHz measures a track");
    spentMeter.feed(track.samples);
    check(spentMeter.finish().entries.empty(), "a meter that has given its waveform is spent");
    analyzer.feed(track.samples);
    const Analysis again = analyzer.finish();
    check(!again.grid.isValid() && again.grid.beats.empty() && again.grid.usualBpm == 0.0 && !again.key.key && !again.key.isValid()
              && again.waveform.entries.empty(),
          "an analyzer that has given its analysis is spent: errors, and nothing made up");
    KeyAnalyzer slowKey(4000);
    slowKey.feed(track.samples);
    check(slowKey.finish().error == AnalysisError::SampleRateTooLow, "a key analyzer at 4 kHz says it is the sample rate");
    KeyAnalyzer spent(44100);
    spent.feed(track.samples);
    check(spent.finish().isValid(), "a key analyzer at 44.1 kHz reads a track");
    spent.feed(track.samples);
    check(spent.finish().error == AnalysisError::AlreadyFinished, "a key analyzer that has given its key is spent, and says so");
    Analyzer nothing(44100);
    const Analysis empty = nothing.finish();
    check(!empty.grid.isValid() && !empty.key.isValid() && empty.waveform.entries.empty() && empty.grid.usualBpm == 0.0,
          "an analyzer fed nothing: errors, and nothing made up");
}

// Where a grid sits against the kicks of house() or clicking(): the
// middle, over its beats, of how many ms a beat is after the beginning
// of the kick nearest to it.
double afterTheKicks(const BeatGridAnalysis &grid, double bpm, double firstBeat)
{
    const double beat = 60000.0 / bpm;
    std::vector<double> after;
    for (const Beat &at : grid.beats) {
        const double kick = firstBeat * 1000.0 + std::round((at.timeMs - firstBeat * 1000.0) / beat) * beat;
        after.push_back(at.timeMs - kick);
    }
    if (after.empty()) {
        return 1e9;
    }
    std::sort(after.begin(), after.end());
    return after[after.size() / 2];
}

// One track made at every sample rate a file comes in, and at the lowest
// one read: the same grid, wherever the bands' filters and the halving
// of the rate fall. And the same of a track whose kicks carry a click,
// at 3 kHz so that the lowest rate holds it: at every rate the grid is
// set on the click. From 22 kHz of sample rate, which holds 10 kHz,
// there is a far louder tick up there as well, 2 ms before every kick:
// that is above the band a grid is set on its hits by, and the grid
// stays on the click.
void everySampleRateGivesTheGrid()
{
    const Audio reference = house(44100, 126.0, 40.0, 0.25);
    const BeatGridAnalysis expected = analyzeBeatGrid(reference.samples, reference.rate);
    check(expected.beats.size() > 80, "the track at 44.1 kHz has its beats");
    for (const int rate : {GridLowestSampleRateHz, 11025, 22050, 32000, 48000, 96000, 192000}) {
        const std::string at = " at " + std::to_string(rate) + " Hz";
        const Audio audio = house(rate, 126.0, 40.0, 0.25);
        const Analysis analysis = analyze(audio.samples, audio.rate);
        check(analysis.grid.isValid() && analysis.grid.shape != GridShape::FollowTempo && std::abs(analysis.grid.usualBpm - 126.0) < 0.01,
              "the tempo is 126" + at + ": " + number(analysis.grid.usualBpm, 4));
        double farthest = 0.0;
        const bool sameCount = analysis.grid.beats.size() == expected.beats.size();
        for (std::size_t i = 0; sameCount && i < expected.beats.size(); ++i) {
            farthest = std::max(farthest, std::abs(analysis.grid.beats[i].timeMs - expected.beats[i].timeMs));
        }
        check(sameCount && farthest < 0.3,
              "the beats are where 44.1 kHz has them" + at + ": " + std::to_string(analysis.grid.beats.size()) + " beats for "
                  + std::to_string(expected.beats.size()) + ", farthest by " + number(farthest, 3) + " ms");
        check(analysis.waveform.entries.size() == 6000 && analysis.key.isValid(), "a waveform of 40 s and a key looked for" + at);
    }

    const auto withClicks = [](int rate) {
        Audio audio = clicking(rate, 126.0, 40.0, 0.25, 1.0, 0.0, 1e9, 3000.0);
        if (rate >= 22050) {
            for (double at = 0.25; at < 40.0 - 0.5; at += 60.0 / 126.0) {
                addClick(audio, at - 0.002, 1.0, 10000.0);
            }
        }
        return analyzeBeatGrid(audio.samples, audio.rate);
    };
    const BeatGridAnalysis expectedOnClicks = withClicks(44100);
    const double onTheClick = afterTheKicks(expectedOnClicks, 126.0, 0.25);
    check(std::abs(onTheClick - (1.0 - HitBeforeTheClickMs)) < 0.15,
          "a grid is set on clicks at 3 kHz as on any, at 44.1 kHz: " + number(onTheClick, 3) + " ms after the kicks");
    for (const int rate : {GridLowestSampleRateHz, 11025, 22050, 32000, 48000, 96000, 192000}) {
        const BeatGridAnalysis grid = withClicks(rate);
        double farthest = 0.0;
        const bool sameCount = grid.beats.size() == expectedOnClicks.beats.size() && grid.beats.size() > 80;
        for (std::size_t i = 0; sameCount && i < grid.beats.size(); ++i) {
            farthest = std::max(farthest, std::abs(grid.beats[i].timeMs - expectedOnClicks.beats[i].timeMs));
        }
        check(sameCount && farthest < 0.3,
              "the beats of a track with clicks are where 44.1 kHz has them at " + std::to_string(rate) + " Hz: farthest by "
                  + number(farthest, 3) + " ms");
    }
}

// A straight grid is set on the clicks of its hits: it goes where they
// go, a millisecond for a millisecond, as long as the beats agree on
// where the click is, and by 5 ms at most.
void aStraightGridIsSetOnItsClicks()
{
    const double bpm = 126.0;
    const double first = 0.25;
    const auto placed = [&](double clickAfterMs, double scatterMs) {
        const Audio audio = clicking(44100, bpm, 40.0, first, clickAfterMs, scatterMs);
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
        check(grid.isValid() && grid.shape != GridShape::FollowTempo && grid.beats.size() > 80,
              "a kick with a click " + number(clickAfterMs, 0) + " ms after it begins has its straight grid");
        return afterTheKicks(grid, bpm, first);
    };
    // Clicks that agree on no place (each up to 12 ms either way) leave
    // the grid where the onsets put it: that is where a grid without
    // this would be, and what the others are measured from.
    const double byOnsets = placed(1.0, 12.0);
    const double byOnsetsToo = placed(3.0, 12.0);
    check(std::abs(byOnsets - byOnsetsToo) < 0.2,
          "clicks that agree on no place move nothing, wherever their middle is: " + number(byOnsets, 3) + " and " + number(byOnsetsToo, 3));
    check(std::abs(byOnsets + 3.4) < 0.2, "the onsets put the grid of this kick 3.4 ms before the kick begins: " + number(byOnsets, 3));
    // The moment a click is taken to be at is where its size, summed
    // over a millisecond, grows fastest: for one that swells and fades
    // within a millisecond that is where it begins. (The onsets put
    // this kick's grid some 3 ms before the kick begins, so a click a
    // millisecond either side of that beginning is within the 5 ms.)
    for (const double clickAfterMs : {-1.0, 1.0}) {
        const double at = placed(clickAfterMs, 0.0);
        check(std::abs(at - (clickAfterMs - HitBeforeTheClickMs)) < 0.15,
              "a grid is " + number(HitBeforeTheClickMs, 1) + " ms before the clicks of its kicks, " + number(clickAfterMs, 0)
                  + " ms after they begin: " + number(at, 3) + " ms after them");
    }
    // Beats without a click (over half of the track here, from 18 s on)
    // do not decide the place: it is that of the half of the beats on
    // which the band is strongest, and nearly all of those have a click.
    {
        const Audio audio = clicking(44100, bpm, 40.0, first, 1.0, 0.0, 18.0);
        const double at = afterTheKicks(analyzeBeatGrid(audio.samples, audio.rate), bpm, first);
        check(std::abs(at - (1.0 - HitBeforeTheClickMs)) < 0.15,
              "a grid is set on its clicks though over half of the track has none: " + number(at, 3) + " ms after the kicks");
    }
    // Clicks 10 and 14 ms after the kick begins are both over 5 ms from
    // where the onsets put the grid: it goes 5 ms towards them and no
    // further. And as far the other way, for clicks before it.
    const double after10 = placed(10.0, 0.0);
    const double after14 = placed(14.0, 0.0);
    check(std::abs(after10 - (byOnsets + 5.0)) < 0.2 && std::abs(after14 - (byOnsets + 5.0)) < 0.2,
          "a grid goes 5 ms towards its clicks at most: from " + number(byOnsets, 3) + " to " + number(after10, 3) + " and " + number(after14, 3));
    const double before12 = placed(-12.0, 0.0);
    const double before16 = placed(-16.0, 0.0);
    check(std::abs(before12 - (byOnsets - 5.0)) < 0.2 && std::abs(before16 - (byOnsets - 5.0)) < 0.2,
          "a grid goes 5 ms back towards its clicks at most: from " + number(byOnsets, 3) + " to " + number(before12, 3) + " and " + number(before16, 3));

    // A grid that follows the tempo is not set on its clicks: each of
    // its beats is set on its own onset, and clicks 3 ms before the
    // kicks and 3 ms after them make one grid.
    const Audio clicksBefore = climbing(44100, 118.0, 128.0, 75.0, 0.3, -3.0);
    const Audio clicksAfter = climbing(44100, 118.0, 128.0, 75.0, 0.3, 3.0);
    const BeatGridAnalysis followedBefore = analyzeBeatGrid(clicksBefore.samples, clicksBefore.rate);
    const BeatGridAnalysis followedAfter = analyzeBeatGrid(clicksAfter.samples, clicksAfter.rate);
    const bool followedBoth = followedBefore.shape == GridShape::FollowTempo && followedAfter.shape == GridShape::FollowTempo && followedBefore.beats.size() > 80
                              && followedBefore.beats.size() == followedAfter.beats.size();
    double apart = 0.0;
    for (std::size_t i = 0; followedBoth && i < followedBefore.beats.size(); ++i) {
        apart = std::max(apart, std::abs(followedBefore.beats[i].timeMs - followedAfter.beats[i].timeMs));
    }
    check(followedBoth && apart < 0.5, "a grid that follows the tempo does not go with its clicks: farthest apart by " + number(apart, 3) + " ms");
}

// A grid that was moved has every beat that lies in the audio, as one
// that was not: a beat the move brings in at the start or at the end is
// there.
void aMovedGridHasEveryBeatInTheAudio()
{
    const double bpm = 126.0;
    const double beat = 60000.0 / bpm;
    // The first kick 2 ms into the track: the onsets put its beat before
    // the track begins, and clicks 4 ms after the kicks bring it in.
    const Audio early = clicking(44100, bpm, 40.0, 0.002, 4.0, 0.0);
    const BeatGridAnalysis head = analyzeBeatGrid(early.samples, early.rate);
    check(head.beats.size() > 80 && head.beats.front().timeMs >= 0.0 && head.beats.front().timeMs < 10.0,
          "a beat the move brings into the start of the track is there: the first beat at "
              + (head.beats.empty() ? std::string("none") : number(head.beats.front().timeMs, 3)) + " ms");
    // The track ends 2 ms before a beat as the onsets place it (some
    // 3.4 ms before a kick would begin there), and clicks 12 ms before
    // the kicks take the grid 5 ms back: that beat is in the track.
    const double first = 0.25;
    const double endMs = first * 1000.0 - 3.4 + 84.0 * beat - 2.0;
    const Audio late = clicking(44100, bpm, endMs / 1000.0, first, -12.0, 0.0);
    const BeatGridAnalysis tail = analyzeBeatGrid(late.samples, late.rate);
    check(tail.beats.size() > 80 && tail.beats.back().timeMs <= endMs && tail.beats.back().timeMs > endMs - 10.0,
          "a beat the move brings into the end of the track is there: the last beat at "
              + (tail.beats.empty() ? std::string("none") : number(tail.beats.back().timeMs, 3)) + " ms of " + number(endMs, 3));
}

// The tempo of a passage whose hits come back to within some 10 ms and
// not to the millisecond is heard, and its grid follows the beats: as
// many beats as were played, and most of them within 25 ms of one. (No
// 8 s of it repeat to the millisecond; a straight grid, which is what a
// track without a rhythm is given, is on such beats one time in four.)
void aTempoIsHeardThoughNoHitIsOnTheMillisecond()
{
    std::vector<double> beats;
    const Audio audio = looselyPlayed(44100, 100.0, beats);
    const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
    std::size_t withOne = 0;
    for (const double beat : beats) {
        double nearest = 1e9;
        for (const Beat &ours : grid.beats) {
            nearest = std::min(nearest, std::abs(ours.timeMs - beat));
        }
        withOne += nearest <= 25.0 ? 1 : 0;
    }
    check(grid.isValid() && grid.shape == GridShape::FollowTempo, "a loosely played passage under hits that keep no time is followed");
    check(beats.size() > 150 && 10 * withOne >= 6 * beats.size(),
          "its grid is on the beats: " + std::to_string(withOne) + " of " + std::to_string(beats.size()) + " played beats have one of ours within 25 ms");
    check(20 * grid.beats.size() >= 19 * beats.size() && 20 * grid.beats.size() <= 21 * beats.size(),
          "it has as many beats as were played, to a twentieth: " + std::to_string(grid.beats.size()) + " for " + std::to_string(beats.size()));
}

// What keeps no time is no rhythm to a curve that hears 10 ms wide
// either: hits anywhere, so many a second, and noise. No grid of theirs
// follows anything, and none is sure of itself.
void whatKeepsNoTimeIsNoRhythm()
{
    for (const std::uint32_t seed : {9u, 21u}) {
        for (const int aSecond : {2, 5}) {
            Audio audio = silence(44100, 100.0);
            Noise sound(8);
            Noise where(seed);
            for (int i = 0; i < aSecond * 100; ++i) {
                addBurst(audio, 0.5 * (where.next() + 1.0) * 99.0, 0.6, 0.12, i % 2 == 0, sound);
            }
            const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
            check(grid.isValid() && grid.shape != GridShape::FollowTempo && grid.confidence == 0.0,
                  std::to_string(aSecond) + " hits a second that keep no time: no grid followed, and none sure (confidence "
                      + number(grid.confidence, 3) + ")");
        }
    }
    Audio hiss = silence(44100, 100.0);
    Noise noise(5);
    for (float &sample : hiss.samples) {
        sample = static_cast<float>(0.3 * noise.next());
    }
    const BeatGridAnalysis grid = analyzeBeatGrid(hiss.samples, hiss.rate);
    check(grid.isValid() && grid.shape != GridShape::FollowTempo && grid.confidence == 0.0,
          "noise: no grid followed, and none sure (confidence " + number(grid.confidence, 3) + ")");
}

// Of two lines of hits at tempos a little apart, the grid is the one's
// whose hits come back to the millisecond, the machine drums', and it
// stays on their beat through a passage without them: the tempo it is
// carried at is read where the drums are, as sharply as they play, and
// the looser line beside them has no say in it. (Read 10 ms wide, the
// two lines are one peak and the tempo lies between them: a grid at
// that tempo slides along the kicks where they play, and in the passage
// it is anywhere.)
void aGridKeepsToTheDrumsThroughAPassageWithoutThem()
{
    const auto within25 = [](const BeatGridAnalysis &grid, const std::vector<double> &moments) {
        std::size_t withOne = 0;
        for (const double moment : moments) {
            double nearest = 1e9;
            for (const Beat &ours : grid.beats) {
                nearest = std::min(nearest, std::abs(ours.timeMs - moment));
            }
            withOne += nearest <= 25.0 ? 1 : 0;
        }
        return withOne;
    };
    for (const std::uint32_t seed : {5u, 8u, 10u}) {
        std::vector<double> kicks;
        std::vector<double> leftOut;
        const Audio audio = drumsAcrossAPassage(44100, seed, kicks, leftOut);
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
        const std::size_t onKicks = within25(grid, kicks);
        const std::size_t onLeftOut = within25(grid, leftOut);
        check(grid.isValid() && grid.shape == GridShape::FollowTempo, "drums beside a looser line, a passage without them and the drums again are followed");
        check(kicks.size() > 200 && 10 * onKicks >= 9 * kicks.size(),
              "the grid is the drums' and not the looser line's: " + std::to_string(onKicks) + " of " + std::to_string(kicks.size())
                  + " kicks have a beat within 25 ms");
        check(leftOut.size() > 240 && onLeftOut == leftOut.size(),
              "through two minutes without drums it stays on their beat: " + std::to_string(onLeftOut) + " of "
                  + std::to_string(leftOut.size()) + " beats of the passage have one of ours within 25 ms");
    }
}

// How many of `moments` have one of the grid's beats within `ms`.
std::size_t withABeat(const BeatGridAnalysis &grid, const std::vector<double> &moments, double ms)
{
    std::size_t count = 0;
    for (const double moment : moments) {
        double nearest = 1e9;
        for (const Beat &ours : grid.beats) {
            nearest = std::min(nearest, std::abs(ours.timeMs - moment));
        }
        count += nearest <= ms ? 1 : 0;
    }
    return count;
}

// A tempo that holds is one straight grid; one that climbs or jumps by
// less than a quarter is followed, on every kick; and a jump to the
// double leaves the grid on the pulse: every kick of the slower part
// has a beat, and every beat of the grid in the faster part is on a
// kick, whichever of the two tempos the grid is counted at there.
void tempoMapsWithinAQuarterAreFollowed()
{
    {
        std::vector<double> kicks;
        const Audio audio = byTempoMap(44100, {{120.0, 124.0, 124.0}}, kicks);
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
        check(grid.isValid() && grid.shape != GridShape::FollowTempo && std::abs(usualBpm(grid.beats) - 124.0) < 0.05,
              "a tempo that holds is one straight grid at it: " + number(usualBpm(grid.beats), 3) + " BPM");
        check(withABeat(grid, kicks, 15.0) == kicks.size(), "and every kick has a beat within 15 ms: "
                                                              + std::to_string(withABeat(grid, kicks, 15.0)) + " of " + std::to_string(kicks.size()));
    }
    {
        std::vector<double> kicks;
        const Audio audio = byTempoMap(44100, {{32.0, 120.0, 120.0}, {24.0, 120.0, 128.0}, {32.0, 128.0, 128.0}}, kicks);
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
        check(grid.isValid() && grid.shape == GridShape::FollowTempo && withABeat(grid, kicks, 25.0) == kicks.size(),
              "a tempo that climbs from 120 to 128 is followed on every kick: " + std::to_string(withABeat(grid, kicks, 25.0)) + " of "
                  + std::to_string(kicks.size()) + " within 25 ms");
    }
    {
        std::vector<double> kicks;
        const Audio audio = byTempoMap(44100, {{32.0, 128.0, 128.0}, {32.0, 106.0, 106.0}}, kicks);
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
        // A bar after the jump may pass before the grid is on again.
        check(grid.isValid() && grid.shape == GridShape::FollowTempo && withABeat(grid, kicks, 25.0) + 4 >= kicks.size(),
              "a jump from 128 to 106 is followed within a bar: " + std::to_string(withABeat(grid, kicks, 25.0)) + " of "
                  + std::to_string(kicks.size()) + " kicks within 25 ms");
    }
    {
        std::vector<double> kicks;
        const Audio audio = byTempoMap(44100, {{40.0, 87.0, 87.0}, {40.0, 174.0, 174.0}}, kicks);
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
        std::vector<double> slow;
        std::vector<double> fast;
        for (const double kick : kicks) {
            (kick < 40000.0 ? slow : fast).push_back(kick);
        }
        std::size_t onAKick = 0;
        std::size_t inTheFastPart = 0;
        for (const Beat &ours : grid.beats) {
            // A second after the jump the grid may still be finding it.
            if (ours.timeMs < 41000.0 || ours.timeMs > fast.back()) {
                continue;
            }
            ++inTheFastPart;
            double nearest = 1e9;
            for (const double kick : fast) {
                nearest = std::min(nearest, std::abs(ours.timeMs - kick));
            }
            onAKick += nearest <= 25.0 ? 1 : 0;
        }
        check(grid.isValid() && withABeat(grid, slow, 25.0) + 2 >= slow.size(),
              "87 then 174: every kick of the slower part has a beat: " + std::to_string(withABeat(grid, slow, 25.0)) + " of "
                  + std::to_string(slow.size()));
        check(inTheFastPart > 50 && onAKick == inTheFastPart,
              "and every beat of the grid in the faster part is on a kick: " + std::to_string(onAKick) + " of "
                  + std::to_string(inTheFastPart));
    }
}

// How many of `places` have one of the grid's beats within `withinMs`.
std::size_t withABeatNear(const BeatGridAnalysis &grid, const std::vector<double> &places, double withinMs)
{
    std::size_t count = 0;
    for (const double place : places) {
        const auto after = std::lower_bound(grid.beats.begin(), grid.beats.end(), place,
                                            [](const Beat &beat, double time) { return beat.timeMs < time; });
        double nearest = 1e9;
        if (after != grid.beats.end()) {
            nearest = std::min(nearest, std::abs(after->timeMs - place));
        }
        if (after != grid.beats.begin()) {
            nearest = std::min(nearest, std::abs(std::prev(after)->timeMs - place));
        }
        count += nearest <= withinMs ? 1 : 0;
    }
    return count;
}

// A tempo that holds is not followed off its beats. Where a snare
// between the beats is the loudest hit for a third of the track, the
// windows of those stretches do not have their peak on the kicks, and a
// follower that went after the peaks would sit half a beat out there or
// all through: the straight grid, which has every one of its beats on a
// kick, is kept. Also where the kicks stop a few bars before the end and
// the snare goes on: a twentieth of a track is no track that goes on
// without its straight grid.
void aTempoThatHoldsIsNotFollowedOffItsBeats()
{
    struct Case
    {
        double snare;
        double outro;
        std::uint32_t seed;
    };
    for (const Case &made : {Case{0.9, 0.0, 1}, Case{0.9, 0.0, 2}, Case{0.9, 0.0, 3}, Case{1.0, 0.0, 1}, Case{1.0, 0.0, 2},
                             Case{1.0, 0.0, 3}, Case{0.9, 0.05, 1}, Case{0.9, 0.05, 2}}) {
        std::vector<double> kicks;
        const Audio audio = snareBetweenTheBeats(44100, 124.0, 300.0, 0.25, made.snare, made.outro, made.seed, kicks);
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
        const std::size_t onABeat = withABeatNear(grid, kicks, 10.0);
        check(grid.isValid() && grid.shape != GridShape::FollowTempo && kicks.size() > 550 && onABeat == kicks.size(),
              "a drum machine under a snare between the beats (gain " + number(made.snare, 1) + ", the last " + number(made.outro, 2)
                  + " without kicks, noise " + std::to_string(made.seed) + ") keeps its straight grid on the kicks: "
                  + std::to_string(onABeat) + " of " + std::to_string(kicks.size()) + " kicks have a beat within 10 ms, follows "
                  + ((grid.shape == GridShape::FollowTempo) ? "1" : "0"));
    }
}

// And one that holds its tempo and jumps is still followed. After a
// pause that is no whole number of beats long a straight grid has its
// beats between the kicks: by 0.08 of a beat, some 40 ms (a pause of
// 12.08 beats), and its hits lie in two places; or by so much that those
// beats have no hit near them at all, and then the track goes on for
// good without the straight grid's hits.
void aJumpAcrossAPauseIsFollowedThoughTheTempoHolds()
{
    for (const double pause : {4.25, 8.3, 12.08, 16.37}) {
        for (const bool hats : {false, true}) {
            std::vector<double> kicks;
            const Audio audio = pausedOffTheBeat(44100, 124.0, 240.0, 0.25, pause, hats, kicks);
            const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
            const std::size_t onABeat = withABeatNear(grid, kicks, 10.0);
            check(grid.isValid() && grid.shape == GridShape::FollowTempo && kicks.size() > 450 && 20 * onABeat >= 19 * kicks.size(),
                  "a drum machine that pauses for " + number(pause, 2) + " beats" + (hats ? " (with hats)" : "")
                      + " is followed across the pause: " + std::to_string(onABeat) + " of " + std::to_string(kicks.size())
                      + " kicks have a beat within 10 ms, follows " + ((grid.shape == GridShape::FollowTempo) ? "1" : "0"));
        }
    }
}

// The tempos between one beat and the next, in BPM.
std::vector<double> tempos(const BeatGridAnalysis &grid)
{
    std::vector<double> out;
    for (std::size_t i = 1; i < grid.beats.size(); ++i) {
        out.push_back(60000.0 / (grid.beats[i].timeMs - grid.beats[i - 1].timeMs));
    }
    return out;
}

// A followed grid holds a tempo for a stretch: a player shows the tempo
// of every beat, and loose playing is no change of tempo.
void aFollowedGridHoldsATempoForAStretch()
{
    std::vector<double> beats;
    const Audio audio = looselyPlayed(44100, 100.0, beats);
    const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
    const std::vector<double> bpm = tempos(grid);
    std::vector<double> changes;
    for (std::size_t i = 1; i < bpm.size(); ++i) {
        changes.push_back(std::abs(bpm[i] - bpm[i - 1]));
    }
    const auto held = static_cast<std::size_t>(std::count_if(changes.begin(), changes.end(), [](double by) { return by < 0.05; }));
    std::sort(changes.begin(), changes.end());
    check(grid.shape == GridShape::FollowTempo && changes.size() > 100 && 2 * held >= changes.size(),
          "loosely played: the tempo holds from one beat to the next at " + std::to_string(held) + " of " + std::to_string(changes.size()));
    check(!changes.empty() && changes[changes.size() * 95 / 100] < 12.0,
          "and changes by under 12 BPM at 95 of 100: " + (changes.empty() ? std::string("none") : number(changes[changes.size() * 95 / 100], 2)));
}

// The first beat of a track that starts on it stays, though the calmed
// grid would have it before the start.
void aBeatAtTheStartIsKept()
{
    for (const std::uint32_t seed : {1U, 2U, 3U}) {
        Audio audio = silence(44100, 90.0);
        Noise early(seed);
        double at = -0.020;
        for (int i = 0; at < 89.0; ++i) {
            addKick(audio, i == 0 ? 0.020 : at + 0.010 * early.next(), 0.6);
            at += 60.0 / (104.0 * (1.0 + 0.02 * std::sin(2.0 * std::numbers::pi * at / 23.0)));
        }
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
        check(grid.shape == GridShape::FollowTempo && !grid.beats.empty() && grid.beats.front().timeMs >= 0.0 && grid.beats.front().timeMs < 100.0,
              "a kick 20 ms into the track, 40 ms late, has a beat (noise " + std::to_string(seed) + "): the first at "
                  + (grid.beats.empty() ? std::string("none") : number(grid.beats.front().timeMs, 1)) + " ms, follows "
                  + ((grid.shape == GridShape::FollowTempo) ? "1" : "0"));
    }
}

// And a tempo that does change changes at once: four beats past the step
// on either side the grid is at the tempo played, and it is on the kicks.
void aCalmGridStillStepsWithTheTempo()
{
    std::size_t followed = 0;
    for (const auto &[from, to] : {std::pair{120.0, 128.0}, {124.0, 120.0}, {124.0, 126.0}, {124.0, 125.0}, {174.0, 175.0}}) {
        for (const double after : {0.3, 0.5, 0.65}) {
            std::vector<double> kicks;
            const Audio audio = byTempoMap(44100, {{180.0 * after, from, from}, {180.0 * (1.0 - after), to, to}}, kicks);
            const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
            if (grid.shape != GridShape::FollowTempo) {
                continue;
            }
            ++followed;
            const std::size_t on = withABeatNear(grid, kicks, 15.0);
            const std::string name = number(from, 0) + " BPM, then " + number(to, 0) + " after " + number(after, 2) + " of the track: ";
            check(on + 4 >= kicks.size(), name + std::to_string(on) + " of " + std::to_string(kicks.size()) + " kicks have a beat within 15 ms");
            const std::vector<double> bpm = tempos(grid);
            std::size_t off = 0;
            for (std::size_t i = 0; i < bpm.size(); ++i) {
                const double played = grid.beats[i].timeMs < 180000.0 * after ? from : to;
                off += std::abs(bpm[i] - played) > 0.4 ? 1 : 0;
            }
            check(off <= 12, name + std::to_string(off) + " beats at neither tempo");
        }
    }
    // 120 to 128 after 0.3 too, which was straight at 128 up to GridRevision 7.
    check(followed == 15, "followed: " + std::to_string(followed) + " of 15");
}

// A step near an end of the track is followed as one in the middle is: at
// 15 and at 85 percent of it, where the straight grid of the longer part
// explains most of the track and has no beat on the kicks of the rest.
void aStepNearAnEndOfTheTrackIsFollowed()
{
    for (const auto &[from, to] : {std::pair{120.0, 128.0}, {128.0, 120.0}, {124.0, 126.0}, {126.0, 124.0}, {124.0, 125.0}, {174.0, 172.0}}) {
        for (const double after : {0.15, 0.85}) {
            std::vector<double> kicks;
            const Audio audio = byTempoMap(44100, {{240.0 * after, from, from}, {240.0 * (1.0 - after), to, to}}, kicks);
            const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate);
            const std::size_t on = withABeatNear(grid, kicks, 15.0);
            check(grid.shape == GridShape::FollowTempo && on + 4 >= kicks.size(),
                  number(from, 0) + " BPM, then " + number(to, 0) + " after " + number(after, 2) + " of the track: " + std::to_string(on) + " of "
                      + std::to_string(kicks.size()) + " kicks have a beat within 15 ms, follows "
                      + ((grid.shape == GridShape::FollowTempo) ? "1" : "0") + ", confidence " + number(grid.confidence, 2));
        }
    }
}

void theVersionIsTheHeaders()
{
    const std::string expected = std::to_string(MUSICANALYZE_VERSION_MAJOR) + "." + std::to_string(MUSICANALYZE_VERSION_MINOR) + "."
                                 + std::to_string(MUSICANALYZE_VERSION_PATCH);
    check(version() == expected, "version() is the header's: " + std::string(version()));
    check(versionNumber() == MUSICANALYZE_VERSION
              && MUSICANALYZE_VERSION == MUSICANALYZE_VERSION_CHECK(MUSICANALYZE_VERSION_MAJOR, MUSICANALYZE_VERSION_MINOR, MUSICANALYZE_VERSION_PATCH),
          "versionNumber() is the header's MUSICANALYZE_VERSION: " + std::to_string(versionNumber()));
    check(MUSICANALYZE_VERSION_CHECK(0, 9, 0) > MUSICANALYZE_VERSION_CHECK(0, 8, 99) && MUSICANALYZE_VERSION_CHECK(1, 0, 0) > MUSICANALYZE_VERSION_CHECK(0, 255, 255),
          "versions compare as numbers");
    check(experimental::mixRevision() >= 1, "the mix measures have a revision of the linked library");
    check(Beat{}.beatInBar == UnknownBeatInBar && UnknownBeatInBar == 0, "a beat's place in the bar is unknown unless said");
    check(revisions().grid >= 1 && revisions().key >= 1 && revisions().waveform >= 1, "every part has a revision");
}

// The key is read from what holds, not from what is struck: a C major
// chord held for half a minute under a loud click four times a second
// (two milliseconds of noise, louder than the chord) gives the picture
// the chord gives alone, and clicks alone give nothing on the chord's
// notes. Read from all of the audio, the clicks spread over every note
// and take a fifth of the picture.
void theKeyHearsTheChordAndNotTheClicks()
{
    const int rate = 44100;
    Audio chord = silence(rate, 30.0);
    Audio clicks = silence(rate, 30.0);
    for (const double hz : {261.63, 329.63, 392.0}) {
        for (int overtone = 1; overtone <= 4; ++overtone) {
            for (std::size_t i = 0; i < chord.samples.size(); ++i) {
                chord.samples[i] += static_cast<float>(0.05 / overtone * std::sin(2.0 * std::numbers::pi * hz * overtone * static_cast<double>(i) / rate));
            }
        }
    }
    Noise noise(9);
    for (double at = 0.1; at < 30.0; at += 0.25) {
        const auto start = static_cast<std::size_t>(at * rate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.002 * rate); ++i) {
            clicks.samples[start + i] += static_cast<float>(noise.next() * std::exp(-static_cast<double>(i) / (0.0005 * rate)));
        }
    }
    Audio both = chord;
    for (std::size_t i = 0; i < both.samples.size(); ++i) {
        both.samples[i] += clicks.samples[i];
    }
    const auto onTheChord = [](const PitchProfile &picture) {
        double share = 0.0;
        for (std::size_t i = 0; i < picture.size(); ++i) {
            share += i % 12 == 0 || i % 12 == 4 || i % 12 == 7 ? picture[i] : 0.0;
        }
        return share;
    };
    const auto alone = analyzeKey(chord.samples, rate).pitchProfile;
    const auto clicked = analyzeKey(both.samples, rate).pitchProfile;
    const auto onlyClicks = analyzeKey(clicks.samples, rate).pitchProfile;
    check(alone && clicked, "a held chord has a picture, with clicks and without");
    if (!alone || !clicked) {
        return;
    }
    double apart = 0.0;
    for (std::size_t i = 0; i < alone->size(); ++i) {
        apart += std::abs((*alone)[i] - (*clicked)[i]);
    }
    check(onTheChord(*alone) > 0.85, "a held chord's picture is on its notes: " + number(onTheChord(*alone), 3));
    check(onTheChord(*clicked) > 0.85, "under the clicks the picture is still on the chord's notes: " + number(onTheChord(*clicked), 3));
    check(apart < 0.15, "the clicks hardly change the chord's picture: " + number(apart, 3) + " apart of 2");
    check(!onlyClicks || onTheChord(*onlyClicks) < 0.05, "clicks alone are not on the chord's notes: " + number(onlyClicks ? onTheChord(*onlyClicks) : 0.0, 3));
    const KeyAnalysis key = analyzeKey(both.samples, rate);
    check(key.key == MusicalKey{.tonic = PitchClass::C, .mode = Mode::Major}, "under the clicks the key is the chord's, C");
    check(key.pitchProfile && *key.pitchProfile == *clicked, "the key's pitch profile is the one it was read from");
}

// The key does not hang on how loud the track is played: the same
// chords at a thousandth and at a hundred thousandth of the level give
// the key and the margin they give at full level. Such a level is not
// exact in single precision: each quieter sample is rounded, and the
// margin moves by as much as it does for samples a ten-millionth louder
// (some 2e-6 of it), so it is held to 1e-5. At a power of two the
// samples are exact, and the margin is held to 1e-7.
void theKeyIsTheSameLoudOrQuiet()
{
    const Audio loud = chords(44100, {{57, 60, 64}, {53, 57, 60}, {48, 52, 55}, {55, 59, 62}}, 30.0);
    const KeyAnalysis atFull = analyzeKey(loud.samples, loud.rate);
    check(atFull.key && atFull.margin > 0.0, "the chords at full level have a key");
    for (const auto &[gain, allowed] : {std::pair{1e-3, 1e-5}, std::pair{1e-5, 1e-5}, std::pair{0x1p-10, 1e-7}, std::pair{0x1p-17, 1e-7}}) {
        Audio quiet = loud;
        for (float &sample : quiet.samples) {
            sample = static_cast<float>(sample * gain);
        }
        const KeyAnalysis key = analyzeKey(quiet.samples, quiet.rate);
        const double apart = std::abs(key.margin - atFull.margin) / atFull.margin;
        check(key.key == atFull.key && apart < allowed,
              "the chords at " + number(gain, 8) + " of the level have the key and margin of full level: margin " + number(key.margin, 9)
                  + " against " + number(atFull.margin, 9));
    }
    // What is a billionth of the music, as good as silence, is not
    // counted beside it: a long stretch of it after the chords leaves
    // the key and the margin as they are with silence there.
    Audio thenSilence = loud;
    thenSilence.samples.resize(loud.samples.size() * 3, 0.0f);
    Audio thenHiss = thenSilence;
    Noise noise(11);
    for (std::size_t i = loud.samples.size(); i < thenHiss.samples.size(); ++i) {
        thenHiss.samples[i] = static_cast<float>(1e-9 * noise.next());
    }
    const KeyAnalysis silent = analyzeKey(thenSilence.samples, thenSilence.rate);
    const KeyAnalysis hissing = analyzeKey(thenHiss.samples, thenHiss.rate);
    check(silent.key && hissing.key == silent.key && std::abs(hissing.margin - silent.margin) < 1e-6 * silent.margin,
          "a long hiss a billionth of the chords' level changes neither key nor margin: margin " + number(hissing.margin, 6)
              + " against " + number(silent.margin, 6));
    // Nor before them, where it would be the first frames the key reads
    // how the track starts from, until the chords come.
    Audio silenceFirst;
    silenceFirst.rate = loud.rate;
    silenceFirst.samples.assign(loud.samples.size(), 0.0f);
    silenceFirst.samples.insert(silenceFirst.samples.end(), loud.samples.begin(), loud.samples.end());
    Audio hissFirst = silenceFirst;
    for (std::size_t i = 0; i < loud.samples.size(); ++i) {
        hissFirst.samples[i] = static_cast<float>(1e-9 * noise.next());
    }
    const KeyAnalysis silentFirst = analyzeKey(silenceFirst.samples, silenceFirst.rate);
    const KeyAnalysis hissingFirst = analyzeKey(hissFirst.samples, hissFirst.rate);
    check(silentFirst.key && hissingFirst.key == silentFirst.key && std::abs(hissingFirst.margin - silentFirst.margin) < 1e-6 * silentFirst.margin,
          "a hiss a billionth of the chords' level before them changes neither key nor margin: margin " + number(hissingFirst.margin, 6)
              + " against " + number(silentFirst.margin, 6));
    // Music a hundred thousandth of the level (-100 dB) is still music:
    // a quiet intro in another key, F sharp major, before the chords
    // moves the margin away from the same chords after silence.
    const Audio intro = chords(44100, {{54, 58, 61}}, 20.0);
    Audio afterSilence;
    afterSilence.rate = loud.rate;
    afterSilence.samples.assign(intro.samples.size(), 0.0f);
    afterSilence.samples.insert(afterSilence.samples.end(), loud.samples.begin(), loud.samples.end());
    Audio afterIntro = afterSilence;
    for (std::size_t i = 0; i < intro.samples.size(); ++i) {
        afterIntro.samples[i] = static_cast<float>(1e-5 * intro.samples[i]);
    }
    const KeyAnalysis plain = analyzeKey(afterSilence.samples, afterSilence.rate);
    const KeyAnalysis introduced = analyzeKey(afterIntro.samples, afterIntro.rate);
    check(plain.key && std::abs(introduced.margin - plain.margin) > 1e-2 * plain.margin,
          "a quiet intro in another key, a hundred thousandth of the chords' level, is heard: margin " + number(introduced.margin, 6)
              + " against " + number(plain.margin, 6) + " after silence");
}

// With a whole BPM preferred, kicks nudged off the beat for a stretch
// here and there do not bend the grid of a track at a whole BPM: the
// straight grid at that BPM explains the rest of it, which no tempo
// beside it does.
void aWholeBpmIsKeptThroughNudgedStretches()
{
    struct Case
    {
        double byMs;
        std::size_t nudged;
    };
    for (const Case &made : {Case{15.0, 2}, Case{20.0, 2}, Case{30.0, 2}, Case{30.0, 3}, Case{45.0, 2}, Case{45.0, 3}}) {
        std::vector<double> beats;
        const Audio audio = nudgedForStretches(44100, 124.0, 240.0, made.byMs, made.nudged, beats);
        const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate, GridOptions{.shape = GridShape::PreferWholeBpm});
        const std::string name = "kicks nudged by " + number(made.byMs, 0) + " ms in " + std::to_string(made.nudged) + " stretches of 9";
        check(analyzeBeatGrid(audio.samples, audio.rate).shape == GridShape::FollowTempo, name + ": followed unless a whole BPM is preferred");
        check(grid.shape == GridShape::StraightWholeBpm, name + ": the grid is straight, at the whole BPM the preference chose");
        check(std::abs(usualBpm(grid.beats) - 124.0) < 0.001, name + ": at 124 BPM, not " + number(usualBpm(grid.beats), 4));
        const std::size_t on = withABeatNear(grid, beats, 10.0);
        check(on == beats.size(), name + ": " + std::to_string(on) + " of " + std::to_string(beats.size()) + " beats in the grid");
    }
}

// Nor one that goes over to another tempo partway, which it would be off
// the beat for from there on.
void aWholeBpmDoesNotHoldATrackThatChangesTempo()
{
    std::size_t followed = 0;
    for (const auto &[from, to] : {std::pair{120.0, 128.0}, {124.0, 120.0}, {124.0, 126.0}, {124.0, 125.0}, {174.0, 175.0}}) {
        for (const double after : {0.3, 0.5, 0.65}) {
            std::vector<double> kicks;
            const Audio audio = byTempoMap(44100, {{180.0 * after, from, from}, {180.0 * (1.0 - after), to, to}}, kicks);
            const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate, GridOptions{.shape = GridShape::PreferWholeBpm});
            const BeatGridAnalysis usual = analyzeBeatGrid(audio.samples, audio.rate);
            const bool same = std::equal(grid.beats.begin(), grid.beats.end(), usual.beats.begin(), usual.beats.end(),
                                         [](const Beat &one, const Beat &other) { return one.timeMs == other.timeMs; });
            followed += (usual.shape == GridShape::FollowTempo) ? 1 : 0;
            check(same,
                  number(from, 0) + " BPM, then " + number(to, 0) + " after " + number(after, 2)
                      + " of the track: the grid it has without the preference; kicks on a beat " + std::to_string(withABeatNear(grid, kicks, 20.0))
                      + " with it, " + std::to_string(withABeatNear(usual, kicks, 20.0)) + " without, of " + std::to_string(kicks.size()));
        }
    }
    // From 120 to 128 after 0.3 is straight at 128 either way.
    check(followed == 15, "followed without the preference: " + std::to_string(followed) + " of 15");
}

// Asked for straight grids only, a track whose tempo moves gets one tempo
// all through, and a steady one the grid it has anyway.
void onlyStraightGridsWhenAskedFor()
{
    std::vector<double> kicks;
    const Audio paused = pausedOffTheBeat(44100, 124.0, 240.0, 0.25, 8.3, true, kicks);
    const Audio nudged = nudgedForStretches(44100, 124.0, 240.0, 30.0, 3, kicks);
    for (const Audio *audio : {&paused, &nudged}) {
        check(analyzeBeatGrid(audio->samples, audio->rate).shape == GridShape::FollowTempo, "followed unless straight grids are asked for");
        for (const GridShape shape : {GridShape::StraightOnly, GridShape::StraightWholeBpm}) {
            const BeatGridAnalysis grid = analyzeBeatGrid(audio->samples, audio->rate, GridOptions{.shape = shape});
            check(grid.shape != GridShape::FollowTempo && grid.beats.size() > 400, "only straight grids: a straight grid, with its beats");
            double least = 1e9;
            double most = 0.0;
            for (std::size_t i = 1; i < grid.beats.size(); ++i) {
                const double gap = grid.beats[i].timeMs - grid.beats[i - 1].timeMs;
                least = std::min(least, gap);
                most = std::max(most, gap);
            }
            check(most - least < 0.001, "only straight grids: every beat as long as the others");
        }
    }
    const Audio steady = pausedOffTheBeat(44100, 124.0, 120.0, 0.25, 8.0, true, kicks);
    const BeatGridAnalysis usual = analyzeBeatGrid(steady.samples, steady.rate);
    const BeatGridAnalysis asked = analyzeBeatGrid(steady.samples, steady.rate, GridOptions{.shape = GridShape::StraightOnly});
    check(usual.shape != GridShape::FollowTempo && usual.beats.size() == asked.beats.size()
              && usual.beats.front().timeMs == asked.beats.front().timeMs && usual.beats.back().timeMs == asked.beats.back().timeMs,
          "only straight grids: a steady track's grid is the one it has anyway");
}

// A preferred whole BPM does not keep a track that jumps: with the pause late in
// the track a straight grid explains well over half of it, and none of
// the rest.
void aWholeBpmDoesNotHoldATrackThatJumps()
{
    for (const double after : {0.6, 0.7}) {
        for (const double pause : {4.25, 8.3, 12.5}) {
            std::vector<double> kicks;
            const Audio audio = pausedOffTheBeat(44100, 124.0, 240.0, 0.25, pause, true, kicks, after);
            const BeatGridAnalysis grid = analyzeBeatGrid(audio.samples, audio.rate, GridOptions{.shape = GridShape::PreferWholeBpm});
            const std::size_t on = withABeatNear(grid, kicks, 10.0);
            check(on * 100 >= kicks.size() * 95, "a pause of " + number(pause, 2) + " beats after " + number(after, 1) + " of the track: "
                                                     + std::to_string(on) + " of " + std::to_string(kicks.size()) + " kicks on a beat");
        }
    }
}

}  // namespace

int main(int argc, char **argv)
{
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    if (arguments.size() == 2 && arguments[0] == "--write") {
        return writeResults(arguments[1]);
    }
    if (arguments.size() != 1 || arguments[0].rfind("--", 0) == 0) {
        std::cerr << "usage: musicanalyze_test <results.txt> | --write <results.txt>\n";
        return 2;
    }
    theVersionIsTheHeaders();
    theKeyHearsTheChordAndNotTheClicks();
    theKeyIsTheSameLoudOrQuiet();
    theRangeIsMadeValid();
    whatCannotBeAnalyzedSaysSo();
    aSpentAnalyzerSaysSo();
    anErrorHasAText();
    theOneCallIsItsParts();
    piecesGiveTheWhole();
    audioInPiecesIsTheAudioWhole();
    everySampleRateGivesTheGrid();
    aStraightGridIsSetOnItsClicks();
    aMovedGridHasEveryBeatInTheAudio();
    aTempoIsHeardThoughNoHitIsOnTheMillisecond();
    whatKeepsNoTimeIsNoRhythm();
    aGridKeepsToTheDrumsThroughAPassageWithoutThem();
    tempoMapsWithinAQuarterAreFollowed();
    aTempoThatHoldsIsNotFollowedOffItsBeats();
    aJumpAcrossAPauseIsFollowedThoughTheTempoHolds();
    aFollowedGridHoldsATempoForAStretch();
    aBeatAtTheStartIsKept();
    aCalmGridStillStepsWithTheTempo();
    aStepNearAnEndOfTheTrackIsFollowed();
    aWholeBpmIsKeptThroughNudgedStretches();
    aWholeBpmDoesNotHoldATrackThatJumps();
    aWholeBpmDoesNotHoldATrackThatChangesTempo();
    onlyStraightGridsWhenAskedFor();
    checkResults(arguments[0]);
    if (failures != 0) {
        std::cerr << failures << " failed\n";
        return 1;
    }
    std::cout << "musicanalyze " << version() << " (grid " << GridRevision << ", key " << KeyRevision << ", waveform " << WaveformRevision
              << "): all passed\n";
    return 0;
}
