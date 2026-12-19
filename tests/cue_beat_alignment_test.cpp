// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// domain::measureCuesAgainstBeats, offBeatWithin and cuesAlignedToBeats: a
// cue is measured against the nearest beat, a millisecond or less is on
// the beat, the tolerance is applied afterwards, a cue further off than
// the tolerance stays where it was put, a loop keeps its length unless
// putting each end on its own beat changes it by under an eighth of a
// beat (#257), and cues all off by one amount are said to be.

#include <cassert>
#include <cmath>
#include <iostream>
#include <random>

#include "domain/cue_beat_alignment.hpp"

using namespace seabass::domain;

namespace
{

CuePoint cue(double ms, double loopEndMs = 0.0)
{
    CuePoint c;
    c.kind = CuePoint::Kind::Hot;
    c.positionMs = ms;
    c.isLoop = loopEndMs > 0.0;
    c.loopEndMs = loopEndMs;
    return c;
}

bool closeTo(double a, double b)
{
    return std::abs(a - b) < 1e-9;
}

}  // namespace

int main()
{
    // 120 BPM from 100 ms: a beat every 500 ms.
    std::vector<double> beats;
    for (int i = 0; i < 64; ++i) {
        beats.push_back(100.0 + 500.0 * i);
    }

    // 1. On the beat, a hair off (how it is stored), 8 ms late, 12 ms
    //    early, half a beat off, before the first beat and after the last.
    {
        const std::vector<CuePoint> cues = {cue(1100.0),  cue(1600.7), cue(2108.0), cue(2588.0),
                                            cue(3350.0),  cue(40.0),   cue(40000.0)};
        const CueBeatAlignment a = measureCuesAgainstBeats(cues, beats);
        assert(a.points.size() == 7);
        assert(closeTo(a.points[0].offMs, 0.0) && closeTo(a.points[0].beatMs, 1100.0));
        assert(closeTo(a.points[1].offMs, 0.7));
        assert(closeTo(a.points[2].offMs, 8.0) && closeTo(a.points[2].beatMs, 2100.0));
        assert(closeTo(a.points[3].offMs, -12.0) && closeTo(a.points[3].beatMs, 2600.0) && "early: negative");
        assert(closeTo(std::abs(a.points[4].offMs), 250.0));
        assert(closeTo(a.points[5].offMs, -60.0) && closeTo(a.points[5].beatMs, 100.0) && "against the first beat");
        assert(closeTo(a.points[6].beatMs, 100.0 + 500.0 * 63) && "against the last beat");
        assert(!a.sameOffset);

        // The tolerance decides what is listed, with nothing measured again.
        assert(offBeatWithin(a, 5.0).empty() && "0.7 ms is how it was stored, 8 ms is past 5");
        const auto ten = offBeatWithin(a, 10.0);
        assert(ten.size() == 1 && ten[0].cueIndex == 2);
        const auto twenty = offBeatWithin(a, 20.0);
        assert(twenty.size() == 2 && twenty[1].cueIndex == 3);
        assert(offBeatWithin(a, 100.0).size() == 3 && "the one before the first beat too, not the off-beat one");

        const std::vector<CuePoint> aligned = cuesAlignedToBeats(cues, a, 20.0);
        assert(closeTo(aligned[0].positionMs, 1100.0) && closeTo(aligned[1].positionMs, 1600.7) && "on the beat: untouched");
        assert(closeTo(aligned[2].positionMs, 2100.0) && closeTo(aligned[3].positionMs, 2600.0));
        assert(closeTo(aligned[4].positionMs, 3350.0) && "put off the beat on purpose: stays");
        assert(closeTo(aligned[5].positionMs, 40.0) && closeTo(aligned[6].positionMs, 40000.0) && "past the tolerance: stay");
        std::cout << "case 1 (measured once, listed and aligned by the tolerance) OK\n";
    }

    // 2. Loops. One whose start is 6 ms late and whose end is on no beat
    //    (a three-quarter-beat loop): it keeps its length, and its end is
    //    not measured, so no tolerance lists it (#257). One whose start
    //    and end are each a few ms off their own beats: each goes to its
    //    beat. One on the beat with only its end off.
    {
        const std::vector<CuePoint> cues = {cue(1106.0, 1481.0), cue(2104.0, 4097.0), cue(5100.0, 6107.0)};
        const CueBeatAlignment a = measureCuesAgainstBeats(cues, beats);
        assert(a.points.size() == 5 && !a.points[1].loopEnd && a.points[1].cueIndex == 1);
        assert(offBeatWithin(a, 250.0).size() == 4 && "the three-quarter loop's end is on no beat of its own");
        const std::vector<CuePoint> aligned = cuesAlignedToBeats(cues, a, 20.0);
        assert(closeTo(aligned[0].positionMs, 1100.0) && closeTo(aligned[0].loopEndMs, 1475.0) && "the length is kept");
        assert(closeTo(aligned[1].positionMs, 2100.0) && closeTo(aligned[1].loopEndMs, 4100.0) && "both onto their beats");
        assert(closeTo(aligned[2].positionMs, 5100.0) && closeTo(aligned[2].loopEndMs, 6100.0) && "only the end moves");
        assert(aligned[0].isLoop && aligned[1].isLoop);
        std::cout << "case 2 (loops: the length kept, or each end onto its own beat) OK\n";
    }

    // 2a. An end that is on its beat stays there when the start moves
    //     (#256): four beats with the start 7 ms early, one beat with the
    //     start 6 ms late. An end a hair off its beat, as it is stored, goes
    //     exactly onto it, or it would add up with every repeat.
    //     Start and end off by the same amount: both onto their beats. A
    //     start too far off to be moved: the loop stays.
    {
        const std::vector<CuePoint> cues = {cue(1093.0, 3100.0), cue(4106.0, 4600.0), cue(5109.0, 7100.9),
                                            cue(8107.0, 10107.0), cue(11150.0, 13100.0), cue(14101.9, 16101.3)};
        const CueBeatAlignment a = measureCuesAgainstBeats(cues, beats);
        assert(a.points.size() == 12 && !a.sameOffset);
        const std::vector<CuePoint> aligned = cuesAlignedToBeats(cues, a, 20.0);
        const std::vector<CuePoint> expected = {cue(1100.0, 3100.0), cue(4100.0, 4600.0), cue(5100.0, 7100.0),
                                                cue(8100.0, 10100.0), cue(11150.0, 13100.0), cue(14100.0, 16100.0)};
        for (std::size_t i = 0; i < cues.size(); ++i) {
            std::cout << "  loop " << aligned[i].positionMs << " to " << aligned[i].loopEndMs << "\n" << std::flush;
            assert(closeTo(aligned[i].positionMs, expected[i].positionMs) && closeTo(aligned[i].loopEndMs, expected[i].loopEndMs));
        }
        std::cout << "case 2a (a loop's end on its beat stays there) OK\n";
    }

    // 2c. A loop that starts between two beats on purpose and ends on one:
    //     with a tolerance wide enough to move its start, it keeps its
    //     length. Not so one that starts under an eighth of a beat off.
    for (const double bpm : {120.0, 174.0}) {
        const double beat = 60000.0 / bpm;
        std::vector<double> grid;
        for (int i = 0; i < 64; ++i) {
            grid.push_back(100.0 + beat * i);
        }
        for (const double length : {0.75, 1.75, 1.5}) {
            const double end = 100.0 + 20.0 * beat;
            const std::vector<CuePoint> cues = {cue(end - length * beat, end)};
            const CuePoint aligned = cuesAlignedToBeats(cues, measureCuesAgainstBeats(cues, grid), 250.0)[0];
            std::cout << "  " << bpm << " BPM, " << length << " beats: " << (aligned.loopEndMs - aligned.positionMs) / beat << " now\n"
                      << std::flush;
            assert(std::abs(aligned.positionMs - cues[0].positionMs) > 80.0 && "its start moves");
            assert(std::abs(aligned.loopEndMs - aligned.positionMs - length * beat) < 1e-6 && "and the length stays");
        }
        const std::vector<CuePoint> closeTo = {cue(100.0 + 8.12 * beat, 100.0 + 12.0 * beat), cue(100.0 + 8.13 * beat, 100.0 + 12.0 * beat)};
        const std::vector<CuePoint> aligned = cuesAlignedToBeats(closeTo, measureCuesAgainstBeats(closeTo, grid), 250.0);
        assert(std::abs(aligned[0].loopEndMs - closeTo[0].loopEndMs) < 1e-6 && "under an eighth: the end stays");
        assert(std::abs(aligned[1].loopEndMs - (closeTo[1].loopEndMs - 0.13 * beat)) < 1e-6 && "over it: the end goes along");
    }
    std::cout << "case 2c (a loop that starts between the beats keeps its length) OK\n";

    // 2b. Short loops, which have no beat of their own to end on: an
    //     eighth of a beat starting on the beat is not listed at all (its
    //     end is no cue point off a beat), and one starting 6 ms late moves
    //     as a whole. Neither is ever closed up. A loop of a whole beat
    //     less a few ms does end on a beat of its own.
    {
        const std::vector<CuePoint> cues = {cue(1100.0, 1162.5), cue(2106.0, 2121.0), cue(3100.0, 3594.0)};
        const CueBeatAlignment a = measureCuesAgainstBeats(cues, beats);
        assert(a.points.size() == 4 && "only the third loop's end is measured");
        assert(a.points[3].loopEnd && a.points[3].cueIndex == 2 && closeTo(a.points[3].offMs, -6.0));
        assert(offBeatWithin(a, 100.0).size() == 2 && "the late start and the near-whole-beat end");
        const std::vector<CuePoint> aligned = cuesAlignedToBeats(cues, a, 100.0);
        assert(closeTo(aligned[0].positionMs, 1100.0) && closeTo(aligned[0].loopEndMs, 1162.5) && "untouched");
        assert(closeTo(aligned[1].positionMs, 2100.0) && closeTo(aligned[1].loopEndMs, 2115.0) && "moved whole, 15 ms long still");
        assert(closeTo(aligned[2].positionMs, 3100.0) && closeTo(aligned[2].loopEndMs, 3600.0));
        for (const CuePoint &c : aligned) {
            assert(c.loopEndMs > c.positionMs && "no loop is closed up");
        }
        std::cout << "case 2b (short loops keep their length and are never closed up) OK\n";
    }

    // 2d. How much would the loop's length change, each end on its own
    //     beat? Under an eighth of a beat: each end goes there. Otherwise
    //     the loop keeps its length, whatever the tolerance (#257): a loop
    //     of three quarters of a beat does not become a whole beat.
    {
        // Sebastian's two: a three-quarter loop with its start 2 ms off,
        // and one starting on its beat, ending 125 ms before the next.
        const std::vector<CuePoint> cues = {cue(1102.0, 1477.0), cue(2100.0, 2475.0), cue(3103.0, 3546.0),
                                            cue(4100.0, 4537.5), cue(5104.0, 6062.0)};
        const CueBeatAlignment a = measureCuesAgainstBeats(cues, beats);
        // Measured: every start, and the ends whose beat the loop can take
        // without changing by an eighth: 3546 (0.89 of a beat, 54 ms off
        // the beat, 57 ms longer put there), 6062 (1.92 beats, 38 ms off its
        // beat 6100, 42 ms longer put there). Not the three-quarter ends,
        // nor the seven-eighth one (62.5 ms, an eighth exactly, not under).
        assert(a.points.size() == 7);
        assert(a.points[3].loopEnd && a.points[3].cueIndex == 2 && closeTo(a.points[3].beatMs, 3600.0));
        assert(a.points[6].loopEnd && a.points[6].cueIndex == 4 && closeTo(a.points[6].beatMs, 6100.0));
        // Listed at 250 ms: what aligning touches, nothing else.
        const auto listed = offBeatWithin(a, 250.0);
        assert(listed.size() == 5 && "three starts, two ends; no end of a loop that keeps its length");
        for (const CueBeatDistance &point : listed) {
            assert(!(point.loopEnd && (point.cueIndex == 0 || point.cueIndex == 1 || point.cueIndex == 3)));
        }
        // At 130 ms and at 250: the three-quarter loops stay three quarters.
        for (const double tolerance : {130.0, 250.0}) {
            const std::vector<CuePoint> aligned = cuesAlignedToBeats(cues, a, tolerance);
            assert(closeTo(aligned[0].positionMs, 1100.0) && closeTo(aligned[0].loopEndMs, 1475.0) && "moved whole by its 2 ms");
            assert(closeTo(aligned[1].positionMs, 2100.0) && closeTo(aligned[1].loopEndMs, 2475.0) && "not touched at all");
            assert(closeTo(aligned[2].positionMs, 3100.0) && closeTo(aligned[2].loopEndMs, 3600.0) && "each end onto its own beat");
            assert(closeTo(aligned[3].positionMs, 4100.0) && closeTo(aligned[3].loopEndMs, 4537.5) && "seven eighths stay");
            assert(closeTo(aligned[4].positionMs, 5100.0) && closeTo(aligned[4].loopEndMs, 6100.0) && "each end onto its own beat");
        }
        // At the default 20 ms the same loops: the 2 ms start moves, whole;
        // the 54 and 38 ms ends are past the tolerance and go along.
        const std::vector<CuePoint> at20 = cuesAlignedToBeats(cues, a, 20.0);
        assert(closeTo(at20[0].positionMs, 1100.0) && closeTo(at20[0].loopEndMs, 1475.0));
        assert(closeTo(at20[2].positionMs, 3100.0) && closeTo(at20[2].loopEndMs, 3543.0) && "the end goes along by the start's 3 ms");
        assert(closeTo(at20[4].positionMs, 5100.0) && closeTo(at20[4].loopEndMs, 6058.0));
        std::cout << "case 2d (a loop's length changes by under an eighth of a beat, or the loop keeps it; the list "
                     "follows) OK\n";
    }

    // 2e. Only one end of the loop within the tolerance. A start that
    //     stays: its end does not move by an eighth of a beat or more
    //     alone. A start that moves: an end within the tolerance before
    //     that move or after it goes onto its beat, and nothing is listed
    //     by the next measurement.
    {
        std::vector<double> grid;
        for (int i = 0; i < 64; ++i) {
            grid.push_back(315.0 * i + 282.1);
        }
        // Start 134.9 ms late, end 124.8 ms late, at 130 ms: a beat of
        // 315 ms, an eighth of it 39.
        const std::vector<CuePoint> wide = {cue(grid[27] + 134.9, grid[31] + 124.8)};
        const CueBeatAlignment a = measureCuesAgainstBeats(wide, grid);
        const CuePoint stays = cuesAlignedToBeats(wide, a, 130.0)[0];
        std::cout << "  135 and 125 ms late at 130: " << stays.positionMs << " to " << stays.loopEndMs << "\n" << std::flush;
        assert(closeTo(stays.positionMs, wide[0].positionMs) && closeTo(stays.loopEndMs, wide[0].loopEndMs));
        assert(offBeatWithin(a, 130.0).empty() && "and the list says so");
        const CuePoint both = cuesAlignedToBeats(wide, a, 135.0)[0];
        assert(closeTo(both.positionMs, grid[27]) && closeTo(both.loopEndMs, grid[31]) && offBeatWithin(a, 135.0).size() == 2);

        // Start 11.2 late and end 22.5 late at the default 20 ms; start 10
        // early and end 15 late; start 10 early and end 25 late, which is
        // 35 off after the move and keeps the length.
        const std::vector<CuePoint> cues = {cue(1111.2, 3122.5), cue(5090.0, 7115.0), cue(9090.0, 11125.0)};
        const CueBeatAlignment before = measureCuesAgainstBeats(cues, beats);
        const std::vector<CuePoint> aligned = cuesAlignedToBeats(cues, before, 20.0);
        const std::vector<CuePoint> expected = {cue(1100.0, 3100.0), cue(5100.0, 7100.0), cue(9100.0, 11135.0)};
        for (std::size_t i = 0; i < cues.size(); ++i) {
            std::cout << "  loop " << aligned[i].positionMs << " to " << aligned[i].loopEndMs << "\n" << std::flush;
            assert(closeTo(aligned[i].positionMs, expected[i].positionMs) && closeTo(aligned[i].loopEndMs, expected[i].loopEndMs));
        }
        assert(offBeatWithin(before, 20.0).size() == 4 && "three starts and the end 15 off; no point past the tolerance");
        assert(offBeatWithin(measureCuesAgainstBeats(aligned, beats), 20.0).empty() && "nothing listed again");
        std::cout << "case 2e (one end of a loop within the tolerance) OK\n";
    }

    // 2f. Random loops on steady and uneven grids, any length and the
    //     usual ones, at four tolerances: the list is empty after aligning,
    //     only listed tracks change, no length changes by an eighth of a
    //     beat or more, loops of half a beat and less keep theirs exactly.
    {
        std::mt19937 random(257);
        const auto between = [&](double low, double high) { return low + (high - low) * (random() / 4294967296.0); };
        int moved = 0;
        for (int round = 0; round < 100000; ++round) {
            const double beat = 60000.0 / between(70.0, 190.0);
            const double uneven = round % 2 == 0 ? 0.0 : beat * 0.04;
            std::vector<double> grid = {between(1.0, beat)};
            while (grid.size() < 24) {
                grid.push_back(grid.back() + beat + between(-uneven, uneven));
            }
            const double lengths[] = {1.0 / 32, 1.0 / 16, 1.0 / 8, 0.25, 0.5, 0.75, 1.0, 1.5, 2.0, 4.0, 8.0};
            const std::size_t which = random() % 14;
            const double length = which < 11 ? lengths[which] * beat : between(1.0, 9.0 * beat);
            const double off = round % 3 == 0 ? between(-30.0, 30.0) : between(-0.5, 0.5) * beat;
            const double start = std::max(0.5, grid[random() % 12] + off);
            const double endOff = which < 5 || random() % 4 == 0 ? 0.0 : between(-40.0, 40.0);
            const std::vector<CuePoint> cues = {cue(start, start + std::max(1.0, length + endOff))};
            const CueBeatAlignment a = measureCuesAgainstBeats(cues, grid);
            for (const double tolerance : {20.0, 60.0, 130.0, 250.0}) {
                const CuePoint now = cuesAlignedToBeats(cues, a, tolerance)[0];
                const double was = cues[0].loopEndMs - cues[0].positionMs;
                const double change = std::abs(now.loopEndMs - now.positionMs - was);
                const bool changed = now.positionMs != cues[0].positionMs || now.loopEndMs != cues[0].loopEndMs;
                assert(now.loopEndMs > now.positionMs && "never closed up or turned round");
                assert(change < a.points[0].beatLengthMs / 8.0 + 1e-6);
                assert((which >= 5 || change < 1e-6) && "half a beat and less keeps its length");
                assert(changed == !offBeatWithin(a, tolerance).empty() && "listed is what changes");
                assert(offBeatWithin(measureCuesAgainstBeats({now}, grid), tolerance).empty() && "nothing listed again");
                moved += changed ? 1 : 0;
            }
        }
        assert(moved > 100000);
        std::cout << "case 2f (random loops: " << moved << " aligned, none listed again) OK\n";
    }

    // 3. Every cue 26 ms late, as against a grid that is itself shifted:
    //    said, so nobody moves them all off the music. One of them on the
    //    beat among others off by different amounts: not said.
    {
        const CueBeatAlignment shifted = measureCuesAgainstBeats({cue(1126.0), cue(4126.4), cue(9125.2)}, beats);
        assert(shifted.sameOffset);
        const CueBeatAlignment mixed = measureCuesAgainstBeats({cue(1126.0), cue(4108.0), cue(9100.0)}, beats);
        assert(!mixed.sameOffset);
        const CueBeatAlignment one = measureCuesAgainstBeats({cue(1126.0), cue(4100.0)}, beats);
        assert(!one.sameOffset && "one cue off is no pattern");
        std::cout << "case 3 (cues all off by one amount) OK\n";
    }

    // 3b. A cue whose beat is the very start of the track is never moved
    //     there (Engine reads a main cue at 0 as none): neither listed
    //     nor moved.
    {
        std::vector<double> fromZero;
        for (int i = 0; i < 16; ++i) {
            fromZero.push_back(500.0 * i);
        }
        const std::vector<CuePoint> cues = {cue(6.0), cue(506.0)};
        const CueBeatAlignment a = measureCuesAgainstBeats(cues, fromZero);
        const auto listed = offBeatWithin(a, 20.0);
        assert(listed.size() == 1 && listed[0].cueIndex == 1);
        const std::vector<CuePoint> aligned = cuesAlignedToBeats(cues, a, 20.0);
        assert(closeTo(aligned[0].positionMs, 6.0) && closeTo(aligned[1].positionMs, 500.0));
        std::cout << "case 3b (no cue is moved onto the very start) OK\n";
    }

    // 4. No grid to speak of: nothing measured, nothing moved.
    {
        const std::vector<CuePoint> cues = {cue(1108.0)};
        const CueBeatAlignment none = measureCuesAgainstBeats(cues, {});
        assert(none.points.empty() && !none.sameOffset);
        assert(measureCuesAgainstBeats(cues, {100.0}).points.empty());
        assert(closeTo(cuesAlignedToBeats(cues, none, 20.0)[0].positionMs, 1108.0));
        std::cout << "case 4 (a grid of fewer than two beats) OK\n";
    }
    return 0;
}
