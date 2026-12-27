// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// cancel() from another thread while feed() or finish() runs, the stop a
// free function takes, and the grid's transform cache per thread.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <numbers>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "musicanalyze/analysis.hpp"
#include "musicanalyze/cache.hpp"
#include "musicanalyze/experimental/mix.hpp"

using namespace musicanalyze;
using musicanalyze::experimental::MixMeasures;
using musicanalyze::experimental::MixMeter;
using musicanalyze::experimental::measureMix;
using Clock = std::chrono::steady_clock;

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

double ms(Clock::duration d)
{
    return std::chrono::duration<double, std::milli>(d).count();
}

constexpr int Rate = 44100;

// Ten minutes of a four-to-the-floor track with a chord on it: long enough
// that every finish() takes a while, made the same on every machine.
std::vector<float> longTrack(double seconds = 600.0)
{
    std::vector<float> samples(static_cast<std::size_t>(seconds * Rate), 0.0f);
    const double beat = 60.0 / 124.0;
    std::uint32_t noise = 12345;
    for (double at = 0.25; at < seconds - 0.5; at += beat) {
        const auto from = static_cast<std::size_t>(at * Rate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.15 * Rate) && from + i < samples.size(); ++i) {
            const double t = static_cast<double>(i) / Rate;
            samples[from + i] += static_cast<float>(0.6 * std::exp(-t * 25.0) * std::sin(2.0 * std::numbers::pi * (50.0 + 80.0 * std::exp(-t * 40.0)) * t));
        }
        const auto hat = static_cast<std::size_t>((at + beat / 2.0) * Rate);
        for (std::size_t i = 0; i < static_cast<std::size_t>(0.03 * Rate) && hat + i < samples.size(); ++i) {
            noise = noise * 1664525u + 1013904223u;
            const double n = static_cast<double>(noise >> 8) / static_cast<double>(1u << 24) * 2.0 - 1.0;
            samples[hat + i] += static_cast<float>(0.15 * n * std::exp(-static_cast<double>(i) / Rate * 120.0));
        }
    }
    // A minor chord (A C E) under it all.
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double t = static_cast<double>(i) / Rate;
        double chord = 0.0;
        for (const double hz : {220.0, 261.63, 329.63}) {
            chord += std::sin(2.0 * std::numbers::pi * hz * t);
        }
        samples[i] += static_cast<float>(0.05 * chord);
    }
    return samples;
}

// How a cancel from another thread lands, measured as the time from the
// cancel to the call's return.
struct Landing {
    // The result said Cancelled.
    bool cancelled = false;
    // cancel() had returned before the work did. Told by the order of two
    // atomic operations, not by the clock: the canceller sets a flag after
    // cancel() returns, the work reads it right after it returns. When it
    // reads false and the result is not Cancelled, the work was finished
    // before the cancel took effect, and nothing was measured.
    bool cancelReturnedFirst = false;
    // What else a cancelled result must be (no beats, still cancelled when
    // asked again), checked wherever it said Cancelled.
    bool restHolds = true;
    double latencyMs = 0.0;
};

// Called by the canceller between its stamp and cancel(): only this test's
// own check of itself sets it, to hold the canceller until the work ended.
std::function<void()> holdCancellerForTesting;

// Runs `work` (which returns whether its result said Cancelled) on this
// thread, and `cancel` on another after `delay`.
Landing cancelDuring(const std::function<bool()> &work, const std::function<void()> &cancel, Clock::duration delay)
{
    Clock::time_point cancelledAt{};
    std::atomic<bool> cancelReturned{false};
    std::thread canceller([&] {
        std::this_thread::sleep_for(delay);
        cancelledAt = Clock::now();
        if (holdCancellerForTesting) {
            holdCancellerForTesting();
        }
        cancel();
        cancelReturned.store(true, std::memory_order_release);
    });
    const bool cancelled = work();
    const bool cancelReturnedFirst = cancelReturned.load(std::memory_order_acquire);
    const Clock::time_point returnedAt = Clock::now();
    canceller.join();
    Landing landing;
    landing.cancelled = cancelled;
    landing.cancelReturnedFirst = cancelReturnedFirst;
    landing.latencyMs = ms(returnedAt - cancelledAt);
    return landing;
}

// The longest a cancel may take to land: a step of a long loop, not the
// rest of the work. Scaled with the machine's pace so a slow runner does
// not fail it, yet far under what an unchecked loop takes.
double allowedMs(double wholeMs)
{
    return std::max(250.0, wholeMs / 4.0);
}

double worstLatencyMs = 0.0;
int triesTooLate = 0;

// Each share of the work is one sample, judged on its best try. A try
// whose result is not Cancelled measured nothing, for one of two reasons:
// - the work was finished before the cancel took effect (cancel() had not
//   returned when the work did);
// - cancel() returned first, but the work had passed its last check for
//   a cancel by then, or it missed the cancel.
// Either way the sample is tried again with half the delay, so that more
// of the work is still to do when the cancel comes, down to a cancel at
// once. Every sample ends with a result that says Cancelled, or fails: it
// is never skipped.
// A landing over the limit is tried again, up to three times: a busy
// machine delays one try, an unchecked loop is slow on every one.
void checkLandings(const std::string &what, double wholeMs, const std::function<Landing(Clock::duration)> &run)
{
    constexpr int SlowTries = 3;
    constexpr int EarlierTries = 8;
    for (const double share : {0.1, 0.3, 0.5}) {
        const std::string at = what + " cancelled at " + std::to_string(static_cast<int>(share * 100)) + " %";
        double delayMs = wholeMs * share;
        double bestMs = -1.0;
        int slowTries = 0;
        int earlierTries = 0;
        int finishedFirst = 0;
        int notCancelledThoughInTime = 0;
        while (slowTries < SlowTries && earlierTries < EarlierTries) {
            const Landing landing = run(std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(delayMs)));
            if (!landing.cancelled) {
                ++(landing.cancelReturnedFirst ? notCancelledThoughInTime : finishedFirst);
                ++triesTooLate;
                ++earlierTries;
                // The last try cancels at once.
                delayMs = earlierTries + 1 >= EarlierTries ? 0.0 : delayMs / 2.0;
                continue;
            }
            check(landing.restHolds, at + ": the result says Cancelled, but not all a cancelled one must");
            bestMs = bestMs < 0.0 ? landing.latencyMs : std::min(bestMs, landing.latencyMs);
            if (bestMs <= allowedMs(wholeMs)) {
                break;
            }
            ++slowTries;
        }
        if (bestMs < 0.0) {
            check(false, at + ": the result is not Cancelled in " + std::to_string(EarlierTries) + " tries, the last cancelled at once ("
                             + std::to_string(finishedFirst) + " ended before the cancel took effect, "
                             + std::to_string(notCancelledThoughInTime) + " after cancel() had returned; " + std::to_string(wholeMs)
                             + " ms in all)");
            continue;
        }
        check(bestMs <= allowedMs(wholeMs),
              at + ": took " + std::to_string(bestMs) + " ms to land at best of " + std::to_string(SlowTries) + " tries, more than "
                  + std::to_string(allowedMs(wholeMs)));
        worstLatencyMs = std::max(worstLatencyMs, bestMs);
        std::cout << at << ": landed in " << bestMs << " ms (whole " << wholeMs << " ms";
        if (earlierTries > 0) {
            std::cout << ", after " << finishedFirst << " tries that ended before the cancel and " << notCancelledThoughInTime
                      << " that ended after it, uncancelled";
        }
        std::cout << ")\n";
    }
}

void aGridFinishStopsWhenCancelled(const std::vector<float> &track)
{
    BeatGridAnalyzer whole(Rate);
    whole.feed(track);
    const auto start = Clock::now();
    const BeatGridAnalysis full = whole.finish();
    const double wholeMs = ms(Clock::now() - start);
    check(full.error == AnalysisError::None && !full.beats.empty(), "grid: the uncancelled run gives a grid");
    checkLandings("grid finish", wholeMs, [&](Clock::duration delay) {
        BeatGridAnalyzer analyzer(Rate);
        analyzer.feed(track);
        BeatGridAnalysis result;
        Landing landing = cancelDuring([&] { result = analyzer.finish(); return result.error == AnalysisError::Cancelled; },
                                       [&] { analyzer.cancel(); }, delay);
        // Spent: asked again, still cancelled.
        landing.restHolds = result.beats.empty() && analyzer.finish().error == AnalysisError::Cancelled;
        return landing;
    });
}

void aKeyFinishStopsWhenCancelled(const std::vector<float> &track)
{
    KeyAnalyzer whole(Rate);
    whole.feed(track);
    const auto start = Clock::now();
    const KeyAnalysis full = whole.finish();
    const double wholeMs = ms(Clock::now() - start);
    check(full.error == AnalysisError::None, "key: the uncancelled run gives a key");
    checkLandings("key finish", wholeMs, [&](Clock::duration delay) {
        KeyAnalyzer analyzer(Rate);
        analyzer.feed(track);
        KeyAnalysis result;
        Landing landing = cancelDuring([&] { result = analyzer.finish(); return result.error == AnalysisError::Cancelled; },
                                       [&] { analyzer.cancel(); }, delay);
        landing.restHolds = analyzer.finish().error == AnalysisError::Cancelled;
        return landing;
    });
}

void anAnalyzerFinishStopsWhenCancelled(const std::vector<float> &track)
{
    Analyzer whole(Rate);
    whole.feed(track);
    const auto start = Clock::now();
    const Analysis full = whole.finish();
    const double wholeMs = ms(Clock::now() - start);
    check(full.grid.error == AnalysisError::None && full.key.error == AnalysisError::None, "analyzer: the uncancelled run gives a grid and a key");
    checkLandings("analyzer finish", wholeMs, [&](Clock::duration delay) {
        Analyzer analyzer(Rate);
        analyzer.feed(track);
        Analysis result;
        Landing landing = cancelDuring(
            [&] {
                result = analyzer.finish();
                return result.grid.error == AnalysisError::Cancelled || result.key.error == AnalysisError::Cancelled
                    || result.waveform.error == AnalysisError::Cancelled;
            },
            [&] { analyzer.cancel(); }, delay);
        landing.restHolds = result.grid.error == AnalysisError::Cancelled && result.key.error == AnalysisError::Cancelled
            && result.waveform.error == AnalysisError::Cancelled && result.grid.beats.empty();
        return landing;
    });
}

void aMixFinishStopsWhenCancelled(const std::vector<float> &track)
{
    const BeatGridAnalysis grid = analyzeBeatGrid(track, Rate);
    MixMeter whole(Rate);
    whole.feed(track);
    const auto start = Clock::now();
    const MixMeasures full = whole.finish(grid.beats);
    const double wholeMs = ms(Clock::now() - start);
    check(full.error == AnalysisError::None, "mix: the uncancelled run measures");
    checkLandings("mix finish", wholeMs, [&](Clock::duration delay) {
        MixMeter meter(Rate);
        meter.feed(track);
        MixMeasures result;
        Landing landing = cancelDuring([&] { result = meter.finish(grid.beats); return result.error == AnalysisError::Cancelled; },
                                       [&] { meter.cancel(); }, delay);
        landing.restHolds = meter.finish(grid.beats).error == AnalysisError::Cancelled;
        return landing;
    });
}

// One feed() of the whole track, cancelled while it runs: it returns
// early, and finish() then gives Cancelled.
void aFeedStopsWhenCancelled(const std::vector<float> &track)
{
    Analyzer whole(Rate);
    const auto start = Clock::now();
    whole.feed(track);
    const double wholeMs = ms(Clock::now() - start);
    checkLandings("analyzer feed", wholeMs, [&](Clock::duration delay) {
        Analyzer analyzer(Rate);
        // feed() says nothing itself, and finish() after it is cancelled
        // whenever the cancel came: a feed is measured only where cancel()
        // returned before it did.
        Landing landing = cancelDuring([&] { analyzer.feed(track); return true; }, [&] { analyzer.cancel(); }, delay);
        landing.cancelled = landing.cancelReturnedFirst;
        const Analysis result = analyzer.finish();
        landing.restHolds = result.grid.error == AnalysisError::Cancelled && result.key.error == AnalysisError::Cancelled
            && result.waveform.error == AnalysisError::Cancelled;
        return landing;
    });
}

// Cancelled before anything is fed: nothing is worked on, and every
// finish() says Cancelled, before any other error.
void aCancelBeforeAnythingIsFinal()
{
    const std::vector<float> second(Rate, 0.1f);
    {
        BeatGridAnalyzer grid(Rate);
        grid.cancel();
        grid.feed(second);
        check(grid.finish().error == AnalysisError::Cancelled, "grid cancelled first: Cancelled");
        BeatGridAnalyzer noRate(0);
        noRate.cancel();
        check(noRate.finish().error == AnalysisError::Cancelled, "grid without a rate, cancelled: Cancelled before NoSampleRate");
    }
    {
        KeyAnalyzer key(Rate);
        key.cancel();
        check(key.finish().error == AnalysisError::Cancelled, "key cancelled with nothing fed: Cancelled before NoSamples");
    }
    {
        WaveformMeter waveform(Rate);
        waveform.feed(second);
        waveform.cancel();
        const Waveform w = waveform.finish();
        check(w.error == AnalysisError::Cancelled && w.entries.empty(), "waveform cancelled: Cancelled and no entries");
    }
    {
        MixMeter mix(Rate);
        mix.cancel();
        check(mix.finish({}).error == AnalysisError::Cancelled, "mix cancelled: Cancelled");
    }
}

// A cancelled analyzer moved stays cancelled; one moved from and then
// cancelled does not touch the one moved to.
void aMoveCarriesTheCancel()
{
    const std::vector<float> second(Rate, 0.1f);
    BeatGridAnalyzer first(Rate);
    first.feed(second);
    first.cancel();
    BeatGridAnalyzer moved(std::move(first));
    check(moved.finish().error == AnalysisError::Cancelled, "a cancelled analyzer moved is still cancelled");
    KeyAnalyzer a(Rate);
    a.cancel();
    KeyAnalyzer b(Rate);
    b = std::move(a);
    check(b.finish().error == AnalysisError::Cancelled, "a cancelled key analyzer move-assigned is still cancelled");
    KeyAnalyzer c(Rate);
    c.feed(second);
    KeyAnalyzer d(std::move(c));
    c.cancel();
    check(d.finish().error != AnalysisError::Cancelled, "cancelling the one moved from leaves the one moved to alone");
}

void theFreeFunctionsTakeAStop(const std::vector<float> &track)
{
    std::stop_source requested;
    requested.request_stop();
    const std::span<const float> some(track.data(), static_cast<std::size_t>(30 * Rate));
    check(analyzeBeatGrid(some, Rate, {}, requested.get_token()).error == AnalysisError::Cancelled, "analyzeBeatGrid with a stop requested: Cancelled");
    check(analyzeKey(some, Rate, requested.get_token()).error == AnalysisError::Cancelled, "analyzeKey with a stop requested: Cancelled");
    check(measureWaveform(some, Rate, requested.get_token()).error == AnalysisError::Cancelled, "measureWaveform with a stop requested: Cancelled");
    check(measureMix(some, Rate, {}, requested.get_token()).error == AnalysisError::Cancelled, "measureMix with a stop requested: Cancelled");
    const Analysis all = analyze(some, Rate, {}, requested.get_token());
    check(all.grid.error == AnalysisError::Cancelled && all.key.error == AnalysisError::Cancelled && all.waveform.error == AnalysisError::Cancelled,
          "analyze with a stop requested: Cancelled everywhere");
    check(analyzeBeatGrid(some, Rate, {}, std::stop_token{}).error == AnalysisError::None, "analyzeBeatGrid with the default stop works");

    // Asked for from another thread while the call runs.
    const auto start = Clock::now();
    (void)analyze(track, Rate);
    const double wholeMs = ms(Clock::now() - start);
    checkLandings("analyze with a stop", wholeMs, [&](Clock::duration delay) {
        std::stop_source source;
        Analysis result;
        Landing landing = cancelDuring(
            [&] {
                result = analyze(track, Rate, {}, source.get_token());
                return result.grid.error == AnalysisError::Cancelled || result.key.error == AnalysisError::Cancelled
                    || result.waveform.error == AnalysisError::Cancelled;
            },
            [&] { source.request_stop(); }, delay);
        landing.restHolds = result.grid.error == AnalysisError::Cancelled && result.key.error == AnalysisError::Cancelled
            && result.waveform.error == AnalysisError::Cancelled;
        return landing;
    });
}

void errorStringSaysCancelled()
{
    check(std::string(errorString(AnalysisError::Cancelled)) == "cancelled", "errorString(Cancelled) is \"cancelled\"");
}

// The transform cache: one per thread, nothing until a grid is worked out,
// let go of on request or by policy, and the results the same either way.
void theCacheIsPerThreadAndLetGo(const std::vector<float> &track)
{
    const std::span<const float> some(track.data(), static_cast<std::size_t>(60 * Rate));
    std::thread([&] {
        check(threadCacheBytes() == 0, "cache: a fresh thread holds nothing");
        const BeatGridAnalysis kept = analyzeBeatGrid(some, Rate);
        const std::size_t bytes = threadCacheBytes();
        std::cout << "cache after a grid: " << bytes << " bytes\n";
#ifdef MUSICANALYZE_SMALL_CACHE
        check(bytes == 0, "cache: the small build keeps nothing");
#else
        check(bytes > 0, "cache: a grid leaves the cache with the thread");
#endif
        check(bytes <= 2u * 1024u * 1024u, "cache: at most 2 MiB (" + std::to_string(bytes) + ")");
        std::thread([&] { check(threadCacheBytes() == 0, "cache: another thread does not see this one's"); }).join();
        releaseThreadCache();
        check(threadCacheBytes() == 0, "cache: releaseThreadCache lets go of it");

        BeatGridAnalyzer releasing(Rate, {}, CachePolicy::ReleaseWhenFinished);
        releasing.feed(some);
        const BeatGridAnalysis released = releasing.finish();
        check(threadCacheBytes() == 0, "cache: ReleaseWhenFinished leaves nothing after finish()");
        check(released.beats.size() == kept.beats.size() && released.usualBpm == kept.usualBpm
                  && std::equal(released.beats.begin(), released.beats.end(), kept.beats.begin(),
                                [](const Beat &a, const Beat &b) { return a.timeMs == b.timeMs; }),
              "cache: the grid is the same, kept or let go of");

        BeatGridAnalyzer keeping(Rate, {}, CachePolicy::KeepForThread);
        keeping.feed(some);
        (void)keeping.finish();
#ifdef MUSICANALYZE_SMALL_CACHE
        check(threadCacheBytes() == 0, "cache: the small build keeps nothing after finish()");
#else
        check(threadCacheBytes() > 0, "cache: KeepForThread keeps it after finish()");
#endif

        Analyzer all(Rate, {}, CachePolicy::ReleaseWhenFinished);
        all.feed(some);
        (void)all.finish();
        check(threadCacheBytes() == 0, "cache: an Analyzer with ReleaseWhenFinished leaves nothing");
    }).join();
}

}  // namespace

int main()
{
    const std::vector<float> track = longTrack();
    errorStringSaysCancelled();
    aCancelBeforeAnythingIsFinal();
    aMoveCarriesTheCancel();
    theCacheIsPerThreadAndLetGo(track);
    theFreeFunctionsTakeAStop(track);
    aFeedStopsWhenCancelled(track);
    aGridFinishStopsWhenCancelled(track);
    aKeyFinishStopsWhenCancelled(track);
    anAnalyzerFinishStopsWhenCancelled(track);
    aMixFinishStopsWhenCancelled(track);
    std::cout << "worst landing: " << worstLatencyMs << " ms\n";
    std::cout << "tries that measured nothing (not Cancelled, tried again earlier): " << triesTooLate << '\n';
    if (failures > 0) {
        std::cout << failures << " checks failed\n";
        return 1;
    }
    std::cout << "all checks passed\n";
    return 0;
}
