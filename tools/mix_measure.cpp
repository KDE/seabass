// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The mix measures of one audio file, as Matching's listen pass takes
// them (gui/mix_fit_listen.hpp: the analysis decoder, the memory gate,
// musicanalyze::experimental::MixMeter), on a grid from a file. For holding the
// measure to a reference made elsewhere, and for timing it.
//
//   mix_measure [--stats] <audio file> <grid file>
//
// The grid file: one beat a line, its time in ms first, then a tab and
// its place in the bar (1 to 4, or 0 where not known; the column may be
// left out). A line that does not read so is reported, and the run
// ends with exit code 2. Prints one JSON line: error, lag, spread, without_body, steady,
// offset, beat, low_end, onset, bar, on_beat, groove (5 bands of 96), and seconds (the time decoding
// and measuring took). With --stats, also what the rules that refuse a
// grid as "grid does not fit" measured (MixGridFit), on a refused result
// too, so refusals can be counted at another threshold: kicks_within_reach,
// kicks_on_the_beat, low_on_the_beat, low_in_both_places,
// band_on_the_beat (5 bands; null where not reached) and refused_by (the
// rules that refused the grid: reach, lookout, low_end, on_beat). Exit
// code 1 when the file could not be decoded, 2 on a wrong call.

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

// A share to six significant digits: a ratio can be far under 0.0001.
std::string share(const std::optional<double> &value)
{
    if (!value) {
        return "null";
    }
    char text[64];
    std::snprintf(text, sizeof text, "%.6g", *value);
    return text;
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    std::setlocale(LC_NUMERIC, "C");
    const bool stats = argc == 4 && std::string(argv[1]) == "--stats";
    if (argc != 3 && !stats) {
        std::fprintf(stderr, "usage: mix_measure [--stats] <audio file> <grid file>\n");
        return 2;
    }
    const std::string audio = argv[stats ? 2 : 1];
    const char *gridPath = argv[stats ? 3 : 2];
    std::ifstream gridFile(seabass::pathFromUtf8(gridPath));
    if (!gridFile) {
        std::fprintf(stderr, "cannot read %s\n", gridPath);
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
            std::fprintf(stderr, "%s:%d: not a beat (time in ms, then its place in the bar): %s\n", gridPath, lineNumber,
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
    const std::optional<musicanalyze::experimental::MixMeasures> m = seabass::gui::listenForMix(audio, beats, cancel);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (!m) {
        std::printf("{\"error\":\"not decoded\",\"seconds\":%.3f}\n", seconds);
        return 1;
    }
    // No groove prints as all zeros, as it always did.
    const musicanalyze::experimental::GrooveProfile profile = m->groove.value_or(musicanalyze::experimental::GrooveProfile{});
    std::string groove = "[";
    for (std::size_t band = 0; band < profile.size(); ++band) {
        groove += band == 0 ? "[" : ",[";
        for (std::size_t step = 0; step < profile[band].size(); ++step) {
            char text[32];
            std::snprintf(text, sizeof text, "%s%.6f", step == 0 ? "" : ",", profile[band][step]);
            groove += text;
        }
        groove += "]";
    }
    groove += "]";
    std::string fit;
    if (stats) {
        const musicanalyze::experimental::MixGridFit &f = m->gridFit;
        fit = ",\"kicks_within_reach\":" + share(f.kicksWithinReach) + ",\"kicks_on_the_beat\":"
              + share(f.kicksOnTheBeat) + ",\"low_on_the_beat\":" + share(f.lowOnTheBeat)
              + ",\"low_in_both_places\":" + share(f.lowInBothPlaces) + ",\"band_on_the_beat\":[";
        for (std::size_t band = 0; band < f.bandOnTheBeat.size(); ++band) {
            fit += (band == 0 ? "" : ",") + share(f.bandOnTheBeat[band]);
        }
        fit += "],\"refused_by\":[";
        std::string by;
        using musicanalyze::experimental::GridRefusal;
        for (const auto &[refusal, name] : {std::pair{GridRefusal::AtReachEdge, "reach"}, std::pair{GridRefusal::KicksFurtherOut, "lookout"},
                                            std::pair{GridRefusal::LowEndHalfBeatOut, "low_end"},
                                            std::pair{GridRefusal::OnBeatRatio, "on_beat"}}) {
            if (musicanalyze::experimental::hasRefusal(f.refusals, refusal)) {
                by += std::string(by.empty() ? "" : ",") + "\"" + name + "\"";
            }
        }
        fit += by + "]";
    }
    std::printf("{\"error\":\"%s\",\"lag\":%s,\"spread\":%s,\"without_body\":%.4f,\"steady\":%s,\"offset\":%.3f,"
                "\"beat\":%.4f,\"low_end\":%s,\"onset\":%s,\"bar\":%s,\"on_beat\":%s%s,\"seconds\":%.3f,\"groove\":%s}\n",
                musicanalyze::errorString(m->error), number(m->kickLagMs).c_str(), number(m->kickSpreadMs).c_str(), m->kickWithoutBodyShare,
                m->isKickSteady ? "true" : "false", m->gridOffsetMs, m->beatIntervalMs, number(m->kickLowEndMs).c_str(),
                number(m->kickOnsetMs).c_str(), m->hasDownbeat ? "true" : "false", share(m->gridOnBeatRatio).c_str(), fit.c_str(), seconds, groove.c_str());
    return 0;
}
