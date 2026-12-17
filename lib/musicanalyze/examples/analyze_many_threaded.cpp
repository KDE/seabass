// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: BSD-2-Clause

// A collection analyzed on several threads at once. Each worker takes the
// next track, makes an Analyzer for it on its own thread, feeds it and
// finishes it there. Nothing of the library is shared between the
// workers, so nothing of it needs a lock: the one mutex guards this
// program's own list of results. A worker that is done lets go of the
// transform cache the library keeps on its thread.
//
// The three rules this follows:
//   - every function of the library is reentrant;
//   - one analyzer or meter belongs to one thread at a time;
//   - results are plain values, readable on any thread.
// Never share one analyzer between threads; cancel() is the one call that
// may come from another (see cancel_from_another_thread.cpp).

#include <musicanalyze/analysis.hpp>
#include <musicanalyze/cache.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "demo_audio.hpp"

namespace
{

struct Result
{
    double madeBpm = 0.0;
    musicanalyze::Analysis analysis;
};

}  // namespace

int main()
{
    // The collection: the tempo each made-up track is made at.
    const std::vector<double> tracks = {120.0, 124.0, 126.0, 128.0, 130.0, 132.0, 136.0, 140.0};

    std::atomic<std::size_t> next{0};
    std::mutex resultsMutex;  // guards `results`, not the library
    std::vector<Result> results;
    std::atomic<int> cacheLeftOver{0};

    {
        std::vector<std::jthread> workers;
        const unsigned count = std::clamp(std::thread::hardware_concurrency(), 1u, 4u);
        for (unsigned w = 0; w < count; ++w) {
            workers.emplace_back([&] {
                for (std::size_t i = next++; i < tracks.size(); i = next++) {
                    // Decoding is the caller's; here it is made up.
                    const std::vector<float> audio = demo::track(tracks[i], 20.0);
                    // Made on the thread that uses it.
                    musicanalyze::Analyzer analyzer(demo::SampleRateHz);
                    analyzer.feed(audio);
                    Result result{tracks[i], analyzer.finish()};
                    const std::lock_guard lock(resultsMutex);
                    results.push_back(std::move(result));
                }
                // The worker is done with analyses: free what the library
                // keeps on this thread (about 0.9 MB). A pool thread that
                // goes on to the next track would keep it instead.
                musicanalyze::releaseThreadCache();
                if (musicanalyze::threadCacheBytes() != 0) {
                    ++cacheLeftOver;
                }
            });
        }
    }  // the jthreads join here

    // Every worker has joined: the results are plain values, read here.
    int wrong = 0;
    std::sort(results.begin(), results.end(), [](const Result &a, const Result &b) { return a.madeBpm < b.madeBpm; });
    for (const Result &r : results) {
        const bool ok = r.analysis.grid.isValid() && std::abs(r.analysis.grid.usualBpm - r.madeBpm) < 0.5;
        std::printf("made at %.0f BPM: found %.2f BPM%s\n", r.madeBpm, r.analysis.grid.usualBpm, ok ? "" : "  WRONG");
        wrong += ok ? 0 : 1;
    }
    if (results.size() != tracks.size() || cacheLeftOver != 0) {
        std::fprintf(stderr, "%zu of %zu tracks analyzed, %d threads kept a cache\n", results.size(), tracks.size(), int(cacheLeftOver));
        return 1;
    }
    return wrong == 0 ? 0 : 1;
}
