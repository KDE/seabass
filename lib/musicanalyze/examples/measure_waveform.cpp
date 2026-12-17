// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: BSD-2-Clause

// A waveform measured from audio that comes in pieces, on a worker thread
// of its own: the WaveformMeter is made, fed and finished there, and the
// result, a plain value, is read here once the worker has joined.

#include <musicanalyze/waveform.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <span>
#include <thread>
#include <vector>

#include "demo_audio.hpp"

int main()
{
    const std::vector<float> audio = demo::track(128.0, 10.0);

    musicanalyze::Waveform waveform;
    std::jthread([&] {
        musicanalyze::WaveformMeter meter(demo::SampleRateHz);
        const std::span<const float> all(audio);
        for (std::size_t at = 0; at < all.size(); at += 1024) {
            meter.feed(all.subspan(at, std::min<std::size_t>(1024, all.size() - at)));
        }
        waveform = meter.finish();
    }).join();

    if (!waveform.isValid()) {
        std::fprintf(stderr, "no waveform: %s\n", musicanalyze::errorString(waveform.error));
        return 1;
    }
    // 150 entries a second, each with a level for the low, mid and high
    // band and the loudest sample; the first kick is in the first few.
    const std::size_t expected = musicanalyze::waveformEntryCount(audio.size(), demo::SampleRateHz);
    std::printf("%zu entries for %llu samples\n", waveform.entries.size(), static_cast<unsigned long long>(waveform.sampleCount));
    if (waveform.entries.size() != expected) {
        std::fprintf(stderr, "expected %zu entries\n", expected);
        return 1;
    }
    for (std::size_t i = 0; i < std::min<std::size_t>(6, waveform.entries.size()); ++i) {
        const musicanalyze::WaveformEntry &e = waveform.entries[i];
        std::printf("entry %zu: low %.2f mid %.2f high %.2f overall %.2f\n", i, e.low, e.mid, e.high, e.overall);
    }
    return 0;
}
