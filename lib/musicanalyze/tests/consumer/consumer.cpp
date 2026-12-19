// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// A program built against an installed musicanalyze: the headers it was
// compiled with and the library it runs with say the same version, and
// an analysis runs from start to end.

#include <musicanalyze/analysis.hpp>
#include <musicanalyze/version.hpp>

#include <cstdio>
#include <cstring>
#include <vector>

int main()
{
    if (std::strcmp(musicanalyze::version(), EXPECTED_VERSION) != 0) {
        std::fprintf(stderr, "the library says %s, the install was %s\n", musicanalyze::version(), EXPECTED_VERSION);
        return 1;
    }
    if (musicanalyze::versionNumber() != MUSICANALYZE_VERSION) {
        std::fprintf(stderr, "the library is 0x%x, its headers 0x%x\n", musicanalyze::versionNumber(), MUSICANALYZE_VERSION);
        return 1;
    }

    // Ten seconds of a click every half second.
    const int rate = 44100;
    std::vector<float> audio(static_cast<std::size_t>(rate) * 10, 0.0f);
    for (std::size_t at = 0; at < audio.size(); at += rate / 2) {
        for (std::size_t i = 0; i < 64 && at + i < audio.size(); ++i) {
            audio[at + i] = 0.8f;
        }
    }
    musicanalyze::Analyzer analyzer(rate);
    analyzer.feed(audio);
    const musicanalyze::Analysis found = analyzer.finish();
    if (!found.grid.isValid()) {
        std::fprintf(stderr, "no grid: %s\n", musicanalyze::errorString(found.grid.error));
        return 1;
    }
    std::printf("musicanalyze %s: %zu beats in ten seconds of clicks\n", musicanalyze::version(), found.grid.beats.size());
    return 0;
}
