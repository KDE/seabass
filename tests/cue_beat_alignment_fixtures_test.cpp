// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Align Cue Points over every loop of the rekordbox fixtures, the rule
// before #257 beside the rule after it (#257: a loop's end goes onto a
// beat of its own only where the loop's length changes by under an
// eighth of a beat; before, a loop of three quarters of a beat or longer
// had its end measured whatever that did to its length). At the default
// tolerance of 20 ms nothing may differ for any loop in the fixtures: the
// change is for wide tolerances. Printed side by side, loop by loop, at
// 20 and at 250 ms, so the difference the change makes can be read.
//
// The rule before is kept here, in this file only, as the comparison;
// the product has the rule after.
//
// usage: cue_beat_alignment_fixtures_test [more PIONEER roots...]

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "domain/cue_beat_alignment.hpp"
#include "domain/track.hpp"
#include "domain/track_analysis.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"

namespace fs = std::filesystem;
using seabass::domain::CueBeatAlignment;
using seabass::domain::CueBeatDistance;
using seabass::domain::CueOnBeatWithinMs;
using seabass::domain::CuePoint;

namespace legacy
{

// cue_beat_alignment.cpp as of fb6e32dc, before #257.
double nearestBeat(const std::vector<double> &beats, double ms)
{
    const auto after = std::lower_bound(beats.begin(), beats.end(), ms);
    if (after == beats.end()) {
        return beats.back();
    }
    if (after == beats.begin()) {
        return *after;
    }
    const double before = *(after - 1);
    return ms - before <= *after - ms ? before : *after;
}

bool counts(const CueBeatDistance &point, double toleranceMs)
{
    const double off = std::abs(point.offMs);
    return off > CueOnBeatWithinMs && off <= toleranceMs && point.beatMs > 0.0;
}

CueBeatAlignment measure(const std::vector<CuePoint> &cues, const std::vector<double> &beatsMs)
{
    CueBeatAlignment alignment;
    if (beatsMs.size() < 2) {
        return alignment;
    }
    const auto measureOne = [&](std::size_t index, bool loopEnd, double ms) {
        const double beat = nearestBeat(beatsMs, ms);
        const auto next = std::upper_bound(beatsMs.begin(), beatsMs.end(), beat);
        const double length = next == beatsMs.end() ? beat - beatsMs[beatsMs.size() - 2] : *next - beat;
        alignment.points.push_back({index, loopEnd, ms, beat, ms - beat, length});
    };
    for (std::size_t i = 0; i < cues.size(); ++i) {
        measureOne(i, false, cues[i].positionMs);
        if (cues[i].isLoop && cues[i].loopEndMs > cues[i].positionMs) {
            const double startBeat = nearestBeat(beatsMs, cues[i].positionMs);
            const double endBeat = nearestBeat(beatsMs, cues[i].loopEndMs);
            const auto next = std::upper_bound(beatsMs.begin(), beatsMs.end(), startBeat);
            const bool ownBeat = endBeat > startBeat
                                 && (next == beatsMs.end() || endBeat > *next
                                     || cues[i].loopEndMs - cues[i].positionMs >= 0.75 * (*next - startBeat));
            if (ownBeat) {
                measureOne(i, true, cues[i].loopEndMs);
            }
        }
    }
    return alignment;
}

std::vector<CuePoint> align(std::vector<CuePoint> cues, const CueBeatAlignment &alignment, double toleranceMs)
{
    const std::vector<CuePoint> original = cues;
    std::vector<double> startMove(cues.size(), 0.0);
    std::vector<bool> endOnItsOwn(cues.size(), false);
    std::vector<std::optional<double>> endBeat(cues.size());
    std::vector<double> staysBelow(cues.size(), 0.0);
    for (const CueBeatDistance &point : alignment.points) {
        if (point.loopEnd && std::abs(point.offMs) <= CueOnBeatWithinMs) {
            endBeat[point.cueIndex] = point.beatMs;
            continue;
        }
        if (!counts(point, toleranceMs)) {
            continue;
        }
        if (point.loopEnd) {
            cues[point.cueIndex].loopEndMs = std::max(0.0, point.beatMs);
            endOnItsOwn[point.cueIndex] = true;
        } else {
            startMove[point.cueIndex] = point.beatMs - point.positionMs;
            staysBelow[point.cueIndex] = point.beatLengthMs / 8.0;
            cues[point.cueIndex].positionMs = std::max(0.0, point.beatMs);
        }
    }
    for (std::size_t i = 0; i < cues.size(); ++i) {
        if (cues[i].isLoop && startMove[i] != 0.0 && !endOnItsOwn[i] && cues[i].loopEndMs > 0.0) {
            const bool stays = endBeat[i] && std::abs(startMove[i]) < staysBelow[i];
            cues[i].loopEndMs = std::max(0.0, stays ? *endBeat[i] : cues[i].loopEndMs + startMove[i]);
        }
    }
    for (std::size_t i = 0; i < cues.size(); ++i) {
        if (cues[i].isLoop && cues[i].loopEndMs <= cues[i].positionMs) {
            cues[i].positionMs = original[i].positionMs;
            cues[i].loopEndMs = original[i].loopEndMs;
        }
    }
    return cues;
}

}  // namespace legacy

namespace
{

std::string span(const CuePoint &cue)
{
    char text[64];
    std::snprintf(text, sizeof text, "%.1f-%.1f", cue.positionMs, cue.loopEndMs);
    return text;
}

bool same(const CuePoint &a, const CuePoint &b)
{
    return std::abs(a.positionMs - b.positionMs) < 1e-6 && std::abs(a.loopEndMs - b.loopEndMs) < 1e-6;
}

struct Tally
{
    int loops = 0;
    int differAt20 = 0;
    int differAt250 = 0;
    int listedBeforeOnly = 0;  // a loop end the old rule listed and the new does not
};

void compare(const std::string &pioneer, Tally &tally)
{
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(pioneer);
    for (const seabass::domain::Track &track : reader.readAll()) {
        bool hasLoop = false;
        for (const CuePoint &cue : track.cues) {
            hasLoop = hasLoop || (cue.isLoop && cue.loopEndMs > cue.positionMs);
        }
        if (!hasLoop) {
            continue;
        }
        std::vector<double> beats;
        for (const seabass::domain::Beat &beat : seabass::infrastructure::rekordbox::readTrackAnalysis(pioneer, track.sourceId).beats) {
            beats.push_back(beat.timeMs);
        }
        if (beats.size() < 2) {
            continue;
        }
        const CueBeatAlignment before = legacy::measure(track.cues, beats);
        const CueBeatAlignment after = seabass::domain::measureCuesAgainstBeats(track.cues, beats);
        for (const double tolerance : {20.0, 250.0}) {
            const std::vector<CuePoint> was = legacy::align(track.cues, before, tolerance);
            const std::vector<CuePoint> is = seabass::domain::cuesAlignedToBeats(track.cues, after, tolerance);
            for (std::size_t i = 0; i < track.cues.size(); ++i) {
                if (!track.cues[i].isLoop || track.cues[i].loopEndMs <= track.cues[i].positionMs) {
                    continue;
                }
                if (tolerance == 20.0) {
                    ++tally.loops;
                }
                const bool differs = !same(was[i], is[i]);
                std::cout << "  " << seabass::pathToUtf8(seabass::pathFromUtf8(pioneer).parent_path().filename()) << " | " << track.title << " | loop "
                          << span(track.cues[i]) << " | " << static_cast<int>(tolerance) << " ms: before " << span(was[i])
                          << ", after " << span(is[i]) << (differs ? "  DIFFERS" : "") << "\n";
                if (differs) {
                    (tolerance == 20.0 ? tally.differAt20 : tally.differAt250) += 1;
                }
            }
        }
        // Ends the old rule listed (at the widest tolerance) and the new
        // does not: three-quarter loops and the like.
        const auto listedEnds = [](const CueBeatAlignment &a) {
            int n = 0;
            for (const CueBeatDistance &point : seabass::domain::offBeatWithin(a, 250.0)) {
                n += point.loopEnd ? 1 : 0;
            }
            return n;
        };
        tally.listedBeforeOnly += std::max(0, listedEnds(before) - listedEnds(after));
    }
}

}  // namespace

int main(int argc, char **argv)
{
    std::vector<std::string> roots;
    const std::string fixtures = std::string(SEABASS_SOURCE_DIR) + "/tests/fixtures/";
    for (const char *root : {"anonymized_library/rekordbox", "one_stick_two_catalogs/rekordbox", "cue-offsets/stick/PIONEER",
                             "testshark_t73/stick/PIONEER"}) {
        roots.push_back(fixtures + root);
    }
    for (int i = 1; i < argc; ++i) {
        roots.emplace_back(argv[i]);
    }
    Tally tally;
    for (const std::string &root : roots) {
        std::error_code ec;
        if (!fs::is_directory(seabass::pathFromUtf8(root), ec)) {
            std::cerr << "no such library: " << root << "\n";
            return 2;
        }
        compare(root, tally);
    }
    std::cout << tally.loops << " loops over " << roots.size() << " libraries; at 20 ms " << tally.differAt20
              << " differ, at 250 ms " << tally.differAt250 << "; loop ends listed before and not after: "
              << tally.listedBeforeOnly << "\n";
    if (tally.loops == 0) {
        std::cerr << "FAILED: no loop in the fixtures, nothing was compared\n";
        return 1;
    }
    if (tally.differAt20 != 0) {
        std::cerr << "FAILED: the default tolerance aligns " << tally.differAt20 << " loop(s) differently\n";
        return 1;
    }
    std::cout << "cue_beat_alignment_fixtures_test: ok\n";
    return 0;
}
