// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/cue_beat_alignment.hpp"

#include <algorithm>
#include <cmath>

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

// The points aligning puts onto their beats. What is listed and what is
// written both come from here, so the two cannot differ.
std::vector<CueBeatDistance> pointsPutOnBeats(const CueBeatAlignment &alignment, double toleranceMs)
{
    std::vector<CueBeatDistance> put;
    const CueBeatDistance *start = nullptr;
    for (const CueBeatDistance &point : alignment.points) {
        if (!point.loopEnd) {
            start = &point;
            if (counts(point, toleranceMs)) {
                put.push_back(point);
            }
            continue;
        }
        bool goes = false;
        if (start && counts(*start, toleranceMs)) {
            // The start moves, and the loop's length changes by what its
            // end is off after that move: under an eighth of a beat, or
            // the end was not measured. Looked at before the move and
            // after it: an end left within the tolerance would be listed
            // by the next measurement.
            goes = std::min(std::abs(point.offMs), std::abs(point.offMs - start->offMs)) <= toleranceMs;
        } else if (start) {
            // The start stays, so the end's own move is all of the change.
            goes = counts(point, toleranceMs) && std::abs(point.offMs) < start->beatLengthMs / 8.0;
        }
        if (goes) {
            put.push_back(point);
        }
    }
    return put;
}

}  // namespace

CueBeatAlignment measureCuesAgainstBeats(const std::vector<CuePoint> &cues, const std::vector<double> &beatsMs)
{
    CueBeatAlignment alignment;
    if (beatsMs.size() < 2) {
        return alignment;
    }
    const auto measure = [&](std::size_t index, bool loopEnd, double ms, double beat) {
        const auto next = std::upper_bound(beatsMs.begin(), beatsMs.end(), beat);
        const double length = next == beatsMs.end() ? beat - beatsMs[beatsMs.size() - 2] : *next - beat;
        alignment.points.push_back({index, loopEnd, ms, beat, ms - beat, length});
    };
    for (std::size_t i = 0; i < cues.size(); ++i) {
        measure(i, false, cues[i].positionMs, nearestBeat(beatsMs, cues[i].positionMs));
        // A loop's end has a beat of its own when the loop, put with its
        // start on the start's beat, ends under an eighth of a beat from
        // one: that beat. Any other loop was put between the beats on
        // purpose (three quarters of a beat, a loop shorter than a beat)
        // and keeps its length, whatever the tolerance (#257). Its end is
        // not measured, so it is not listed either.
        if (cues[i].isLoop && cues[i].loopEndMs > cues[i].positionMs) {
            const CueBeatDistance start = alignment.points.back();
            const double endAfter = start.beatMs + (cues[i].loopEndMs - cues[i].positionMs);
            const double endBeat = nearestBeat(beatsMs, endAfter);
            if (endBeat > start.beatMs && std::abs(endAfter - endBeat) < start.beatLengthMs / 8.0) {
                measure(i, true, cues[i].loopEndMs, endBeat);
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
    std::vector<CueBeatDistance> listed = pointsPutOnBeats(alignment, toleranceMs);
    // A loop's end on its beat, or past the tolerance, only goes along
    // with its start, which is listed.
    std::erase_if(listed, [&](const CueBeatDistance &point) { return !counts(point, toleranceMs); });
    return listed;
}

std::vector<CuePoint> cuesAlignedToBeats(std::vector<CuePoint> cues, const CueBeatAlignment &alignment, double toleranceMs)
{
    const std::vector<CuePoint> original = cues;
    for (const CueBeatDistance &point : pointsPutOnBeats(alignment, toleranceMs)) {
        if (point.cueIndex >= cues.size()) {
            continue;
        }
        CuePoint &cue = cues[point.cueIndex];
        if (point.loopEnd) {
            cue.loopEndMs = point.beatMs;
            continue;
        }
        // A loop keeps its length, unless its end's own point follows.
        if (cue.isLoop && cue.loopEndMs > 0.0) {
            cue.loopEndMs = std::max(0.0, cue.loopEndMs + point.beatMs - point.positionMs);
        }
        cue.positionMs = point.beatMs;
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
