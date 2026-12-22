// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/cue_origins.hpp"
#include "domain/cue_tolerance.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <optional>
#include <set>
#include <utility>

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

// Two lines of one library's cue (kind, pad) with the same first place.
bool sameFirstPlace(const CueOrigin &a, const CueOrigin &b)
{
    return a.library == b.library && sameCue(a.origin, b.origin) && !moved(a.origin, b.origin);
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
    std::vector<bool> written(out.cues.size(), false);  // lines this move wrote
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
            written[*line] = true;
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
        written.push_back(true);
    }
    // A line a stopped save left beside one written now (cueOriginsAhead()):
    // the same first place, and no cue where it says.
    std::vector<CueOrigin> kept;
    for (std::size_t k = 0; k < out.cues.size(); ++k) {
        const CueOrigin &line = out.cues[k];
        bool stale = false;
        for (std::size_t w = 0; w < out.cues.size() && !written[k] && !stale; ++w) {
            stale = written[w] && sameFirstPlace(line, out.cues[w]);
        }
        stale = stale && std::none_of(before.begin(), before.end(), [&](const CuePoint &cue) {
            return lastLeftAt(line, library, cue);
        });
        if (!stale) {
            kept.push_back(line);
        }
    }
    out.cues = std::move(kept);
    return out;
}

CueOrigins cueOriginsAhead(const CueOrigins &was, const CueOrigins &updated)
{
    const auto holds = [](const CueOrigins &record, const CueOrigin &line) {
        return std::find(record.cues.begin(), record.cues.end(), line) != record.cues.end();
    };
    std::vector<CueOrigin> old;
    for (const CueOrigin &line : was.cues) {
        if (!holds(updated, line)) {
            old.push_back(line);
        }
    }
    CueOrigins out = updated;
    out.cues.clear();
    for (const CueOrigin &line : updated.cues) {
        for (auto it = old.begin(); it != old.end() && !holds(was, line);) {
            if (sameFirstPlace(*it, line)) {
                out.cues.push_back(*it);
                it = old.erase(it);
            } else {
                ++it;
            }
        }
        out.cues.push_back(line);
    }
    out.cues.insert(out.cues.begin(), old.begin(), old.end());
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

// The lines of `from` that left a cue of `cues` where it is, for the cues
// no line of `record` left there: the cue's index and the line's. One whose
// cue is back at its first place says nothing.
std::vector<std::pair<std::size_t, std::size_t>> linesMissing(const CueOrigins &record, const CueOrigins &from,
                                                              const std::string &library,
                                                              const std::vector<CuePoint> &cues)
{
    std::vector<std::pair<std::size_t, std::size_t>> out;
    const auto known = linesLeaving(record, library, cues);
    const auto left = linesLeaving(from, library, cues);
    for (std::size_t i = 0; i < cues.size(); ++i) {
        if (!known[i] && left[i] && moved(from.cues[*left[i]].origin, cues[i])) {
            out.emplace_back(i, *left[i]);
        }
    }
    return out;
}

// Whether `line`'s cue was last left where it was first.
bool backHome(const CueOrigin &line)
{
    CuePoint last = line.origin;
    last.positionMs = line.lastMs;
    last.loopEndMs = line.lastEndMs;
    return !moved(line.origin, last);
}

// Which lines have a later one of the same first place: their cue did not
// start anew where they ended.
std::vector<bool> linesGoingOn(const CueOrigins &record)
{
    std::vector<bool> goesOn(record.cues.size(), false);
    for (std::size_t k = 0; k < record.cues.size(); ++k) {
        for (std::size_t later = k + 1; later < record.cues.size() && !goesOn[k]; ++later) {
            goesOn[k] = sameFirstPlace(record.cues[k], record.cues[later]);
        }
    }
    return goesOn;
}

// A kept record with each line that starts where an older one ended given
// that one's first place: the stick had lost its record in between
// (withLinesKept()). The older line stays, for a cue still at its end.
CueOrigins joined(CueOrigins record)
{
    std::vector<bool> used(record.cues.size(), false);
    const std::vector<bool> goesOn = linesGoingOn(record);
    for (std::size_t k = 0; k < record.cues.size(); ++k) {
        CueOrigin &line = record.cues[k];
        for (std::size_t older = k; older-- > 0;) {
            const CueOrigin &from = record.cues[older];
            if (used[older] || goesOn[older] || backHome(from) || !lastLeftAt(from, line.library, line.origin)) {
                continue;
            }
            used[older] = true;
            CuePoint origin = from.origin;
            origin.comment = line.origin.comment.empty() ? origin.comment : line.origin.comment;
            origin.color = hasColour(line.origin.color) ? line.origin.color : origin.color;
            line.origin = origin;
            line.movedBy = from.movedBy;
            line.firstUnix = from.firstUnix;
            break;
        }
    }
    return record;
}

// The stick's record with each of its lines that starts where a line of
// this stick's backup ended given that one's first place, as joined() does
// within the backup (#269): the stick lost its record in between. Not where
// the record knows that first place, as it was not lost then. The line's
// name, colour and paths stay its own. `backedUp` is joined(kept). Not
// from a line Restore Metadata itself last moved.
//
// Worse where the DJ, after the record was lost, put the cue back by hand
// exactly where Seabass had once left it: the join then names Seabass's
// first place. What is stored looks the same as in the cases it puts right,
// and those are far more (accepted on 19 Dec, see the test).
CueOrigins joinedTo(CueOrigins record, const CueOrigins &kept, const CueOrigins &backedUp, const std::string &library)
{
    const std::vector<bool> goesOn = linesGoingOn(kept);
    std::vector<bool> used(backedUp.cues.size(), false);
    for (CueOrigin &line : record.cues) {
        for (std::size_t k = backedUp.cues.size(); line.library == library && k-- > 0;) {
            const CueOrigin &from = backedUp.cues[k];
            if (from.lastBy == "restore-metadata" || used[k] || goesOn[k] || backHome(from)
                || !lastLeftAt(from, library, line.origin)
                || std::any_of(record.cues.begin(), record.cues.end(),
                               [&](const CueOrigin &known) { return sameFirstPlace(known, from); })) {
                continue;
            }
            used[k] = true;
            line.origin.positionMs = from.origin.positionMs;
            line.origin.loopEndMs = from.origin.loopEndMs;
            break;
        }
    }
    return record;
}

// Whether a line of `record` left a cue where `cue` is, or starts there.
bool knowsPlace(const CueOrigins &record, const std::string &library, const CuePoint &cue)
{
    return std::any_of(record.cues.begin(), record.cues.end(), [&](const CueOrigin &line) {
        return lastLeftAt(line, library, cue)
            || (line.library == library && sameCue(line.origin, cue) && !moved(line.origin, cue));
    });
}

// Who gave a cue the name or colour it has now, where that is not the
// line's. The DJ's stays; what Seabass lost goes back; where nothing says,
// a page leaves it to the person (CueOriginLineState::offersName).
enum class LookIs { TheDjs, LostBySeabass, Unknown };

// Whether the paths that wrote the line's cue leave its name and colour as
// the DJ has them (#239, #261): the ones that only move cues; and Put Back
// last, after which it has the line's or the DJ's own. Restore Metadata
// last, too: the line may be a backup's, whose name and colour are the ones
// written with it. Not where it started the line: it replaced those.
bool pathsLeaveTheLook(const CueOrigin &line)
{
    const auto onlyMoves = [](const std::string &path) {
        return path == "align-cues" || path == "cue-offset" || path == "analyse-again" || path == "restore-analysis"
            || path == "put-back" || path == "export-sync";
    };
    return line.lastBy == "put-back" || (line.lastBy == "restore-metadata" && line.movedBy != "restore-metadata")
        || (onlyMoves(line.movedBy) && (line.lastBy.empty() || onlyMoves(line.lastBy)));
}

// rekordbox's files: no path of Seabass's writes another name there, but a
// build before #239 dropped it when it encoded a cue afresh. So a name is
// the DJ's, and no name is too, unless the entry is one Seabass encoded.
// Engine's rows do not say who wrote a label, or took it away.
LookIs nameIs(const CueOrigin &line, const CuePoint &cue)
{
    if (line.library != "engine") {
        return withoutTrailingNuls(cue.comment).empty() && cue.bareSeabassEntry ? LookIs::LostBySeabass : LookIs::TheDjs;
    }
    return pathsLeaveTheLook(line) ? LookIs::TheDjs : LookIs::Unknown;
}

// The same for the colour, which Sync and the rest do write to rekordbox's
// files. One on an entry Seabass encoded may be either's.
LookIs colourIs(const CueOrigin &line, const CuePoint &cue)
{
    if (cue.bareSeabassEntry) {
        return !hasColour(cue.color) ? LookIs::LostBySeabass : LookIs::Unknown;
    }
    return pathsLeaveTheLook(line) ? LookIs::TheDjs : LookIs::Unknown;
}

bool otherName(const CueOrigin &line, const CuePoint &cue)
{
    return withoutTrailingNuls(cue.comment) != line.origin.comment;
}

bool otherColour(const CueOrigin &line, const CuePoint &cue)
{
    return cue.color != line.origin.color
        && (cue.bareSeabassEntry || hasColour(cue.color) || hasColour(line.origin.color));
}

// `cue`, which `line` left where it is, put back.
CuePoint putBack(const CueOrigin &line, CuePoint cue, CueOriginLook also = {})
{
    const auto goes = [](LookIs whose, bool asked) {
        return whose == LookIs::LostBySeabass || (whose == LookIs::Unknown && asked);
    };
    const bool name = otherName(line, cue) && goes(nameIs(line, cue), also.name);
    const bool colour = otherColour(line, cue) && goes(colourIs(line, cue), also.colour);
    cue.positionMs = line.origin.positionMs;
    cue.loopEndMs = line.origin.isLoop ? line.origin.loopEndMs : cue.loopEndMs;
    if (CueOriginRestoresColourAndName) {
        cue.color = colour ? line.origin.color : cue.color;
        cue.comment = name ? line.origin.comment : cue.comment;
    }
    return cue;
}

// Whether putting `cue` back changes it.
bool awayFrom(const CuePoint &cue, const CueOrigin &line, CueOriginLook also = {})
{
    const CuePoint back = putBack(line, cue, also);
    return moved(cue, line.origin) || cue.color != back.color || cue.comment != back.comment;
}

}  // namespace

CueOrigins withBackedUpLines(const CueOrigins &record, const BackedUpCueOrigins &backedUp, const std::string &library,
                             const std::vector<CuePoint> &before, const std::vector<CuePoint> &after,
                             const std::string &movedBy, std::int64_t nowUnix, CueOriginLines lines)
{
    // The records asked, in turn: the one found first, then the other
    // sticks', the newest first. Each joined within itself.
    std::vector<std::pair<const CueOrigins *, bool>> asked{{&backedUp.record, backedUp.ofAnotherStick}};
    for (const CueOrigins &other : backedUp.otherSticks) {
        asked.emplace_back(&other, true);
    }
    std::vector<CueOrigins> kept;
    for (const auto &[one, ofAnotherStick] : asked) {
        kept.push_back(joined(*one));
    }
    const std::vector<std::optional<std::size_t>> writtenAs = pairing(before, after);
    std::vector<std::optional<std::size_t>> wasAt(after.size());
    for (std::size_t i = 0; i < before.size(); ++i) {
        if (writtenAs[i]) {
            wasAt[*writtenAs[i]] = i;
        }
    }
    CueOrigins out = record;
    std::vector<std::set<std::size_t>> given(kept.size());
    const auto add = [&](std::size_t of, std::size_t from, const CuePoint *written, const CuePoint *was) {
        if (!given[of].insert(from).second) {
            return;
        }
        CueOrigin line = kept[of].cues[from];
        for (const CuePoint *cue : {was, written}) {
            if (cue && !withoutTrailingNuls(cue->comment).empty()) {
                line.origin.comment = withoutTrailingNuls(cue->comment);
            }
            if (cue && hasColour(cue->color)) {
                line.origin.color = cue->color;
            }
        }
        line.lastBy = movedBy;
        line.lastUnix = nowUnix;
        out.cues.push_back(std::move(line));
    };
    for (std::size_t of = 0; of < kept.size(); ++of) {
        if (asked[of].second) {
            continue;
        }
        out = joinedTo(std::move(out), *asked[of].first, kept[of], library);
        for (const auto &[cue, from] : linesMissing(out, kept[of], library, before)) {
            add(of, from, writtenAs[cue] ? &after[*writtenAs[cue]] : nullptr, &before[cue]);
        }
    }
    out = withCueMoves(out, library, before, after, movedBy, nowUnix, lines);
    for (std::size_t of = 0; of < kept.size(); ++of) {
        for (const auto &[cue, from] : linesMissing(out, kept[of], library, after)) {
            const CuePoint &to = after[cue];
            const CuePoint *was = wasAt[cue] ? &before[*wasAt[cue]] : nullptr;
            // Another stick's: only for a cue this restore writes, at a
            // place no record asked before knows. One asked after the first
            // (#269) also not at a place this stick's record knows, nor with
            // a line Restore Metadata itself last moved: the first is asked
            // as it always was.
            const bool later = of > 0;
            if (asked[of].second
                && ((was && !moved(*was, to)) || (later && kept[of].cues[from].lastBy == "restore-metadata")
                    || (later && knowsPlace(record, library, to))
                    || std::any_of(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(of),
                                   [&](const CueOrigins &one) { return knowsPlace(one, library, to); }))) {
                continue;
            }
            add(of, from, &to, was);
        }
    }
    return out;
}

CueOrigins withLinesKept(const CueOrigins &record, const CueOrigins &kept, const std::string &library,
                         const std::vector<CuePoint> &now, const std::vector<CuePoint> &stored)
{
    std::vector<bool> keep(kept.cues.size(), false);
    for (const auto *cues : {&now, &stored}) {
        for (const auto &[cue, from] : linesMissing(record, kept, library, *cues)) {
            keep[from] = true;
        }
    }
    // A line that ended where one of these starts, unless the stick's
    // record knows its cue: then the DJ set it there (joined()).
    for (bool again = true; again;) {
        again = false;
        for (std::size_t k = 0; k < kept.cues.size(); ++k) {
            const CueOrigin &line = kept.cues[k];
            if (keep[k] || line.library != library || backHome(line)
                || std::any_of(record.cues.begin(), record.cues.end(),
                               [&](const CueOrigin &known) { return sameFirstPlace(known, line); })) {
                continue;
            }
            bool ends = std::any_of(record.cues.begin(), record.cues.end(), [&](const CueOrigin &next) {
                return next.library == library && lastLeftAt(line, library, next.origin);
            });
            for (std::size_t next = k + 1; next < kept.cues.size() && !ends; ++next) {
                ends = keep[next] && lastLeftAt(line, library, kept.cues[next].origin);
            }
            keep[k] = ends;
            again = again || ends;
        }
    }
    CueOrigins out = record;
    out.cues.clear();
    for (std::size_t k = 0; k < kept.cues.size(); ++k) {
        if (keep[k]) {
            out.cues.push_back(kept.cues[k]);
        }
    }
    out.cues.insert(out.cues.end(), record.cues.begin(), record.cues.end());
    return out;
}

CueOrigins withLinesOfOtherName(const CueOrigins &record, const CueOrigins &otherName)
{
    const auto known = [&](const CueOrigin &line) {
        CuePoint last = line.origin;
        last.positionMs = line.lastMs;
        last.loopEndMs = line.lastEndMs;
        return std::any_of(record.cues.begin(), record.cues.end(), [&](const CueOrigin &own) {
            return sameFirstPlace(own, line) || lastLeftAt(line, own.library, own.origin)
                || lastLeftAt(own, line.library, last) || lastLeftAt(own, line.library, line.origin);
        });
    };
    CueOrigins out = record;
    out.cues.clear();
    std::copy_if(otherName.cues.begin(), otherName.cues.end(), std::back_inserter(out.cues),
                 [&](const CueOrigin &line) { return !known(line); });
    out.cues.insert(out.cues.end(), record.cues.begin(), record.cues.end());
    return out;
}

CueOriginsRestore restoredCues(const CueOrigins &record, const std::string &library, const std::vector<CuePoint> &now,
                               const std::function<bool(std::size_t line)> &chosen,
                               const std::function<CueOriginLook(std::size_t line)> &also)
{
    CueOriginsRestore out{now, 0};
    const auto leftBy = linesLeaving(record, library, now);
    for (std::size_t i = 0; i < out.cues.size(); ++i) {
        if (!leftBy[i] || (chosen && !chosen(*leftBy[i]))) {
            continue;
        }
        CuePoint &cue = out.cues[i];
        const CueOrigin &line = record.cues[*leftBy[i]];
        const CueOriginLook asked = also ? also(*leftBy[i]) : CueOriginLook{};
        if (awayFrom(cue, line, asked)) {
            ++out.restored;
        }
        cue = putBack(line, std::move(cue), asked);
    }
    return out;
}

int giveLostNamesBack(const CueOrigins &record, const std::string &library, const std::vector<CuePoint> &now,
                      std::vector<CuePoint> &after)
{
    int given = 0;
    const auto leftBy = linesLeaving(record, library, now);
    for (std::size_t i = 0; i < now.size() && i < after.size(); ++i) {
        if (!leftBy[i] || !now[i].bareSeabassEntry || !sameCue(now[i], after[i])) {
            continue;
        }
        const CuePoint &origin = record.cues[*leftBy[i]].origin;
        // Another cue altogether may have come to the line (Sync with
        // Engine winning): then the name is not its.
        if (std::abs(after[i].positionMs - origin.positionMs) >= CueFallbackToleranceMs
            || (origin.isLoop && std::abs(after[i].loopEndMs - origin.loopEndMs) >= CueFallbackToleranceMs)) {
            continue;
        }
        const bool name = withoutTrailingNuls(after[i].comment).empty() && !origin.comment.empty();
        const bool colour = after[i].color.empty() && !origin.color.empty();
        if (name) {
            after[i].comment = origin.comment;
        }
        if (colour) {
            after[i].color = origin.color;
        }
        given += name || colour ? 1 : 0;
    }
    return given;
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
        if (!cueOf[k]) {
            bool followed = false;
            for (std::size_t other = 0; other < record.cues.size() && !followed; ++other) {
                followed = cueOf[other] && sameFirstPlace(record.cues[k], record.cues[other]);
            }
            if (followed) {
                continue;
            }
            for (std::size_t i = 0; i < now.size(); ++i) {
                if (!leftBy[i] && sameCue(record.cues[k].origin, now[i]) && !moved(record.cues[k].origin, now[i])) {
                    out.push_back({k, CueOriginStanding::Back, i});
                    followed = true;
                    break;
                }
            }
            if (followed) {
                continue;
            }
        }
        CueOriginLineState state;
        state.line = k;
        state.cue = cueOf[k];
        state.standing = !cueOf[k]                                         ? CueOriginStanding::MovedSince
            : awayFrom(now[*cueOf[k]], record.cues[k], {true, true}) ? CueOriginStanding::Away
                                                                           : CueOriginStanding::Back;
        if (state.standing == CueOriginStanding::Away) {
            const CueOrigin &line = record.cues[k];
            const CuePoint &cue = now[*cueOf[k]];
            state.back = putBack(line, cue);
            state.changes = awayFrom(cue, line);
            state.offersName = otherName(line, cue) && nameIs(line, cue) == LookIs::Unknown;
            state.offersColour = otherColour(line, cue) && colourIs(line, cue) == LookIs::Unknown;
        }
        out.push_back(state);
    }
    return out;
}

std::vector<CuePoint> placesBeforeByDat(const std::vector<CuePoint> &written, const std::vector<CuePoint> &datNow,
                                        const std::vector<CuePoint> &datAtBackup)
{
    // The one hot cue of `pad` in `list`; none where it has none or two.
    const auto onlyHotCue = [](const std::vector<CuePoint> &list, int pad) -> const CuePoint * {
        const CuePoint *found = nullptr;
        for (const CuePoint &cue : list) {
            if (cue.kind != CuePoint::Kind::Hot || cue.hotCueNumber != pad) {
                continue;
            }
            if (found) {
                return nullptr;
            }
            found = &cue;
        }
        return found;
    };
    std::vector<CuePoint> before = written;
    for (CuePoint &cue : before) {
        if (cue.kind != CuePoint::Kind::Hot || !onlyHotCue(written, cue.hotCueNumber)) {
            continue;
        }
        const CuePoint *now = onlyHotCue(datNow, cue.hotCueNumber);
        const CuePoint *then = onlyHotCue(datAtBackup, cue.hotCueNumber);
        if (!now || !then || now->isLoop != then->isLoop || now->isLoop != cue.isLoop) {
            continue;
        }
        // Written where the .DAT has it (a cue in the first second stays
        // where the stick holds it, #264): that is where it stands.
        if (std::abs(cue.positionMs - now->positionMs) <= CueOriginWithinMs
            && (!cue.isLoop || std::abs(cue.loopEndMs - now->loopEndMs) <= CueOriginWithinMs)) {
            continue;
        }
        const double startMoved = now->positionMs - then->positionMs;
        const double endMoved = now->isLoop ? now->loopEndMs - then->loopEndMs : 0.0;
        if (std::abs(startMoved) <= CueOriginWithinMs && std::abs(endMoved) <= CueOriginWithinMs) {
            continue;
        }
        cue.positionMs += startMoved;
        if (cue.isLoop) {
            cue.loopEndMs += endMoved;
        }
    }
    return before;
}

}  // namespace seabass::domain
