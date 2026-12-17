// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: BSD-2-Clause

// One track, fed in pieces as a decoder gives them: make an Analyzer,
// feed() every piece in order, finish() once, look at each part's error,
// then read the tempo, the first beat and the key.

#include <musicanalyze/analysis.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <span>
#include <vector>

#include "demo_audio.hpp"

int main()
{
    const std::vector<float> audio = demo::track(128.0, 30.0);

    musicanalyze::Analyzer analyzer(demo::SampleRateHz);
    // Pieces of any length, in order. The analyzer copies what it needs,
    // so a decoder may reuse its buffer as soon as feed() returns.
    const std::span<const float> all(audio);
    for (std::size_t at = 0; at < all.size(); at += 4096) {
        analyzer.feed(all.subspan(at, std::min<std::size_t>(4096, all.size() - at)));
    }
    const musicanalyze::Analysis found = analyzer.finish();

    // Each part says for itself why it has no result. A grid with no
    // error and no beats is a track with no beat (speech, ambience).
    if (!found.grid.isValid()) {
        std::fprintf(stderr, "no grid: %s\n", musicanalyze::errorString(found.grid.error));
        return 1;
    }
    if (found.grid.beats.empty()) {
        std::fprintf(stderr, "no beat found\n");
        return 1;
    }
    std::printf("tempo: %.2f BPM, first beat at %.1f ms, %zu beats\n", found.grid.usualBpm, found.grid.beats.front().timeMs,
                found.grid.beats.size());
    if (found.key.isValid() && found.key.key) {
        std::printf("key: %s\n", musicanalyze::keyName(*found.key.key).c_str());
    }

    // The made-up track is at 128 BPM.
    return std::abs(found.grid.usualBpm - 128.0) < 0.5 ? 0 : 1;
}
