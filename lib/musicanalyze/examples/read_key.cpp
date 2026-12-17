// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: BSD-2-Clause

// A key read from audio that comes in pieces, on a worker thread of its
// own: the KeyAnalyzer is made, fed and finished there, and the result, a
// plain value, is read here once the worker has joined.

#include <musicanalyze/key.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "demo_audio.hpp"

int main()
{
    const std::vector<float> audio = demo::track(128.0, 30.0);

    musicanalyze::KeyAnalysis found;
    std::jthread([&] {
        musicanalyze::KeyAnalyzer analyzer(demo::SampleRateHz);
        const std::span<const float> all(audio);
        for (std::size_t at = 0; at < all.size(); at += 4096) {
            analyzer.feed(all.subspan(at, std::min<std::size_t>(4096, all.size() - at)));
        }
        found = analyzer.finish();
    }).join();

    if (!found.isValid()) {
        std::fprintf(stderr, "no key: %s\n", musicanalyze::errorString(found.error));
        return 1;
    }
    if (!found.key) {
        std::printf("no key could be read\n");
        return 1;
    }
    // keyName() spells it as DJ libraries do; the margin tells a clear key
    // from a close call.
    const std::string name = musicanalyze::keyName(*found.key);
    std::printf("key: %s (margin %.3f)\n", name.c_str(), found.margin);
    // The demo audio holds an A minor chord, so that is the key to find.
    return name == "Am" ? 0 : 1;
}
