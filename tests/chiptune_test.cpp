// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The game's synthesiser: a known note has the length and the period it
// should, a muted mixer is silent, an unmuted one is not, tunes loop.

#include "gui/chiptune.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <vector>

using namespace seabass::gui::game;

namespace
{
int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

// Average distance between rising zero crossings, in samples.
double measuredPeriod(const std::vector<int16_t> &samples)
{
    std::vector<size_t> crossings;
    for (size_t i = 1; i < samples.size(); ++i) {
        if (samples[i - 1] < 0 && samples[i] >= 0) {
            crossings.push_back(i);
        }
    }
    if (crossings.size() < 3) {
        return 0.0;
    }
    return static_cast<double>(crossings.back() - crossings.front()) / static_cast<double>(crossings.size() - 1);
}

bool allZero(const std::vector<int16_t> &v)
{
    return std::all_of(v.begin(), v.end(), [](int16_t s) { return s == 0; });
}
} // namespace

int main()
{
    check(std::abs(noteFrequency(69) - 440.0) < 1e-9, "A4 is 440 Hz");
    check(std::abs(noteFrequency(81) - 880.0) < 1e-6, "A5 is 880 Hz");

    // A4 for half a second: length and period.
    const std::vector<int16_t> a4 = renderNote(Wave::Square, 440.0, 0.5, 0.8, 0.5, kSampleRate);
    check(a4.size() == static_cast<size_t>(std::lround(0.5 * kSampleRate)), "note length is seconds times rate");
    const double period = measuredPeriod(a4);
    check(std::abs(period - kSampleRate / 440.0) < 0.6, "square A4 period is about 50.1 samples");
    check(a4.front() == 0 && a4.back() == 0, "a note starts and ends at zero");
    check(!allZero(a4), "a note is not silent");

    const std::vector<int16_t> tri = renderNote(Wave::Triangle, 220.0, 0.5, 0.8, 0.5, kSampleRate);
    check(std::abs(measuredPeriod(tri) - kSampleRate / 220.0) < 1.0, "triangle A3 period");
    const std::vector<int16_t> noise = renderNote(Wave::Noise, 440.0, 0.1, 0.8, 0.5, kSampleRate);
    check(!allZero(noise), "noise is not silent");
    check(noise == renderNote(Wave::Noise, 440.0, 0.1, 0.8, 0.5, kSampleRate), "noise is deterministic");

    // Every tune and every effect makes sound.
    check(tuneCount() >= 4, "title tune and three level tunes");
    check(!allZero(renderTune(titleTune())), "title tune");
    for (int level = 0; level < 6; ++level) {
        const std::vector<int16_t> t = renderTune(levelTune(level));
        check(t.size() > static_cast<size_t>(kSampleRate), "level tune is longer than a second");
        check(!allZero(t), "level tune is not silent");
    }
    for (const Effect e : {Effect::Pop, Effect::Pearl, Effect::Powerup, Effect::Hit, Effect::LevelEnd, Effect::Shoot, Effect::Select, Effect::GameOver}) {
        check(!allZero(renderEffect(e)), "effect is not silent");
    }

    // The mixer: muted is silence, unmuted is not, the tune loops.
    ChiptuneMixer mixer;
    mixer.setTune(a4);
    std::vector<int16_t> out(4096, 123);
    mixer.mix(out.data(), static_cast<qint64>(out.size()));
    check(!allZero(out), "unmuted mixer makes sound");

    mixer.setMuted(true);
    mixer.playEffect(renderEffect(Effect::Pop));
    std::fill(out.begin(), out.end(), static_cast<int16_t>(123));
    mixer.mix(out.data(), static_cast<qint64>(out.size()));
    check(allZero(out), "muted mixer is silent");

    mixer.setMuted(false);
    // a4 is 11025 samples; read past the end and still get sound.
    for (int i = 0; i < 6; ++i) {
        mixer.mix(out.data(), static_cast<qint64>(out.size()));
    }
    check(!allZero(out), "the tune loops");
    check(mixer.tunePlaying(), "tune keeps playing");

    mixer.stopTune();
    check(!mixer.tunePlaying(), "stopTune stops it");

    if (failures == 0) {
        std::cout << "chiptune_test: all good\n";
    }
    return failures == 0 ? 0 : 1;
}
