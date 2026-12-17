// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: BSD-2-Clause

// Stopping an analysis from another thread, as a Cancel button does.
//
// An analyzer or meter: cancel() is the one call that may come from any
// thread, also while feed() or finish() runs. The work stops within a
// fraction of a second, finish() gives AnalysisError::Cancelled, and the
// analyzer is spent: the next track needs a new one.
//
// A free function such as analyze(): it takes a std::stop_token, which a
// std::jthread hands to its function; request_stop() on the jthread
// stops the analysis the same way.

#include <musicanalyze/analysis.hpp>

#include <chrono>
#include <cstdio>
#include <stop_token>
#include <thread>
#include <vector>

#include "demo_audio.hpp"

using namespace std::chrono_literals;

int main()
{
    // Ten seconds of audio, fed over and over: a stream as long as a
    // live set, which the worker would take a long time to get through.
    const std::vector<float> piece = demo::track(128.0, 10.0);

    musicanalyze::Analyzer analyzer(demo::SampleRateHz);
    musicanalyze::Analysis fromAnalyzer;
    std::jthread worker([&] {
        for (int i = 0; i < 360; ++i) {  // an hour
            analyzer.feed(piece);        // ignored once cancelled
        }
        fromAnalyzer = analyzer.finish();
    });
    std::this_thread::sleep_for(200ms);
    analyzer.cancel();  // from this thread, while the worker feeds
    worker.join();
    // The analyzer must not be destroyed while cancel() may still run: it
    // lives here, past the join.

    // The same for analyze(), with the stop of a jthread: five minutes of
    // audio, stopped a little after the analysis began.
    const std::vector<float> longer = demo::track(128.0, 300.0);
    musicanalyze::Analysis fromFunction;
    std::jthread analyzing([&](std::stop_token stop) { fromFunction = musicanalyze::analyze(longer, demo::SampleRateHz, {}, stop); });
    std::this_thread::sleep_for(50ms);
    analyzing.request_stop();
    analyzing.join();

    std::printf("Analyzer::cancel(): %s\n", musicanalyze::errorString(fromAnalyzer.grid.error));
    std::printf("analyze() with a stop: %s\n", musicanalyze::errorString(fromFunction.grid.error));
    const bool both = fromAnalyzer.grid.error == musicanalyze::AnalysisError::Cancelled
        && fromFunction.grid.error == musicanalyze::AnalysisError::Cancelled;
    return both ? 0 : 1;
}
