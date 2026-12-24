// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/carry_cues_to_new_grid.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>

#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"

namespace seabass::application
{

namespace
{

// The beat of `beats` within CueCountsAsOnBeatMs of `ms`, the nearest.
std::optional<std::size_t> beatAt(const std::vector<double> &beats, double ms)
{
    const auto after = std::lower_bound(beats.begin(), beats.end(), ms);
    std::optional<std::size_t> best;
    double distance = CueCountsAsOnBeatMs;
    for (auto at = after == beats.begin() ? after : after - 1; at != beats.end() && at <= after; ++at) {
        const double d = std::abs(*at - ms);
        if (d <= distance) {
            distance = d;
            best = static_cast<std::size_t>(at - beats.begin());
        }
    }
    return best;
}

double spacingAt(const std::vector<double> &beats, std::size_t i)
{
    return i + 1 < beats.size() ? beats[i + 1] - beats[i] : beats[i] - beats[i - 1];
}

// The beat of `beats` nearest in time to `ms`.
std::size_t nearestBeat(const std::vector<double> &beats, double ms)
{
    const auto after = std::lower_bound(beats.begin(), beats.end(), ms);
    if (after == beats.begin()) {
        return 0;
    }
    if (after == beats.end()) {
        return beats.size() - 1;
    }
    const auto before = after - 1;
    return static_cast<std::size_t>((ms - *before <= *after - ms ? before : after) - beats.begin());
}

// How far `ms` is from the nearest beat: without end where there is none.
double fromBeat(const std::vector<double> &beats, double ms)
{
    return beats.empty() ? std::numeric_limits<double>::infinity() : std::abs(beats[nearestBeat(beats, ms)] - ms);
}

// A place on `oldBeat`, a little off it, that the new grid has a beat as
// near to: moving it with its beat would take it off that one.
bool staysWhereItIs(double ms, double oldBeat, const std::vector<double> &newBeats)
{
    const double off = std::abs(ms - oldBeat);
    return off > CueOnBeatToleranceMs && fromBeat(newBeats, ms) <= off;
}

// The same for a loop's end. Two ends as far beside their beats as each other
// are one offset of the whole loop, and the start decides for both: judged
// apart, a millisecond could split them and change the loop's length.
bool endStaysWhereItIs(const domain::CuePoint &loop, const std::vector<double> &oldBeats,
                       const std::vector<double> &newBeats)
{
    const auto end = beatAt(oldBeats, loop.loopEndMs);
    if (!end) {
        return false;
    }
    const auto start = beatAt(oldBeats, loop.positionMs);
    if (start
        && std::abs((loop.positionMs - oldBeats[*start]) - (loop.loopEndMs - oldBeats[*end])) <= CueOnBeatToleranceMs) {
        return staysWhereItIs(loop.positionMs, oldBeats[*start], newBeats);
    }
    return staysWhereItIs(loop.loopEndMs, oldBeats[*end], newBeats);
}

// What to add to a beat's number in the old grid to find it in the new
// one. The two grids need not start on the same beat: Analyse again
// finds the track's first beat where rekordbox's grid began a beat
// later, or counts one that rekordbox did not (#247), and then every
// beat is the same beat under another number. Each old beat in the
// stretch both grids cover says which new beat it is, the nearest within
// a quarter of a beat, and the difference in number most of them agree
// on is the track's: at least half of the covered beats, and at least
// eight of them (a grid with fewer than eight beats in the stretch has
// to agree on every one; a track that short is a test's). One beat
// cannot settle it, the first least of all: a first beat 200 ms late,
// which rekordbox's grids have, would give another number or none, and
// a grid at half or double the tempo lines up its first beat with one of
// the other grid's and nothing else. A tie goes to 0 when 0 is among the
// tied, else to nothing. None when the grids do not line up.
std::optional<std::ptrdiff_t> beatOffset(const std::vector<double> &oldBeats, const std::vector<double> &newBeats)
{
    if (newBeats.size() < 2) {
        return std::nullopt;
    }
    std::map<std::ptrdiff_t, std::size_t> votes;
    std::size_t covered = 0;
    for (std::size_t k = 0; k < oldBeats.size(); ++k) {
        const double quarter = spacingAt(oldBeats, k) / 4.0;
        if (oldBeats[k] < newBeats.front() - quarter || oldBeats[k] > newBeats.back() + quarter) {
            continue;
        }
        ++covered;
        const std::size_t nearest = nearestBeat(newBeats, oldBeats[k]);
        if (std::abs(newBeats[nearest] - oldBeats[k]) <= quarter) {
            ++votes[static_cast<std::ptrdiff_t>(nearest) - static_cast<std::ptrdiff_t>(k)];
        }
    }
    if (votes.empty()) {
        return std::nullopt;
    }
    std::size_t most = 0;
    for (const auto &[offset, count] : votes) {
        most = std::max(most, count);
    }
    std::vector<std::ptrdiff_t> tied;
    for (const auto &[offset, count] : votes) {
        if (count == most) {
            tied.push_back(offset);
        }
    }
    std::ptrdiff_t agreed = tied.front();
    if (tied.size() > 1) {
        if (std::find(tied.begin(), tied.end(), 0) == tied.end()) {
            return std::nullopt;
        }
        agreed = 0;
    }
    const std::size_t needed = std::max((covered + 1) / 2, std::min<std::size_t>(8, covered));
    if (votes[agreed] < needed) {
        return std::nullopt;
    }
    return agreed;
}

// The same beat in the new grid, trusted: there, `offset` numbers on, and
// within a quarter of a beat of the old one.
std::optional<std::size_t> sameBeat(const std::vector<double> &oldBeats, const std::vector<double> &newBeats,
                                    std::size_t beat, std::optional<std::ptrdiff_t> offset)
{
    if (!offset) {
        return std::nullopt;
    }
    const std::ptrdiff_t at = static_cast<std::ptrdiff_t>(beat) + *offset;
    if (at < 0 || at >= static_cast<std::ptrdiff_t>(newBeats.size())) {
        return std::nullopt;
    }
    const auto newBeat = static_cast<std::size_t>(at);
    if (std::abs(newBeats[newBeat] - oldBeats[beat]) > spacingAt(oldBeats, beat) / 4.0) {
        return std::nullopt;
    }
    return newBeat;
}

}  // namespace

CueGridPlan planCueGridMoves(const std::vector<domain::CuePoint> &cues, const std::vector<double> &oldBeats,
                             const std::vector<double> &newBeats)
{
    CueGridPlan plan;
    if (oldBeats.size() < 2) {
        return plan;
    }
    const std::optional<std::ptrdiff_t> offset = beatOffset(oldBeats, newBeats);
    bool untrusted = false;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        const domain::CuePoint &cue = cues[i];
        const auto beat = beatAt(oldBeats, cue.positionMs);
        if (!beat) {
            ++plan.offBeat;
            continue;
        }
        const bool startStays = staysWhereItIs(cue.positionMs, oldBeats[*beat], newBeats);
        const auto newBeat = sameBeat(oldBeats, newBeats, *beat, offset);
        // Grids that do not line up move and keep nothing.
        if (!offset || (!newBeat && !startStays)) {
            untrusted = true;
            continue;
        }
        CueGridMove move;
        move.cueIndex = i;
        move.kind = cue.kind;
        move.hotCueNumber = cue.hotCueNumber;
        move.isLoop = cue.isLoop;
        move.color = cue.color;
        move.comment = cue.comment;
        move.beat = *beat;
        // A start that stays may have no beat of its number: the number is
        // still the one its loop's end counts from.
        move.newBeat = *beat + static_cast<std::size_t>(*offset);
        move.startStays = startStays;
        move.oldMs = cue.positionMs;
        // A start that would come out before the track's start lands on
        // it: no file can hold a time before 0. Only the amount is held:
        // the cue still belongs to its beat.
        const double shift = startStays ? 0.0 : std::max(newBeats[*newBeat] - oldBeats[*beat], -cue.positionMs);
        move.newMs = cue.positionMs + shift;
        double endShift = shift;
        if (cue.isLoop) {
            move.oldEndMs = cue.loopEndMs;
            const auto end = beatAt(oldBeats, cue.loopEndMs);
            const bool endStays = endStaysWhereItIs(cue, oldBeats, newBeats);
            if (end == beat && (startStays || endStays)) {
                // Shorter than the window: it goes where its start goes.
            } else if (endStays) {
                move.endStays = true;
                endShift = 0.0;
            } else if (end) {
                const auto newEnd = sameBeat(oldBeats, newBeats, *end, offset);
                if (!newEnd) {
                    untrusted = true;
                    continue;
                }
                // An end on a beat follows its beat, whether the start was
                // held at the track's start or not.
                move.endBeat = end;
                endShift = newBeats[*newEnd] - oldBeats[*end];
            }
            endShift = std::max(endShift, -cue.loopEndMs);
            move.newEndMs = cue.loopEndMs + endShift;
        }
        if (std::abs(shift) < CueMoveMinimumMs && std::abs(endShift) < CueMoveMinimumMs) {
            ++plan.alreadyThere;
            plan.stayed.push_back(move);
            continue;
        }
        plan.moves.push_back(move);
    }
    if (untrusted) {
        plan.verdict = CueGridPlan::Verdict::GridChangedTooMuch;
        plan.moves.clear();
        plan.stayed.clear();
    } else {
        plan.verdict = plan.moves.empty() ? CueGridPlan::Verdict::NothingMoves : CueGridPlan::Verdict::Moves;
    }
    return plan;
}

GridAtCues gridAtCues(const std::vector<domain::CuePoint> &cues, const std::vector<double> &oldBeats,
                      const std::vector<double> &newBeats)
{
    if (oldBeats.size() < 2) {
        return GridAtCues::NoOldGrid;
    }
    const std::optional<std::ptrdiff_t> offset = beatOffset(oldBeats, newBeats);
    if (!offset) {
        return GridAtCues::TooDifferent;
    }
    // Each cue's place and each loop's end, and whether it stays where it is.
    std::vector<std::pair<double, bool>> places;
    for (const domain::CuePoint &cue : cues) {
        const auto start = beatAt(oldBeats, cue.positionMs);
        places.emplace_back(cue.positionMs, start && staysWhereItIs(cue.positionMs, oldBeats[*start], newBeats));
        // An end on its start's beat goes where the start goes.
        if (cue.isLoop && (!start || beatAt(oldBeats, cue.loopEndMs) != start)) {
            places.emplace_back(cue.loopEndMs, endStaysWhereItIs(cue, oldBeats, newBeats));
        }
    }
    GridAtCues result = GridAtCues::Same;
    for (const auto &[ms, stays] : places) {
        if (stays) {
            continue;
        }
        std::vector<std::size_t> beside;
        if (const auto on = beatAt(oldBeats, ms)) {
            beside.push_back(*on);
        } else {
            const auto after = static_cast<std::size_t>(std::lower_bound(oldBeats.begin(), oldBeats.end(), ms)
                                                        - oldBeats.begin());
            if (after > 0) {
                beside.push_back(after - 1);
            }
            if (after < oldBeats.size()) {
                beside.push_back(after);
            }
        }
        for (const std::size_t beat : beside) {
            const auto same = sameBeat(oldBeats, newBeats, beat, offset);
            if (!same) {
                return GridAtCues::TooDifferent;
            }
            if (std::abs(newBeats[*same] - oldBeats[beat]) >= CueMoveMinimumMs) {
                result = GridAtCues::Moves;
            }
        }
    }
    return result;
}

namespace
{

// One place in both, as rekordbox stores places, a loop's end too.
bool sameStoredPlace(const domain::CuePoint &a, const domain::CuePoint &b)
{
    const auto near = [](double x, double y) { return std::abs(domain::storedCueMs(x) - domain::storedCueMs(y)) <= 1.0; };
    return near(a.positionMs, b.positionMs) && a.isLoop == b.isLoop && (!a.isLoop || near(a.loopEndMs, b.loopEndMs));
}

// Set on a beat of Engine's grid, and further from one of rekordbox's: the
// only cue point rekordbox's grid takes anything from. One already away from
// Engine's beats loses nothing.
bool stranded(double ms, const std::vector<double> &cuesGridBeats, const std::vector<double> &newBeats)
{
    // At or before 0 is no place anyone set a cue point.
    if (ms <= 0.0) {
        return false;
    }
    const double today = fromBeat(cuesGridBeats, ms);
    return today <= CueCountsAsOnBeatMs && fromBeat(newBeats, ms) > today + CueOnBeatToleranceMs;
}

bool stranded(const domain::CuePoint &cue, const std::vector<double> &cuesGridBeats,
              const std::vector<double> &newBeats)
{
    return stranded(cue.positionMs, cuesGridBeats, newBeats)
        || (cue.isLoop && stranded(cue.loopEndMs, cuesGridBeats, newBeats));
}

}  // namespace

GridOverCues gridOverCues(const std::vector<domain::CuePoint> &cues, const std::vector<double> &cuesGridBeats,
                          const std::vector<double> &newBeats)
{
    if (cuesGridBeats.size() < 2) {
        const bool anySet = std::any_of(cues.begin(), cues.end(), [](const domain::CuePoint &cue) {
            return cue.positionMs > 0.0 || (cue.isLoop && cue.loopEndMs > 0.0);
        });
        return anySet ? GridOverCues::CannotTell : GridOverCues::GoesIn;
    }
    const bool any = std::any_of(cues.begin(), cues.end(), [&](const domain::CuePoint &cue) {
        return stranded(cue, cuesGridBeats, newBeats);
    });
    return any ? GridOverCues::OffTheBeat : GridOverCues::GoesIn;
}

bool cueSyncLetsGridIn(const std::vector<domain::CuePoint> &cues, const std::vector<domain::CuePoint> &rekordboxCues,
                       const std::vector<double> &engineBeats, const std::vector<double> &rekordboxBeats)
{
    return std::all_of(cues.begin(), cues.end(), [&](const domain::CuePoint &cue) {
        return !stranded(cue, engineBeats, rekordboxBeats)
            || (cue.kind == domain::CuePoint::Kind::Hot
                && std::any_of(rekordboxCues.begin(), rekordboxCues.end(), [&](const domain::CuePoint &theirs) {
                       return theirs.kind == cue.kind && theirs.hotCueNumber == cue.hotCueNumber
                           && theirs.isLoop == cue.isLoop && !stranded(theirs, engineBeats, rekordboxBeats);
                   }));
    });
}

GridOverCues gridOverRowsCues(EngineRowGridAndCues &row, const std::string &engineTrackId,
                              const std::vector<domain::CuePoint> &rekordboxCues,
                              const std::vector<domain::Beat> &rekordboxBeats, std::optional<double> earlierMainCueMs,
                              bool *cueSyncHelps)
{
    const auto cannotTell = [&](const std::string &why) {
        logGridNotCompared(engineTrackId, why);
        return GridOverCues::CannotTell;  // Engine keeps its grid
    };
    try {
        EngineGridAndCues engine = row.gridAndCuesOf(engineTrackId);
        if (!engine.hasGrid) {
            return GridOverCues::GoesIn;  // no cue was set against one
        }
        if (!engine.cues) {
            return cannotTell("its cue points cannot be read");
        }
        const std::vector<domain::CuePoint> cues = withoutMainCueAt(
            std::move(*engine.cues), engine.untouchedMainCueMs ? engine.untouchedMainCueMs : earlierMainCueMs);
        if (cues.empty()) {
            return GridOverCues::GoesIn;
        }
        std::vector<double> newBeats;
        newBeats.reserve(rekordboxBeats.size());
        for (const domain::Beat &beat : rekordboxBeats) {
            newBeats.push_back(beat.timeMs);
        }
        const GridOverCues over = gridOverCues(cues, engine.beatsMs, newBeats);
        if (over == GridOverCues::CannotTell) {
            return cannotTell("Engine's beat grid cannot be read");
        }
        if (cueSyncHelps && over == GridOverCues::OffTheBeat) {
            *cueSyncHelps = cueSyncLetsGridIn(cues, rekordboxCues, engine.beatsMs, newBeats);
        }
        return over;
    } catch (const std::exception &e) {
        return cannotTell(e.what());
    }
}

void logGridNotCompared(const std::string &engineTrackId, const std::string &why)
{
    std::cerr << "warning: engine track id=" << engineTrackId
              << ": rekordbox's beat grid could not be compared at its cue points: " << why << "\n";
}

std::vector<domain::CuePoint> withoutMainCueAt(std::vector<domain::CuePoint> cues, std::optional<double> mainCueMs)
{
    std::erase_if(cues, [&](const domain::CuePoint &cue) {
        return mainCueMs && cue.kind == domain::CuePoint::Kind::Memory && !cue.isLoop
            && std::abs(cue.positionMs - *mainCueMs) <= 1.0;
    });
    return cues;
}

CounterpartsLeft counterpartsLeft(const std::vector<domain::CuePoint> &engineCues, const CueGridPlan &plan,
                                  double writeShiftMs, const std::vector<domain::CuePoint> &rekordboxCues,
                                  double toleranceMs)
{
    const std::vector<domain::CuePoint> written = cuesWrittenWithGrid(engineCues, plan, writeShiftMs);
    CounterpartsLeft left;
    for (std::size_t i = 0; i < engineCues.size(); ++i) {
        const domain::CuePoint &now = engineCues[i];
        const domain::CuePoint &after = written.at(i);
        if (domain::isJunkCue(now) && after.positionMs == now.positionMs) {
            continue;
        }
        std::vector<domain::CuePoint> counterparts;
        // Engine has cue pads and loop pads: pad 1 of either is another cue.
        std::copy_if(rekordboxCues.begin(), rekordboxCues.end(), std::back_inserter(counterparts),
                     [&](const domain::CuePoint &cue) {
                         return now.kind == domain::CuePoint::Kind::Hot && cue.kind == now.kind
                             && cue.hotCueNumber == now.hotCueNumber && cue.isLoop == now.isLoop;
                     });
        if (counterparts.empty()) {
            std::copy_if(rekordboxCues.begin(), rekordboxCues.end(), std::back_inserter(counterparts),
                         [&](const domain::CuePoint &cue) {
                             return std::abs(cue.positionMs - now.positionMs) < toleranceMs;
                         });
        }
        const auto any = [&](const domain::CuePoint &cue) {
            return std::any_of(counterparts.begin(), counterparts.end(),
                               [&](const domain::CuePoint &other) { return sameStoredPlace(cue, other); });
        };
        if (counterparts.empty() || any(after)) {
            continue;
        }
        ++(any(now) ? left.level : left.apart);
    }
    return left;
}

double cueMoveMs(double oldMs, double newMs)
{
    return std::max(std::abs(newMs - oldMs), std::abs(domain::storedCueMs(newMs) - domain::storedCueMs(oldMs)));
}

double largestCueMoveMs(const CueGridPlan &plan)
{
    double largest = 0.0;
    for (const CueGridMove &move : plan.moves) {
        largest = std::max(largest, cueMoveMs(move.oldMs, move.newMs));
        if (move.isLoop) {
            largest = std::max(largest, cueMoveMs(move.oldEndMs, move.newEndMs));
        }
    }
    return largest;
}

bool cuesFollowOnTheirOwn(const CueGridPlan &plan, double thresholdMs)
{
    return plan.verdict == CueGridPlan::Verdict::Moves && !plan.moves.empty() && largestCueMoveMs(plan) < thresholdMs;
}

std::vector<domain::CuePoint> cuesMovedOntoNewGrid(std::vector<domain::CuePoint> cues, const CueGridPlan &plan)
{
    for (const CueGridMove &move : plan.moves) {
        domain::CuePoint &cue = cues.at(move.cueIndex);
        cue.positionMs = move.newMs;
        if (cue.isLoop) {
            cue.loopEndMs = move.newEndMs;
        }
    }
    return cues;
}

std::vector<domain::CuePoint> cuesWrittenWithGrid(const std::vector<domain::CuePoint> &engineCues, const CueGridPlan &plan,
                                                  double writeShiftMs)
{
    std::vector<domain::CuePoint> moved = cuesMovedOntoNewGrid(engineCues, plan);
    for (std::size_t i = 0; i < moved.size(); ++i) {
        domain::CuePoint &cue = moved[i];
        const bool mainCue = cue.kind == domain::CuePoint::Kind::Memory && !cue.isLoop;
        if (mainCue && cue.positionMs < writeShiftMs + CueMoveMinimumMs) {
            cue = engineCues[i];
            continue;
        }
        cue.positionMs = std::max(writeShiftMs, cue.positionMs);
        if (cue.isLoop) {
            cue.loopEndMs = std::max(writeShiftMs, cue.loopEndMs);
            if (cue.loopEndMs - cue.positionMs < CueMoveMinimumMs) {
                cue = engineCues[i];
            }
        }
    }
    return moved;
}

}  // namespace seabass::application
