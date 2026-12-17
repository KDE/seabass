// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// An analyzer or meter handed from thread to thread between calls, as a
// thread pool does: every piece fed on another thread than the one before
// it, finish() on yet another. What the documentation promises ("it may
// move between threads between calls"), checked: the result is the one
// the free function gives on one thread, to the last bit.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <numbers>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "musicanalyze/analysis.hpp"
#include "musicanalyze/experimental/mix.hpp"

using namespace musicanalyze;
using musicanalyze::experimental::MixMeasures;
using musicanalyze::experimental::MixMeter;
using musicanalyze::experimental::measureMix;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cout << "FAIL: " << what << '\n';
    }
}

constexpr int Rate = 44100;
constexpr std::size_t Piece = 4096;

// Forty seconds of kicks, off-beat hats and a chord at 126 BPM, made the
// same on every machine.
std::vector<float> track()
{
    std::vector<float> samples(std::size_t(40 * Rate), 0.0f);
    const double beat = 60.0 / 126.0;
    const double pi = std::numbers::pi;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double t = double(i) / Rate;
        const double sinceBeat = std::fmod(t + 0.1, beat);
        const double sinceOff = std::fmod(t + 0.1 + beat / 2.0, beat);
        const double kick = std::sin(2.0 * pi * (50.0 * sinceBeat + 60.0 * (1.0 - std::exp(-30.0 * sinceBeat)) / 30.0)) * std::exp(-12.0 * sinceBeat);
        const double hat = std::sin(2.0 * pi * 7000.0 * sinceOff) * std::exp(-90.0 * sinceOff);
        const double chord = std::sin(2.0 * pi * 196.0 * t) + std::sin(2.0 * pi * 246.94 * t) + std::sin(2.0 * pi * 293.66 * t);
        samples[i] = float(0.6 * kick + 0.2 * hat + 0.1 * chord);
    }
    return samples;
}

// Runs `work` on a thread of its own and waits for it: every call below
// lands on a thread that did not make the object and did not feed it last.
void onAnotherThread(const std::function<void()> &work)
{
    std::thread(work).join();
}

// Feeds `samples` in pieces, each on a new thread, then finishes on another.
template<typename Object, typename Finish>
auto handedAround(Object &object, std::span<const float> samples, Finish finish)
{
    for (std::size_t at = 0; at < samples.size(); at += Piece) {
        const auto piece = samples.subspan(at, std::min(Piece, samples.size() - at));
        onAnotherThread([&] { object.feed(piece); });
    }
    decltype(finish(object)) result;
    onAnotherThread([&] { result = finish(object); });
    return result;
}

bool sameBeats(const std::vector<Beat> &a, const std::vector<Beat> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].timeMs != b[i].timeMs || a[i].beatInBar != b[i].beatInBar) {
            return false;
        }
    }
    return true;
}

bool sameGrid(const BeatGridAnalysis &a, const BeatGridAnalysis &b)
{
    return a.error == b.error && sameBeats(a.beats, b.beats) && a.usualBpm == b.usualBpm && a.confidence == b.confidence && a.shape == b.shape;
}

bool sameKey(const KeyAnalysis &a, const KeyAnalysis &b)
{
    return a.error == b.error && a.key == b.key && a.margin == b.margin && a.pitchProfile == b.pitchProfile;
}

bool sameWaveform(const Waveform &a, const Waveform &b)
{
    if (a.error != b.error || a.sampleCount != b.sampleCount || a.entries.size() != b.entries.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.entries.size(); ++i) {
        const WaveformEntry &x = a.entries[i];
        const WaveformEntry &y = b.entries[i];
        if (x.low != y.low || x.mid != y.mid || x.high != y.high || x.overall != y.overall) {
            return false;
        }
    }
    return true;
}

bool sameMix(const MixMeasures &a, const MixMeasures &b)
{
    return a.error == b.error && a.kickLagMs == b.kickLagMs && a.kickSpreadMs == b.kickSpreadMs && a.kickWithoutBodyShare == b.kickWithoutBodyShare
        && a.kickOnsetMs == b.kickOnsetMs && a.isKickSteady == b.isKickSteady && a.gridOffsetMs == b.gridOffsetMs && a.beatIntervalMs == b.beatIntervalMs
        && a.kickLowEndMs == b.kickLowEndMs && a.hasDownbeat == b.hasDownbeat;
}

}  // namespace

int main()
{
    const std::vector<float> samples = track();

    // The reference: each free function on this thread, in one call.
    const Analysis whole = analyze(samples, Rate);
    check(whole.grid.isValid() && whole.grid.beats.size() > 40, "the made-up track has a grid");
    check(whole.key.isValid() && whole.key.key.has_value(), "the made-up track has a key");
    check(whole.waveform.isValid() && !whole.waveform.entries.empty(), "the made-up track has a waveform");
    const MixMeasures wholeMix = measureMix(samples, Rate, whole.grid.beats);
    check(wholeMix.isValid(), "the made-up track has mix measures");

    {
        Analyzer analyzer(Rate);
        const Analysis handed = handedAround(analyzer, samples, [](Analyzer &a) { return a.finish(); });
        check(sameGrid(handed.grid, whole.grid), "Analyzer handed around: the grid is analyze()'s");
        check(sameKey(handed.key, whole.key), "Analyzer handed around: the key is analyze()'s");
        check(sameWaveform(handed.waveform, whole.waveform), "Analyzer handed around: the waveform is analyze()'s");
    }
    {
        BeatGridAnalyzer analyzer(Rate);
        const BeatGridAnalysis handed = handedAround(analyzer, samples, [](BeatGridAnalyzer &a) { return a.finish(); });
        check(sameGrid(handed, analyzeBeatGrid(samples, Rate)), "BeatGridAnalyzer handed around: the grid is analyzeBeatGrid()'s");
    }
    {
        KeyAnalyzer analyzer(Rate);
        const KeyAnalysis handed = handedAround(analyzer, samples, [](KeyAnalyzer &a) { return a.finish(); });
        check(sameKey(handed, analyzeKey(samples, Rate)), "KeyAnalyzer handed around: the key is analyzeKey()'s");
    }
    {
        WaveformMeter meter(Rate);
        const Waveform handed = handedAround(meter, samples, [](WaveformMeter &m) { return m.finish(); });
        check(sameWaveform(handed, measureWaveform(samples, Rate)), "WaveformMeter handed around: the waveform is measureWaveform()'s");
    }
    {
        MixMeter meter(Rate);
        const std::vector<Beat> &beats = whole.grid.beats;
        const MixMeasures handed = handedAround(meter, samples, [&beats](MixMeter &m) { return m.finish(beats); });
        check(sameMix(handed, wholeMix), "MixMeter handed around: the measures are measureMix()'s");
    }

    if (failures == 0) {
        std::cout << "hand-over: all passed\n";
        return 0;
    }
    std::cout << failures << " failed\n";
    return 1;
}
