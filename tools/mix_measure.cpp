// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The mix measures of one audio file, as Matching's listen pass takes
// them (gui/mix_fit_listen.hpp: the analysis decoder, the memory gate,
// musicanalyze::MixMeter), on a grid from a file. For holding the
// measure to a reference made elsewhere, and for timing it.
//
//   mix_measure <audio file> <grid file>
//
// The grid file: one beat a line, its time in ms first, then a tab and
// its place in the bar (1 to 4, or 0 where not known; the column may be
// left out). A line that does not read so is reported, and the run
// ends with exit code 2. Prints one JSON line: error, lag, spread, without_body, steady,
// offset, beat, low_end, onset, bar, groove (5 bands of 96), and seconds (the time decoding
// and measuring took). Exit code 1 when the file could not be decoded,
// 2 on a wrong call.

#include <QCoreApplication>

#include <chrono>
#include <clocale>
#include <cstdio>
#include <fstream>
#include <locale>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/beat_grid.hpp"
#include "gui/mix_fit_listen.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace
{

std::string number(const std::optional<double> &value)
{
    if (!value) {
        return "null";
    }
    char text[64];
    std::snprintf(text, sizeof text, "%.4f", *value);
    return text;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    if (argc != 3) {
        std::fprintf(stderr, "usage: mix_measure <audio file> <grid file>\n");
        return 2;
    }
    const std::string audio = argv[1];
    std::ifstream gridFile(seabass::pathFromUtf8(argv[2]));
    if (!gridFile) {
        std::fprintf(stderr, "cannot read %s\n", argv[2]);
        return 2;
    }
    std::vector<seabass::domain::Beat> beats;
    std::string line;
    int lineNumber = 0;
    while (std::getline(gridFile, line)) {
        ++lineNumber;
        if (line.empty()) {
            continue;
        }
        std::istringstream fields(line);
        fields.imbue(std::locale::classic());
        seabass::domain::Beat beat;
        std::string rest;
        const bool time = static_cast<bool>(fields >> beat.timeMs);
        const bool place = time && static_cast<bool>(fields >> beat.beatInBar);
        if (!time || (!place && !fields.eof()) || (place && (fields >> rest))) {
            std::fprintf(stderr, "%s:%d: not a beat (time in ms, then its place in the bar): %s\n", argv[2], lineNumber,
                         line.c_str());
            return 2;
        }
        if (!place) {
            beat.beatInBar = 0;
        }
        beats.push_back(beat);
    }
    const auto started = std::chrono::steady_clock::now();
    const seabass::application::CancellationToken cancel;
    const std::optional<musicanalyze::MixMeasures> m = seabass::gui::listenForMix(audio, beats, cancel);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (!m) {
        std::printf("{\"error\":\"not decoded\",\"seconds\":%.3f}\n", seconds);
        return 1;
    }
    std::string groove = "[";
    for (std::size_t band = 0; band < m->groove.size(); ++band) {
        groove += band == 0 ? "[" : ",[";
        for (std::size_t step = 0; step < m->groove[band].size(); ++step) {
            char text[32];
            std::snprintf(text, sizeof text, "%s%.6f", step == 0 ? "" : ",", m->groove[band][step]);
            groove += text;
        }
        groove += "]";
    }
    groove += "]";
    std::printf("{\"error\":\"%s\",\"lag\":%s,\"spread\":%s,\"without_body\":%.4f,\"steady\":%s,\"offset\":%.3f,"
                "\"beat\":%.4f,\"low_end\":%s,\"onset\":%s,\"bar\":%s,\"seconds\":%.3f,\"groove\":%s}\n",
                m->error.c_str(), number(m->kickLagMs).c_str(), number(m->kickSpreadMs).c_str(), m->kickWithoutBodyShare,
                m->kickSteady ? "true" : "false", m->gridOffsetMs, m->beatMs, number(m->kickLowEndMs).c_str(),
                number(m->kickOnsetMs).c_str(), m->barKnown ? "true" : "false", seconds, groove.c_str());
    return 0;
}
