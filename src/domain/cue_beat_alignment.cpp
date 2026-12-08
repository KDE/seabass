// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/cue_beat_alignment.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

namespace seabass::domain
{

namespace
{

// Two offsets are one offset when they are this close: a cue cut to whole
// milliseconds against a grid kept in samples.
constexpr double SameOffsetWithinMs = 1.5;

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
    // Never onto the very start of the track: Engine reads a main cue at
    // 0 as none, so a cue moved there would be lost.
    return off > CueOnBeatWithinMs && off <= toleranceMs && point.beatMs > 0.0;
}

}  // namespace

CueBeatAlignment measureCuesAgainstBeats(const std::vector<CuePoint> &cues, const std::vector<double> &beatsMs)
{
    CueBeatAlignment alignment;
    if (beatsMs.size() < 2) {
        return alignment;
    }
    const auto measure = [&](std::size_t index, bool loopEnd, double ms) {
        const double beat = nearestBeat(beatsMs, ms);
        const auto next = std::upper_bound(beatsMs.begin(), beatsMs.end(), beat);
        const double length = next == beatsMs.end() ? beat - beatsMs[beatsMs.size() - 2] : *next - beat;
        alignment.points.push_back({index, loopEnd, ms, beat, ms - beat, length});
    };
    for (std::size_t i = 0; i < cues.size(); ++i) {
        measure(i, false, cues[i].positionMs);
        // A loop's end is measured only where it has a beat of its own,
        // and that is decided by how much the loop's LENGTH would change
        // with each end on its own beat: under an eighth of a beat, and
        // the ends are two cue points on two beats; otherwise the loop was
        // put between the beats on purpose (three quarters of a beat, a
        // loop shorter than a beat), keeps its length and goes with its
        // start, whatever the tolerance (#257). An end that is not
        // measured is not listed either: aligning will not touch it.
        if (cues[i].isLoop && cues[i].loopEndMs > cues[i].positionMs) {
            const double startBeat = nearestBeat(beatsMs, cues[i].positionMs);
            const double endBeat = nearestBeat(beatsMs, cues[i].loopEndMs);
            const auto next = std::upper_bound(beatsMs.begin(), beatsMs.end(), startBeat);
            const double beatLength = next == beatsMs.end() ? startBeat - beatsMs[beatsMs.size() - 2] : *next - startBeat;
            const double lengthChange = (endBeat - startBeat) - (cues[i].loopEndMs - cues[i].positionMs);
            if (endBeat > startBeat && std::abs(lengthChange) < beatLength / 8.0) {
                measure(i, true, cues[i].loopEndMs);
            }
        }
    }
    // The starts that are off their beat: all by one amount?
    int off = 0;
    double least = 0.0;
    double most = 0.0;
    for (const CueBeatDistance &point : alignment.points) {
        if (point.loopEnd || std::abs(point.offMs) <= CueOnBeatWithinMs) {
            continue;
        }
        least = off == 0 ? point.offMs : std::min(least, point.offMs);
        most = off == 0 ? point.offMs : std::max(most, point.offMs);
        ++off;
    }
    alignment.sameOffset = off >= 2 && most - least <= SameOffsetWithinMs;
    return alignment;
}

std::vector<CueBeatDistance> offBeatWithin(const CueBeatAlignment &alignment, double toleranceMs)
{
    std::vector<CueBeatDistance> listed;
    for (const CueBeatDistance &point : alignment.points) {
        if (counts(point, toleranceMs)) {
            listed.push_back(point);
        }
    }
    return listed;
}

std::vector<CuePoint> cuesAlignedToBeats(std::vector<CuePoint> cues, const CueBeatAlignment &alignment, double toleranceMs)
{
    const std::vector<CuePoint> original = cues;
    // By cue: how far its start moved, whether its end went onto a beat of
    // its own, and the beat an end already on one is exactly on.
    std::vector<double> startMove(cues.size(), 0.0);
    std::vector<bool> endOnItsOwn(cues.size(), false);
    std::vector<std::optional<double>> endBeat(cues.size());
    for (const CueBeatDistance &point : alignment.points) {
        if (point.cueIndex >= cues.size()) {
            continue;
        }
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
            cues[point.cueIndex].positionMs = std::max(0.0, point.beatMs);
        }
    }
    // An end measured and a hair off its beat goes exactly onto it when
    // the start moves, or what it is off adds up with every repeat. Every
    // other end that did not go onto a beat of its own keeps the loop's
    // length: it moves by the start's amount.
    for (std::size_t i = 0; i < cues.size(); ++i) {
        if (cues[i].isLoop && startMove[i] != 0.0 && !endOnItsOwn[i] && cues[i].loopEndMs > 0.0) {
            cues[i].loopEndMs = std::max(0.0, endBeat[i] ? *endBeat[i] : cues[i].loopEndMs + startMove[i]);
        }
    }
    // Never a loop closed up or turned round: such a loop goes back to
    // where it was, both ends.
    for (std::size_t i = 0; i < cues.size(); ++i) {
        if (cues[i].isLoop && cues[i].loopEndMs <= cues[i].positionMs) {
            cues[i].positionMs = original[i].positionMs;
            cues[i].loopEndMs = original[i].loopEndMs;
        }
    }
    return cues;
}

}  // namespace seabass::domain
