// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/cue_origins.hpp"

#include <cmath>
#include <optional>

namespace seabass::domain
{

namespace
{

bool near(double a, double b)
{
    return std::abs(a - b) <= CueOriginWithinMs;
}

// The same cue as far as a move can tell: kind, a hot cue's pad, the loop
// flag. Colour never decides.
bool sameCue(const CuePoint &a, const CuePoint &b)
{
    return a.kind == b.kind && a.isLoop == b.isLoop && (a.kind != CuePoint::Kind::Hot || a.hotCueNumber == b.hotCueNumber);
}

bool moved(const CuePoint &from, const CuePoint &to)
{
    return !near(from.positionMs, to.positionMs) || (from.isLoop && !near(from.loopEndMs, to.loopEndMs));
}

// Whether `line` is of `library` and Seabass last left its cue where
// `cue` is now.
bool lastLeftAt(const CueOrigin &line, const std::string &library, const CuePoint &cue)
{
    return line.library == library && sameCue(line.origin, cue) && near(line.lastMs, cue.positionMs)
        && (!cue.isLoop || near(line.lastEndMs, cue.loopEndMs));
}

// Each cue of `before` paired with its place in `after`: by index where
// the two lists line up cue for cue (every writer here passes the list it
// read with only positions changed). Otherwise a cue still where it was
// first (a cue added before it is not a move of it), then each one left
// with the nearest cue of its kind (a hot cue's pad, the loop flag).
std::vector<std::optional<std::size_t>> pairing(const std::vector<CuePoint> &before, const std::vector<CuePoint> &after)
{
    std::vector<std::optional<std::size_t>> pairs(before.size());
    bool lineUp = before.size() == after.size();
    for (std::size_t i = 0; lineUp && i < before.size(); ++i) {
        lineUp = sameCue(before[i], after[i]);
    }
    if (lineUp) {
        for (std::size_t i = 0; i < before.size(); ++i) {
            pairs[i] = i;
        }
        return pairs;
    }
    std::vector<bool> taken(after.size(), false);
    for (std::size_t i = 0; i < before.size(); ++i) {
        for (std::size_t j = 0; j < after.size(); ++j) {
            if (!taken[j] && sameCue(before[i], after[j]) && !moved(before[i], after[j])) {
                taken[j] = true;
                pairs[i] = j;
                break;
            }
        }
    }
    for (std::size_t i = 0; i < before.size(); ++i) {
        if (pairs[i]) {
            continue;
        }
        std::optional<std::size_t> nearest;
        for (std::size_t j = 0; j < after.size(); ++j) {
            if (!taken[j] && sameCue(before[i], after[j])
                && (!nearest
                    || std::abs(after[j].positionMs - before[i].positionMs)
                        < std::abs(after[*nearest].positionMs - before[i].positionMs))) {
                nearest = j;
            }
        }
        if (nearest) {
            taken[*nearest] = true;
            pairs[i] = nearest;
        }
    }
    return pairs;
}

CuePoint asOrigin(CuePoint cue)
{
    cue.comment = withoutTrailingNuls(std::move(cue.comment));
    if (!cue.isLoop) {
        cue.loopEndMs = 0.0;
    }
    if (cue.kind != CuePoint::Kind::Hot) {
        cue.hotCueNumber = 0;
    }
    return cue;
}

}  // namespace

bool operator==(const CueOrigin &a, const CueOrigin &b)
{
    return a.library == b.library && a.origin.kind == b.origin.kind && a.origin.hotCueNumber == b.origin.hotCueNumber
        && a.origin.positionMs == b.origin.positionMs && a.origin.color == b.origin.color
        && a.origin.comment == b.origin.comment && a.origin.isLoop == b.origin.isLoop
        && a.origin.loopEndMs == b.origin.loopEndMs && a.lastMs == b.lastMs && a.lastEndMs == b.lastEndMs
        && a.movedBy == b.movedBy && a.lastBy == b.lastBy && a.firstUnix == b.firstUnix && a.lastUnix == b.lastUnix;
}

CueOrigins withCueMoves(const CueOrigins &record, const std::string &library, const std::vector<CuePoint> &before,
                        const std::vector<CuePoint> &after, const std::string &movedBy, std::int64_t nowUnix,
                        CueOriginLines lines)
{
    CueOrigins out = record;
    const auto pairs = pairing(before, after);
    // A line continued by one cue of this move is not continued by another
    // (two memory cues at one place).
    std::vector<bool> continued(out.cues.size(), false);
    for (std::size_t i = 0; i < before.size(); ++i) {
        if (!pairs[i] || !moved(before[i], after[*pairs[i]])) {
            continue;
        }
        const CuePoint &from = before[i];
        const CuePoint &to = after[*pairs[i]];
        std::optional<std::size_t> line;
        for (std::size_t k = out.cues.size(); k-- > 0;) {
            if (k < continued.size() && !continued[k] && lastLeftAt(out.cues[k], library, from)) {
                line = k;
                break;
            }
        }
        if (line) {
            continued[*line] = true;
            out.cues[*line].lastMs = to.positionMs;
            out.cues[*line].lastEndMs = to.isLoop ? to.loopEndMs : 0.0;
            out.cues[*line].lastUnix = nowUnix;
            out.cues[*line].lastBy = movedBy;
            continue;
        }
        if (lines == CueOriginLines::ContinueOnly) {
            continue;
        }
        CueOrigin added;
        added.library = library;
        added.origin = asOrigin(from);
        added.lastMs = to.positionMs;
        added.lastEndMs = to.isLoop ? to.loopEndMs : 0.0;
        added.movedBy = movedBy;
        added.lastBy = movedBy;
        added.firstUnix = nowUnix;
        added.lastUnix = nowUnix;
        out.cues.push_back(std::move(added));
    }
    return out;
}

namespace
{

// Which line left each cue of `now` where it is: for every cue, the
// newest line of `library` not yet taken whose last place it is.
std::vector<std::optional<std::size_t>> linesLeaving(const CueOrigins &record, const std::string &library,
                                                     const std::vector<CuePoint> &now)
{
    std::vector<std::optional<std::size_t>> leftBy(now.size());
    std::vector<bool> used(record.cues.size(), false);
    for (std::size_t i = 0; i < now.size(); ++i) {
        for (std::size_t k = record.cues.size(); k-- > 0;) {
            if (!used[k] && lastLeftAt(record.cues[k], library, now[i])) {
                used[k] = true;
                leftBy[i] = k;
                break;
            }
        }
    }
    return leftBy;
}

// Whether putting `cue` back at `origin` changes it.
bool awayFrom(const CuePoint &cue, const CuePoint &origin)
{
    return moved(cue, origin)
        || (CueOriginRestoresColourAndName
            && (cue.color != origin.color || withoutTrailingNuls(cue.comment) != origin.comment));
}

}  // namespace

CueOriginsRestore restoredCues(const CueOrigins &record, const std::string &library, const std::vector<CuePoint> &now,
                               const std::function<bool(std::size_t line)> &chosen)
{
    CueOriginsRestore out{now, 0};
    const auto leftBy = linesLeaving(record, library, now);
    for (std::size_t i = 0; i < out.cues.size(); ++i) {
        if (!leftBy[i] || (chosen && !chosen(*leftBy[i]))) {
            continue;
        }
        CuePoint &cue = out.cues[i];
        const CuePoint &origin = record.cues[*leftBy[i]].origin;
        const bool changes = awayFrom(cue, origin);
        cue.positionMs = origin.positionMs;
        cue.loopEndMs = origin.isLoop ? origin.loopEndMs : cue.loopEndMs;
        if (CueOriginRestoresColourAndName) {
            cue.color = origin.color;
            cue.comment = origin.comment;
        }
        if (changes) {
            ++out.restored;
        }
    }
    return out;
}

std::vector<CueOriginLineState> cueOriginStandings(const CueOrigins &record, const std::string &library,
                                                   const std::vector<CuePoint> &now)
{
    const auto leftBy = linesLeaving(record, library, now);
    std::vector<std::optional<std::size_t>> cueOf(record.cues.size());
    for (std::size_t i = 0; i < leftBy.size(); ++i) {
        if (leftBy[i]) {
            cueOf[*leftBy[i]] = i;
        }
    }
    std::vector<CueOriginLineState> out;
    for (std::size_t k = 0; k < record.cues.size(); ++k) {
        if (record.cues[k].library != library) {
            continue;
        }
        CueOriginLineState state;
        state.line = k;
        state.cue = cueOf[k];
        state.standing = !cueOf[k]                                         ? CueOriginStanding::MovedSince
            : awayFrom(now[*cueOf[k]], record.cues[k].origin) ? CueOriginStanding::Away
                                                                           : CueOriginStanding::Back;
        out.push_back(state);
    }
    return out;
}

}  // namespace seabass::domain
