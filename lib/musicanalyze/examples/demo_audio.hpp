// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: BSD-2-Clause

// Made-up audio for the examples, so they run without a file: kicks on
// the beat, hats between them and a steady A minor chord (A, C, E) for a
// key to be read from. In a program of your own this is where a decoder
// gives mono float samples, full scale 1.0.

#pragma once

#include <cmath>
#include <cstddef>
#include <numbers>
#include <vector>

namespace demo
{

inline constexpr int SampleRateHz = 44100;

// `seconds` of a track at `bpm`, its first kick at 0 ms.
inline std::vector<float> track(double bpm, double seconds)
{
    std::vector<float> mono(std::size_t(seconds * SampleRateHz), 0.0f);
    const double beat = 60.0 / bpm;
    const double pi = std::numbers::pi;
    for (std::size_t i = 0; i < mono.size(); ++i) {
        const double t = double(i) / SampleRateHz;
        const double sinceBeat = std::fmod(t, beat);
        const double sinceOff = std::fmod(t + beat / 2.0, beat);
        const double kick = std::sin(2.0 * pi * (50.0 * sinceBeat + 60.0 * (1.0 - std::exp(-30.0 * sinceBeat)) / 30.0)) * std::exp(-12.0 * sinceBeat);
        const double hat = std::sin(2.0 * pi * 7000.0 * sinceOff) * std::exp(-90.0 * sinceOff);
        const double chord = std::sin(2.0 * pi * 220.0 * t) + std::sin(2.0 * pi * 261.63 * t) + std::sin(2.0 * pi * 329.63 * t);
        mono[i] = float(0.6 * kick + 0.2 * hat + 0.1 * chord);
    }
    return mono;
}

}  // namespace demo
