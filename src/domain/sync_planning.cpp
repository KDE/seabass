// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/sync_planning.hpp"

#include "domain/product_names.hpp"

#include "domain/engine_cue_translation.hpp"
#include "domain/free_pad.hpp"
#include "domain/sync_last_check.hpp"
#include "domain/junk_cue.hpp"
#include "domain/track_matching.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>
#include <numeric>
#include <optional>
#include <tuple>

namespace seabass::domain
{

std::vector<SyncMatch> TrackMatcher::match(const std::vector<Track> &tracksA, const std::vector<Track> &tracksB,
                                           const StickFiles *files)
{
    std::vector<SyncMatch> matches;
    // Two catalogs of one stick: see MatchScope::OneStick.
    for (const auto &[trackA, trackB] : matchTracks(tracksA, tracksB, MatchScope::OneStick, files)) {
        matches.push_back({*trackA, *trackB});
    }
    return matches;
}

namespace
{

std::vector<CuePoint> cuesOfKind(const std::vector<CuePoint> &cues, CuePoint::Kind kind)
{
    std::vector<CuePoint> out;
    for (const CuePoint &cue : cues) {
        if (cue.kind == kind) {
            out.push_back(cue);
        }
    }
    return out;
}

bool samePosition(const CuePoint &a, const CuePoint &b, double toleranceMs)
{
    return std::abs(a.positionMs - b.positionMs) < toleranceMs;
}

// The same memory cue: a cue against a cue or a loop against a loop
// that starts and ends at the same place (domain::sameCuePlace).
bool samePlace(const CuePoint &a, const CuePoint &b, double toleranceMs)
{
    return sameCuePlace(a, b, toleranceMs);
}

// A write after a choice where both sides hold the same cues, only up to
// withinMs apart (TempoUnsure, #267): the loser keeps the winner's cues,
// each once. The winner's own cues in the write never move, drop or
// merge. Each loser cue is matched one to one to a winner cue of its kind
// (a memory cue to a pad only where no memory cue is left), nearest first:
// matched to a winner cue the write already carries, it goes; to one the
// write lacks, it takes that cue's place. Unmatched loser cues stay.
void takeWinnersPlace(std::vector<CuePoint> &written, const std::vector<CuePoint> &winner,
                      const std::vector<CuePoint> &loser, double withinMs, double exactMs)
{
    const auto sameKind = [](const CuePoint &x, const CuePoint &y) {
        return x.kind == y.kind && x.isLoop == y.isLoop
            && (x.kind != CuePoint::Kind::Hot || x.hotCueNumber == y.hotCueNumber);
    };
    enum class Held { No, InWrite, Matched };
    std::vector<Held> held(winner.size(), Held::No);
    std::vector<bool> own(written.size(), false);
    std::vector<bool> loserHas(loser.size(), false);
    for (std::size_t i = 0; i < written.size(); ++i) {
        for (std::size_t j = 0; j < winner.size(); ++j) {
            if (held[j] == Held::No && sameKind(written[i], winner[j]) && samePlace(written[i], winner[j], exactMs)) {
                own[i] = true;
                // The loser holds that cue itself: it is that cue's match,
                // so no other loser cue is matched to it and dropped.
                const auto same = std::find_if(loser.begin(), loser.end(), [&](const CuePoint &c) {
                    return !loserHas[static_cast<std::size_t>(&c - loser.data())] && sameKind(c, winner[j])
                        && samePlace(c, winner[j], exactMs);
                });
                if (same != loser.end()) {
                    loserHas[static_cast<std::size_t>(same - loser.begin())] = true;
                    held[j] = Held::Matched;
                } else {
                    held[j] = Held::InWrite;
                }
                break;
            }
        }
    }
    struct Pair
    {
        bool otherKind;
        double distance;
        std::size_t cue;
        std::size_t have;
    };
    std::vector<Pair> pairs;
    for (std::size_t i = 0; i < written.size(); ++i) {
        if (own[i]) {
            continue;
        }
        const CuePoint &cue = written[i];
        for (std::size_t j = 0; j < winner.size(); ++j) {
            const CuePoint &have = winner[j];
            // Not onto a pad beside the winner's own memory cue at its
            // place: that is one memory cue held twice (Engine's pad and
            // cue point), matched once already. Nor onto a pad the loser
            // holds too: the loser's pad is that pad's match.
            const bool memoryOnPad = cue.kind == CuePoint::Kind::Memory && have.kind == CuePoint::Kind::Hot
                && cue.isLoop == have.isLoop
                && std::none_of(winner.begin(), winner.end(),
                                [&](const CuePoint &m) {
                                    return m.kind == CuePoint::Kind::Memory && samePlace(m, have, exactMs);
                                })
                && std::none_of(loser.begin(), loser.end(), [&](const CuePoint &l) {
                       return l.kind == CuePoint::Kind::Hot && l.hotCueNumber == have.hotCueNumber;
                   });
            if (!sameKind(cue, have) && !memoryOnPad) {
                continue;
            }
            double distance = std::abs(cue.positionMs - have.positionMs);
            if (cue.isLoop) {
                distance = std::max(distance, std::abs(cue.loopEndMs - have.loopEndMs));
            }
            if (distance < withinMs) {
                pairs.push_back({memoryOnPad, distance, i, j});
            }
        }
    }
    std::sort(pairs.begin(), pairs.end(), [](const Pair &x, const Pair &y) {
        return std::tie(x.otherKind, x.distance, x.cue, x.have) < std::tie(y.otherKind, y.distance, y.cue, y.have);
    });
    std::vector<bool> matched(written.size(), false);
    std::vector<bool> erase(written.size(), false);
    for (const Pair &pair : pairs) {
        if (matched[pair.cue] || held[pair.have] == Held::Matched) {
            continue;
        }
        matched[pair.cue] = true;
        CuePoint &cue = written[pair.cue];
        const CuePoint &have = winner[pair.have];
        // A memory cue on a pad stays a memory cue, at the pad's place.
        if (held[pair.have] == Held::InWrite && !pair.otherKind) {
            erase[pair.cue] = true;
        } else {
            cue.takePlaceOf(have);
        }
        held[pair.have] = Held::Matched;
    }
    std::vector<CuePoint> kept;
    kept.reserve(written.size());
    for (std::size_t i = 0; i < written.size(); ++i) {
        if (!erase[i]) {
            kept.push_back(std::move(written[i]));
        }
    }
    written = std::move(kept);
}

// How a cue in one list finds its counterpart in another. Engine holds a
// memory cue twice over (a pad and the cue point) and drops one of two
// memory cues closer than the tolerance, so there one cue may stand for
// several. Between two catalogs that both hold memory cues each cue is its
// own, and two cues half a beat apart are two cues to carry.
enum class Matching { ManyToOne, OneToOne };

// Every cue in `sub` has one at the same place in `super`. True for an
// empty `sub`.
bool allWithin(const std::vector<CuePoint> &sub, const std::vector<CuePoint> &super, double toleranceMs,
               Matching matching = Matching::ManyToOne)
{
    std::vector<bool> used(super.size(), false);
    for (const CuePoint &cue : sub) {
        bool found = false;
        for (std::size_t i = 0; i < super.size() && !found; ++i) {
            if ((matching == Matching::ManyToOne || !used[i]) && samePlace(cue, super[i], toleranceMs)) {
                used[i] = true;
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

// Two lists of memory cues hold the same cues: as many of each kind, each
// at the same place, a loop ending where the other does.
bool memorySetsEqual(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b, double toleranceMs)
{
    return cueSetsEqual(a, b, toleranceMs);
}

// A memory loop on each side that starts at the same place and ends
// elsewhere, neither side holding the other's loop: the loop's length was
// changed on one side. The first such pair, A's first, or nothing.
std::optional<std::pair<CuePoint, CuePoint>> memoryLoopEndsDiffer(const std::vector<CuePoint> &memoryA,
                                                                  const std::vector<CuePoint> &memoryB,
                                                                  double toleranceMs)
{
    const auto holds = [&](const std::vector<CuePoint> &list, const CuePoint &cue) {
        return std::any_of(list.begin(), list.end(),
                           [&](const CuePoint &other) { return samePlace(other, cue, toleranceMs); });
    };
    for (const CuePoint &a : memoryA) {
        if (!a.isLoop || holds(memoryB, a)) {
            continue;
        }
        for (const CuePoint &b : memoryB) {
            if (b.isLoop && samePosition(a, b, toleranceMs) && !holds(memoryA, b)) {
                return std::make_pair(a, b);
            }
        }
    }
    return std::nullopt;
}

// "Pad 2 loop ends differ: rekordbox 0:23.265, Engine 0:24.000", or for a
// memory loop "Memory loop at 0:10.000 ends differ: ...".
std::string describeLoopEnds(const std::string &subject, const CuePoint &a, const CuePoint &b,
                             const std::string &labelA, const std::string &labelB)
{
    return subject + " ends differ: " + labelA + " " + formatCuePosition(a.loopEndMs) + ", " + labelB + " "
        + formatCuePosition(b.loopEndMs);
}

// True when every cue in `sub` has one at the same position in `super`,
// and `sub` holds one whenever `super` holds any.
//
// Not vacuous for an empty `sub`: an Engine track with no memory cue at all,
// against a rekordbox track with three, is Engine missing the one it could
// hold, which a sync should put there -- not agreement.
bool positionsCoveredBy(const std::vector<CuePoint> &sub, const std::vector<CuePoint> &super, double toleranceMs)
{
    if (sub.empty()) {
        return super.empty();
    }
    return allWithin(sub, super, toleranceMs);
}

// Every cue in `a`, then every cue in `b` not already at one of those
// places. OneToOne pairs the nearest cues first, so a far cue of `b` cannot
// take the only cue of `a` that a nearer cue of `b` needs -- but only when
// that pairs at least as many cues as list order does, so a chain of close
// cues is not left with fewer pairs than before (#251).
std::vector<CuePoint> unionByPosition(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b,
                                      double toleranceMs, Matching matching = Matching::ManyToOne)
{
    std::vector<CuePoint> out = a;
    if (matching == Matching::OneToOne) {
        struct Pair
        {
            double apart;
            std::size_t i;
            std::size_t j;
        };
        std::vector<Pair> pairs;
        for (std::size_t i = 0; i < a.size(); ++i) {
            for (std::size_t j = 0; j < b.size(); ++j) {
                if (samePlace(b[j], a[i], toleranceMs)) {
                    pairs.push_back({std::abs(b[j].positionMs - a[i].positionMs), i, j});
                }
            }
        }
        std::stable_sort(pairs.begin(), pairs.end(), [](const Pair &x, const Pair &y) { return x.apart < y.apart; });
        std::vector<bool> nearestB(b.size(), false);
        std::size_t nearestCount = 0;
        {
            std::vector<bool> usedA(a.size(), false);
            for (const Pair &pair : pairs) {
                if (!usedA[pair.i] && !nearestB[pair.j]) {
                    usedA[pair.i] = true;
                    nearestB[pair.j] = true;
                    ++nearestCount;
                }
            }
        }
        // List order, as it was before nearest first: each cue of `b` in
        // turn takes the first cue of `a` still free. Nearest first can
        // pair fewer cues than that (rekordbox 4100 and 4300 against
        // OneLibrary 3900, 4190 and 9000: 4190 takes 4100, and 3900 and 4300
        // stay alone), and every cue left without a partner is written as
        // an extra cue, so nearest first is used only when it pairs at
        // least as many.
        std::vector<bool> orderB(b.size(), false);
        std::size_t orderCount = 0;
        {
            std::vector<bool> usedA(a.size(), false);
            for (std::size_t j = 0; j < b.size(); ++j) {
                for (std::size_t i = 0; i < a.size(); ++i) {
                    if (!usedA[i] && samePlace(b[j], a[i], toleranceMs)) {
                        usedA[i] = true;
                        orderB[j] = true;
                        ++orderCount;
                        break;
                    }
                }
            }
        }
        const std::vector<bool> &matchedB = nearestCount >= orderCount ? nearestB : orderB;
        for (std::size_t j = 0; j < b.size(); ++j) {
            if (!matchedB[j]) {
                out.push_back(b[j]);
            }
        }
        return out;
    }
    std::vector<bool> used(a.size(), false);
    for (const CuePoint &cue : b) {
        bool present = false;
        for (std::size_t i = 0; i < used.size() && !present; ++i) {
            if ((matching == Matching::ManyToOne || !used[i]) && samePlace(cue, out[i], toleranceMs)) {
                used[i] = true;
                present = true;
            }
        }
        if (!present) {
            out.push_back(cue);
        }
    }
    return out;
}

std::string formatTempo(double bpm)
{
    char text[32];
    std::snprintf(text, sizeof text, "%.1f", bpm);
    return text;
}

// "124" for a whole tempo, "127.5" otherwise.
std::string formatBeatTempo(double bpm)
{
    const double rounded = std::round(bpm);
    if (std::abs(bpm - rounded) < 0.05) {
        return std::to_string(static_cast<long long>(rounded));
    }
    return formatTempo(bpm);
}

std::string pluralPads(std::size_t count)
{
    return std::to_string(count) + (count == 1 ? " more pad differs" : " more pads differ");
}

// Beyond this two cues on one pad are plainly different cues rather than
// one cue apart: the measured stick had none between 53 ms and a second,
// and the 4 beyond a second were different cues.
constexpr double DifferentCueMs = 1000.0;

struct PadPair
{
    int pad = 0;
    const CuePoint *a = nullptr;
    const CuePoint *b = nullptr;
    // What the pad holds on each side at all: "empty" and "no loop" are
    // different things to say.
    bool aHasPad = false;
    bool bHasPad = false;
    // The loop each side holds on the pad, whatever the pair names: a pad's
    // cue can stand for it while the loop goes unmentioned.
    const CuePoint *aLoop = nullptr;
    const CuePoint *bLoop = nullptr;
};

// How two hot cue sets differ, pad by pad. Equal when all four lists are
// empty: the same pads, each holding the same kinds (a cue, a loop or
// both, as Engine can), each within the tolerance, a loop ending where the
// other does. Colour and comment never count (see cueSetsEqual).
struct HotDifference
{
    std::vector<PadPair> differ;     // a cue or loop on one side only, or a second or more apart
    std::vector<PadPair> apart;      // on both, beyond the tolerance, under a second
    std::vector<PadPair> loopVsCue;  // a loop on one side and only a cue on the other
    std::vector<PadPair> loopEnds;   // one loop starting at one place, ending beyond the tolerance apart

    bool any() const { return !differ.empty() || !apart.empty() || !loopVsCue.empty() || !loopEnds.empty(); }
};

HotDifference compareHotCues(const std::vector<CuePoint> &hotA, const std::vector<CuePoint> &hotB,
                             double toleranceMs)
{
    // Per pad and side: its cues and its loops, each in time order.
    struct Pad
    {
        std::vector<const CuePoint *> cues;
        std::vector<const CuePoint *> loops;
        std::size_t count() const { return cues.size() + loops.size(); }
    };
    std::map<int, std::pair<Pad, Pad>> byPad;
    for (const CuePoint &cue : hotA) {
        Pad &pad = byPad[cue.hotCueNumber].first;
        (cue.isLoop ? pad.loops : pad.cues).push_back(&cue);
    }
    for (const CuePoint &cue : hotB) {
        Pad &pad = byPad[cue.hotCueNumber].second;
        (cue.isLoop ? pad.loops : pad.cues).push_back(&cue);
    }
    const auto byPosition = [](const CuePoint *x, const CuePoint *y) { return x->positionMs < y->positionMs; };
    HotDifference result;
    for (auto &[pad, sides] : byPad) {
        Pad &a = sides.first;
        Pad &b = sides.second;
        const bool aHas = a.count() > 0;
        const bool bHas = b.count() > 0;
        // A pad that is one thing on each side, a loop here and a cue there.
        if (a.count() == 1 && b.count() == 1 && a.loops.size() != b.loops.size()) {
            result.loopVsCue.push_back({pad, a.loops.empty() ? a.cues.front() : a.loops.front(),
                                        b.loops.empty() ? b.cues.front() : b.loops.front(), aHas, bHas});
            continue;
        }
        // Else cues against cues and loops against loops, in time order;
        // the first difference stands for the pad. One of each per pad is
        // the rule, but a list with more is compared in full.
        bool differs = false;
        for (const bool loops : {false, true}) {
            if (differs) {
                break;
            }
            std::vector<const CuePoint *> &x = loops ? a.loops : a.cues;
            std::vector<const CuePoint *> &y = loops ? b.loops : b.cues;
            std::sort(x.begin(), x.end(), byPosition);
            std::sort(y.begin(), y.end(), byPosition);
            if (x.size() != y.size()) {
                // One side has a cue more: named is a cue with no
                // counterpart on the other side, not the neighbour it
                // happens to share an index with.
                std::vector<bool> usedY(y.size(), false);
                const CuePoint *extraA = nullptr;
                for (const CuePoint *cue : x) {
                    bool found = false;
                    for (std::size_t j = 0; j < y.size() && !found; ++j) {
                        if (!usedY[j] && std::abs(cue->positionMs - y[j]->positionMs) < toleranceMs) {
                            usedY[j] = true;
                            found = true;
                        }
                    }
                    if (!found && extraA == nullptr) {
                        extraA = cue;
                    }
                }
                const CuePoint *extraB = nullptr;
                for (std::size_t j = 0; j < y.size() && extraB == nullptr; ++j) {
                    if (!usedY[j]) {
                        extraB = y[j];
                    }
                }
                // The side with more cues has one left over, so at least
                // one of the two is set.
                result.differ.push_back(extraA != nullptr && (extraB == nullptr || extraA->positionMs <= extraB->positionMs)
                                            ? PadPair{pad, extraA, nullptr, aHas, bHas}
                                            : PadPair{pad, nullptr, extraB, aHas, bHas});
                differs = true;
                break;
            }
            for (std::size_t i = 0; i < x.size(); ++i) {
                const CuePoint *onA = x[i];
                const CuePoint *onB = y[i];
                const PadPair pair{pad, onA, onB, aHas, bHas};
                const double distance = std::abs(onA->positionMs - onB->positionMs);
                if (distance >= toleranceMs) {
                    (distance < DifferentCueMs ? result.apart : result.differ).push_back(pair);
                    differs = true;
                    break;
                }
                // The same loop with its out point moved: its length was
                // changed on one side, and nothing says which.
                if (loops && std::abs(onA->loopEndMs - onB->loopEndMs) >= toleranceMs) {
                    result.loopEnds.push_back(pair);
                    differs = true;
                    break;
                }
            }
        }
    }
    for (std::vector<PadPair> *list : {&result.differ, &result.apart, &result.loopVsCue, &result.loopEnds}) {
        for (PadPair &pair : *list) {
            const auto &sides = byPad[pair.pad];
            pair.aLoop = sides.first.loops.empty() ? nullptr : sides.first.loops.front();
            pair.bLoop = sides.second.loops.empty() ? nullptr : sides.second.loops.front();
        }
    }
    return result;
}

std::string loopSpan(const CuePoint &loop);

// The reason for a choice between two sets of hot cues, A's and B's.
std::pair<SyncPlan::Reason, std::string> describeHotDifference(const HotDifference &difference,
                                                               const std::string &labelA,
                                                               const std::string &labelB,
                                                               const CueTolerance &tolerance)
{
    // Every pad that differs, however: the first reason's pad is named, the
    // rest counted.
    const std::size_t total = difference.apart.size() + difference.loopVsCue.size() + difference.loopEnds.size()
        + difference.differ.size();
    const auto position = [](const CuePoint &cue) {
        return (cue.isLoop ? "loop " : "") + formatCuePosition(cue.positionMs);
    };
    if (!difference.apart.empty()) {
        const PadPair &first = difference.apart.front();
        const long long distance = std::llround(std::abs(first.a->positionMs - first.b->positionMs));
        std::string text = "Pad " + std::to_string(first.pad) + (first.a->isLoop ? " loop" : "") + " is "
            + std::to_string(distance) + " ms apart";
        if (tolerance.fromTempo) {
            text += " (more than half a beat at " + formatBeatTempo(tolerance.bpm) + " BPM)";
        }
        text += ": " + labelA + " " + formatCuePosition(first.a->positionMs) + ", " + labelB + " "
            + formatCuePosition(first.b->positionMs);
        if (total > 1) {
            text += ", and " + pluralPads(total - 1);
        }
        return {SyncPlan::Reason::SamePadApart, text};
    }
    if (!difference.loopVsCue.empty()) {
        const PadPair &first = difference.loopVsCue.front();
        const std::string &loopSide = first.a->isLoop ? labelA : labelB;
        const std::string &cueSide = first.a->isLoop ? labelB : labelA;
        std::string text = "Pad " + std::to_string(first.pad) + " is a loop on " + loopSide + " and a cue on "
            + cueSide + " (";
        if (std::llround(first.a->positionMs) == std::llround(first.b->positionMs)) {
            text += formatCuePosition(first.a->positionMs) + ")";
        } else {
            text += labelA + " " + formatCuePosition(first.a->positionMs) + ", " + labelB + " "
                + formatCuePosition(first.b->positionMs) + ")";
        }
        if (total > 1) {
            text += ", and " + pluralPads(total - 1);
        }
        return {SyncPlan::Reason::LoopVsCue, text};
    }
    if (!difference.loopEnds.empty()) {
        const PadPair &first = difference.loopEnds.front();
        std::string text = describeLoopEnds("Pad " + std::to_string(first.pad) + " loop", *first.a, *first.b,
                                            labelA, labelB);
        if (total > 1) {
            text += ", and " + pluralPads(total - 1);
        }
        return {SyncPlan::Reason::LoopEndsDiffer, text};
    }
    const auto side = [&](const std::string &label, const CuePoint *cue, bool hasPad, const CuePoint *other,
                          const CuePoint *ownLoop, const CuePoint *otherLoop) {
        if (cue != nullptr) {
            // #516: a hot cue beside a loop, where the other side holds a
            // loop there too: the loop is part of what the pad holds.
            if (!cue->isLoop && ownLoop != nullptr && otherLoop != nullptr) {
                return label + " " + position(*cue) + " and loop " + loopSpan(*ownLoop);
            }
            return label + " " + position(*cue);
        }
        if (!hasPad) {
            return label + " empty";
        }
        if (ownLoop != nullptr) {
            return label + " loop " + loopSpan(*ownLoop);
        }
        return label + (other != nullptr && other->isLoop ? " no loop" : " no cue");
    };
    std::string text;
    const std::size_t shown = std::min<std::size_t>(difference.differ.size(), 3);
    for (std::size_t i = 0; i < shown; ++i) {
        const PadPair &pair = difference.differ[i];
        if (i > 0) {
            text += "; ";
        }
        text += "Pad " + std::to_string(pair.pad) + ": " + side(labelA, pair.a, pair.aHasPad, pair.b, pair.aLoop, pair.bLoop) + ", "
            + side(labelB, pair.b, pair.bHasPad, pair.a, pair.bLoop, pair.aLoop);
    }
    if (difference.differ.size() > shown) {
        text += "; and " + pluralPads(difference.differ.size() - shown);
    }
    return {SyncPlan::Reason::PadsDiffer, text};
}

std::string describeUncertainPads(const std::vector<CuesFromEngine::Uncertain> &uncertain, const std::string &label)
{
    if (uncertain.size() == 1) {
        return std::string(product_names::kEngineDj) + " pad " + std::to_string(uncertain.front().pad.hotCueNumber) + " sits where " + label
            + " has a memory cue (" + formatCuePosition(uncertain.front().memory.positionMs)
            + "); a translated memory cue or a new hot cue?";
    }
    std::string pads;
    std::string places;
    const std::size_t shown = std::min<std::size_t>(uncertain.size(), 3);
    for (std::size_t i = 0; i < shown; ++i) {
        pads += (i == 0 ? "" : (i + 1 == shown && shown == uncertain.size() ? " and " : ", "))
            + std::to_string(uncertain[i].pad.hotCueNumber);
        places += (i == 0 ? "" : ", ") + formatCuePosition(uncertain[i].memory.positionMs);
    }
    if (uncertain.size() > shown) {
        pads += " and " + std::to_string(uncertain.size() - shown) + " more";
    }
    return std::string(product_names::kEngineDj) + " pads " + pads + " sit where " + label + " has memory cues (" + places
        + "); translated memory cues or new hot cues?";
}

std::string describeTempoUnsure(const Track &a, const Track &b)
{
    const bool knownA = isKnownTempo(a.bpm);
    const bool knownB = isKnownTempo(b.bpm);
    // A side's tempo that cannot be used: none at all, or one no track has.
    const auto unusable = [](const Track &track) {
        const std::string label = catalogDisplayName(track.format);
        if (std::isfinite(track.bpm) && track.bpm > 0.0) {
            return label + "'s tempo (" + formatTempo(track.bpm) + ") is out of range";
        }
        return label + " has no tempo for this track";
    };
    const auto hasNone = [](const Track &track) { return !(std::isfinite(track.bpm) && track.bpm > 0.0); };
    std::string head;
    if (knownA && knownB) {
        head = "Tempos differ (" + formatTempo(a.bpm) + " vs " + formatTempo(b.bpm) + ")";
    } else if (knownA || knownB) {
        head = unusable(knownA ? b : a);
    } else if (hasNone(a) && hasNone(b)) {
        head = "Neither side has a tempo for this track";
    } else {
        head = unusable(a) + " and " + unusable(b);
    }
    return head + ", so cues within half a beat cannot be matched; "
        + std::to_string(static_cast<long long>(CueFallbackToleranceMs)) + " ms was used";
}

// "Choosing Engine also replaces rekordbox's cue at 0:00.000 on pad 3":
// hot cues in the first second that `written`, a choice of `winner`, takes
// off `target`, but for one `said`, the question, names itself. Empty for
// none.
std::string describeStartCuesReplaced(const std::vector<CuePoint> &written, const Track &winner, const Track &target,
                                      const std::string &said, double toleranceMs)
{
    std::string text;
    for (const CuePoint &cue : startCuesOf(target.cues)) {
        const bool stays = std::any_of(written.begin(), written.end(), [&](const CuePoint &w) {
            return w.kind == cue.kind && w.hotCueNumber == cue.hotCueNumber && sameCuePlace(w, cue, toleranceMs);
        });
        const bool named = said.find("Pad " + std::to_string(cue.hotCueNumber)) != std::string::npos
            && said.find(catalogDisplayName(target.format) + " " + formatCuePosition(cue.positionMs)) != std::string::npos;
        if (cue.kind != CuePoint::Kind::Hot || stays || named) {
            continue;
        }
        text += (text.empty() ? "Choosing " + catalogDisplayName(winner.format) + " also replaces "
                         + catalogDisplayName(target.format) + "'s cue at "
                              : ", and its cue at ")
            + formatCuePosition(cue.positionMs) + " on pad " + std::to_string(cue.hotCueNumber);
    }
    return text;
}

// "If Engine wins, rekordbox's pads 2 and 5 go.": the hot pads of
// `target` that `written`, a choice of `winner`, takes off it, but for
// those the question, `said`, names itself. Every one is named. Empty for
// none.
std::string describePadsGone(const std::vector<CuePoint> &written, const Track &winner, const Track &target,
                             const std::string &said, double toleranceMs)
{
    const auto named = [&](int pad) {
        const std::string n = std::to_string(pad);
        for (const std::string &head : {"Pad " + n + ":", "on pad " + n}) {
            for (std::size_t at = said.find(head); at != std::string::npos; at = said.find(head, at + 1)) {
                const std::size_t next = at + head.size();
                if (next >= said.size() || !std::isdigit(static_cast<unsigned char>(said[next]))) {
                    return true;
                }
            }
        }
        return false;
    };
    std::vector<int> pads;
    std::vector<double> places;
    for (const CuePoint &cue : target.cues) {
        // Named only with its place: "on pad 2" may be the other side's.
        const bool namedHere = named(cue.hotCueNumber) && said.find(formatCuePosition(cue.positionMs)) != std::string::npos;
        if (cue.kind != CuePoint::Kind::Hot || namedHere
            || std::find(pads.begin(), pads.end(), cue.hotCueNumber) != pads.end()) {
            continue;
        }
        const bool stays = std::any_of(written.begin(), written.end(), [&](const CuePoint &w) {
            return w.kind == CuePoint::Kind::Hot && w.hotCueNumber == cue.hotCueNumber && w.isLoop == cue.isLoop
                && sameCuePlace(w, cue, toleranceMs);
        });
        if (!stays) {
            pads.push_back(cue.hotCueNumber);
            places.push_back(cue.positionMs);
        }
    }
    if (pads.empty()) {
        return {};
    }
    // Sorted by pad, each with its place: Engine's pad 2 may be named in the
    // question too, and this one is the other side's.
    std::vector<std::size_t> order(pads.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return pads[a] < pads[b]; });
    // Every one: at most eight, and "and 2 more" would name neither
    // (round 4 of the review, S1).
    std::string list;
    for (std::size_t i = 0; i < pads.size(); ++i) {
        list += (i == 0 ? "" : (i + 1 == pads.size() ? " and " : ", ")) + std::to_string(pads[order[i]]) + " ("
            + formatCuePosition(places[order[i]]) + ")";
    }
    return "If " + catalogDisplayName(winner.format) + " wins, " + catalogDisplayName(target.format) + "'s "
        + (pads.size() == 1 ? "pad " + list + " goes." : "pads " + list + " go.");
}

// Turns a conflict into a choice: nothing is applied until the DJ picks.
void makeChoice(SyncPlan &plan, SyncPlan::Reason reason, std::string text)
{
    plan.kind = SyncPlan::Kind::Conflict;
    plan.needsChoice = true;
    plan.direction = SyncPlan::Direction::None;
    plan.cuesToApply.clear();
    plan.reason = reason;
    plan.reasonText = std::move(text);
}

// Engine's loops that LoopPadPass::asMemoryLoop read as the other side's
// memory loop at their place (#516), by pad: that memory loop's translation
// for certain, though not on the pad Engine DJ's import gives it, which
// holds Engine's own hot cue as well. Set for one planOnce.
thread_local std::vector<int> certainLoopTranslations;
// The loop slots of Engine's loops the same pass read under other numbers,
// for every translation onto Engine in that planOnce (#516): a memory loop
// never takes one, and one read as a memory loop's translation keeps it.
thread_local EngineLoopSlots engineLoopSlots;

// A pair with exactly one Engine side. Engine holds no memory cues, so
// the other side ("X") is compared with Engine in X's own terms: an
// Engine hot cue or saved loop sitting where X has a memory cue is that
// memory cue's translation (cuesFromEngine), not a hot cue of Engine's
// own, and what a write onto Engine stores is X's cues as Engine holds
// them (translateCuesForEngine).
//
// Memory cues agree when every one of X's that fits on a pad is on one
// (or is Engine's cue point). Engine's cue point, the main cue where CUE
// returns, is Engine's own: its analysis places one on every track, a
// few hundred milliseconds in, and rekordbox has no such thing (a Pioneer
// player finds its load point live). It is never written onto X as a
// memory cue, and X lacking it is no difference. Until 2026-10-17 it was
// both, and WHALESHARK carried 207 memory cues in the first second that
// were Engine's cue points copied by Sync, which Stray Cues then offered
// to remove (Sebastian 2026-10-17).

SyncPlan planWithEngine(const SyncMatch &original, const SyncMatch &match, bool aIsEngine, double toleranceMs,
                        const CueTolerance &tolerance)
{
    const Track &x = aIsEngine ? match.trackB : match.trackA;
    const Track &e = aIsEngine ? match.trackA : match.trackB;
    // Engine's pads with a cue in the first second, which stays there: not
    // where X has a cue for the pad.
    std::vector<int> startPads;
    const std::vector<CuePoint> startCuesE = startCuesOf((aIsEngine ? original.trackA : original.trackB).cues);
    for (const CuePoint &cue : startCuesE) {
        const bool written = std::any_of(x.cues.begin(), x.cues.end(), [&](const CuePoint &own) {
            return own.kind == CuePoint::Kind::Hot && own.hotCueNumber == cue.hotCueNumber && !own.isLoop;
        });
        if (cue.kind == CuePoint::Kind::Hot && !written) {
            startPads.push_back(cue.hotCueNumber);
        }
    }
    const SyncPlan::Direction toX = aIsEngine ? SyncPlan::Direction::ToB : SyncPlan::Direction::ToA;
    const SyncPlan::Direction toE = aIsEngine ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;

    SyncPlan result;
    result.match = original;

    const std::vector<CuePoint> hotX = cuesOfKind(x.cues, CuePoint::Kind::Hot);
    const std::vector<CuePoint> memoryX = cuesOfKind(x.cues, CuePoint::Kind::Memory);
    const EngineCueTranslation translation =
        translateCuesForEngine(x.cues, e.cues, toleranceMs, e.engineCueWriteShiftMs, startPads, engineLoopSlots);
    CuesFromEngine seen = cuesFromEngine(e.cues, x.cues, toleranceMs, startPads, engineLoopSlots);
    // A loop on the slot the import gives its memory loop once the slots of
    // Engine's own loops read elsewhere are taken (round 4, M1): where a
    // Sync put it, so its translation for certain.
    std::optional<std::vector<CuePoint>> importWithSlots;
    const auto onImportsSlot = [&](const CuesFromEngine::Uncertain &pad) {
        if (engineLoopSlots.taken.empty()) {
            return false;
        }
        if (!importWithSlots) {
            importWithSlots =
                translateCuesForEngine(x.cues, {}, toleranceMs, e.engineCueWriteShiftMs, startPads, engineLoopSlots).cues;
        }
        return std::any_of(importWithSlots->begin(), importWithSlots->end(), [&](const CuePoint &cue) {
            return cue.kind == CuePoint::Kind::Hot && cue.isLoop && cue.hotCueNumber == pad.pad.hotCueNumber
                && cue.positionMs == pad.memory.positionMs;
        });
    };
    std::erase_if(seen.uncertain, [&](const CuesFromEngine::Uncertain &pad) {
        return pad.pad.isLoop
            && (std::find(certainLoopTranslations.begin(), certainLoopTranslations.end(), pad.pad.hotCueNumber)
                    != certainLoopTranslations.end()
                || onImportsSlot(pad));
    });
    result.cuesLeftOut = translation.leftOut;

    if (x.cues.empty() && e.cues.empty()) {
        result.kind = SyncPlan::Kind::NoCues;
        return result;
    }

    // Engine's cue point. cuesFromEngine lists it among the memory cues,
    // where it counts as Engine holding a memory cue of X's at that place;
    // it is left out of what goes onto X (see above).
    std::optional<CuePoint> mainE;
    for (const CuePoint &cue : e.cues) {
        if (cue.kind == CuePoint::Kind::Memory) {
            mainE = cue;
        }
    }
    const auto withoutCuePoint = [&](const std::vector<CuePoint> &memoryFromEngine) {
        std::vector<CuePoint> kept;
        for (const CuePoint &cue : memoryFromEngine) {
            if (!(mainE && !cue.isLoop && samePosition(cue, *mainE, toleranceMs))) {
                kept.push_back(cue);
            }
        }
        return kept;
    };
    // What a write onto X carries: Engine's own hot cues and loops, and
    // every memory cue either side has (X's own and Engine's translations
    // of them, never Engine's cue point), with X's colours kept.
    const auto ontoX = [&](const std::vector<CuePoint> &hotFromEngine) {
        std::vector<CuePoint> cues = hotFromEngine;
        for (const CuePoint &cue : unionByPosition(memoryX, withoutCuePoint(seen.memoryCues), toleranceMs)) {
            cues.push_back(cue);
        }
        return keepExistingColours(std::move(cues), x.cues, toleranceMs);
    };
    // What a write onto Engine carries: X's cues as Engine holds them,
    // Engine's own main cue included (translateCuesForEngine keeps it).
    const auto ontoE = [&]() { return keepExistingColours(translation.cues, e.cues, toleranceMs); };

    if (e.cues.empty()) {
        // Engine keeps a cue point in the first second, so X's does not go
        // there.
        const bool keepsStartCuePoint = !cuesOfKind(startCuesE, CuePoint::Kind::Memory).empty();
        if (translation.cues.empty()
            || (keepsStartCuePoint && cuesOfKind(translation.cues, CuePoint::Kind::Hot).empty())) {
            // Only cues Engine cannot hold: nothing to write.
            result.kind = SyncPlan::Kind::AlreadyConsistent;
            return result;
        }
        result.kind = aIsEngine ? SyncPlan::Kind::BOnly : SyncPlan::Kind::AOnly;
        result.direction = toE;
        result.cuesToApply = ontoE();
        return result;
    }
    if (x.cues.empty()) {
        std::vector<CuePoint> cues = ontoX(seen.hotCues);
        if (cues.empty()) {
            // Engine holds its cue point and nothing else: nothing X takes.
            result.kind = SyncPlan::Kind::AlreadyConsistent;
            return result;
        }
        result.kind = aIsEngine ? SyncPlan::Kind::AOnly : SyncPlan::Kind::BOnly;
        result.direction = toX;
        result.cuesToApply = std::move(cues);
        return result;
    }

    // X's memory cues that fit on Engine, and whether Engine has them.
    std::vector<CuePoint> memoryXHeld;
    for (const CuePoint &cue : memoryX) {
        const bool leftOut = std::any_of(translation.leftOut.begin(), translation.leftOut.end(), [&](const CuePoint &out) {
            return samePlace(out, cue, toleranceMs);
        });
        if (!leftOut) {
            memoryXHeld.push_back(cue);
        }
    }
    // Engine holds a memory cue as a pad or as its cue point; either is
    // that cue at that place (seen.memoryCues has both). X lacking Engine's
    // cue point is no difference: it is not a memory cue (see above), so
    // with no memory cue on X's side only a pad of Engine's would be one.
    // And a hot cue at the place is all Engine can hold of it where Engine
    // keeps another cue point, or where Engine cannot hold this one as its
    // cue point at all, a cue at 0:00 among them (Engine stores "no cue"
    // there): without this, such a track was offered again after every
    // sync (#265, #267). Where Engine has no cue point yet and can hold the
    // cue, it gets one.
    const bool keepsCuePoint = mainE || !cuesOfKind(startCuesE, CuePoint::Kind::Memory).empty();
    // One pad may hold several memory cues that are close together.
    std::vector<CuePoint> memoryPads;
    for (const CuePoint &cue : cuesOfKind(e.cues, CuePoint::Kind::Hot)) {
        const bool hotCue = std::any_of(seen.hotCues.begin(), seen.hotCues.end(), [&](const CuePoint &hot) {
            return hot.hotCueNumber == cue.hotCueNumber && hot.isLoop == cue.isLoop;
        });
        if (!hotCue) {
            memoryPads.push_back(cue);
        }
    }
    const auto heldByEngine = [&](const CuePoint &cue) {
        if (allWithin({cue}, seen.memoryCues, toleranceMs) || allWithin({cue}, memoryPads, toleranceMs)) {
            return true;
        }
        // A hot loop at the loop's start holds it whatever its end: one pad
        // holds one loop, so Engine keeps the pad's end and cannot hold the
        // memory loop's other length (#267). Only on the catalog's own pad,
        // though: on another pad the loop's other length is asked about
        // (LoopEndsDiffer).
        if (cue.isLoop) {
            return std::any_of(seen.hotCues.begin(), seen.hotCues.end(), [&](const CuePoint &hot) {
                const bool ownPad = std::any_of(hotX.begin(), hotX.end(), [&](const CuePoint &own) {
                    return own.hotCueNumber == hot.hotCueNumber && own.isLoop
                        && samePosition(own, hot, std::min(toleranceMs, tolerance.ms));
                });
                return ownPad && hot.isLoop && samePosition(cue, hot, std::min(toleranceMs, tolerance.ms));
            });
        }
        return (keepsCuePoint || !engineCanHoldMemoryCue(cue, e.engineCueWriteShiftMs))
            && allWithin({cue}, seen.hotCues, std::min(toleranceMs, tolerance.ms));
    };
    const bool memoryAgrees = memoryXHeld.empty() ? withoutCuePoint(seen.memoryCues).empty()
                                                  : std::all_of(memoryXHeld.begin(), memoryXHeld.end(), heldByEngine);
    const HotDifference hotDifference = compareHotCues(hotX, seen.hotCues, toleranceMs);

    if (!hotDifference.any() && memoryAgrees && seen.uncertain.empty() && seen.loopEnds.empty()) {
        result.kind = SyncPlan::Kind::AlreadyConsistent;
        return result;
    }
    result.kind = SyncPlan::Kind::Conflict;
    // What each choice would write, for any conflict, so one that turns
    // into a choice later (SyncPlanner::plan's tempo check) has both ready.
    std::vector<CuePoint> ifXWins = ontoE();
    std::vector<CuePoint> ifEWins = ontoX(seen.hotCues);

    // A saved loop at one of X's memory loops, ending elsewhere: the loop's
    // length was changed on one side. X's way writes X's loop onto that
    // pad; Engine's way gives X's memory loop Engine's end. Asked before
    // an uncertain pad, whose choice would overwrite one of the two ends
    // without saying so; such pads are counted in the reason.
    if (!seen.loopEnds.empty()) {
        std::vector<CuePoint> withEngineEnds = memoryX;
        std::vector<CuePoint> seenWithEngineEnds = withoutCuePoint(seen.memoryCues);
        for (const auto &loop : seen.loopEnds) {
            for (auto *list : {&withEngineEnds, &seenWithEngineEnds}) {
                for (CuePoint &cue : *list) {
                    if (cue.isLoop && cue.positionMs == loop.memory.positionMs
                        && cue.loopEndMs == loop.memory.loopEndMs) {
                        cue.takeLoopEndOf(loop.pad);
                    }
                }
            }
        }
        std::vector<CuePoint> cues = seen.hotCues;
        for (const CuePoint &cue : unionByPosition(withEngineEnds, seenWithEngineEnds, toleranceMs)) {
            cues.push_back(cue);
        }
        ifEWins = keepExistingColours(std::move(cues), x.cues, toleranceMs);
        result.cuesIfAWins = aIsEngine ? ifEWins : ifXWins;
        result.cuesIfBWins = aIsEngine ? ifXWins : ifEWins;
        const auto &first = seen.loopEnds.front();
        const CuePoint &onA = aIsEngine ? first.pad : first.memory;
        const CuePoint &onB = aIsEngine ? first.memory : first.pad;
        std::string text = describeLoopEnds("Pad " + std::to_string(first.pad.hotCueNumber) + " loop", onA, onB,
                                            catalogDisplayName(match.trackA.format),
                                            catalogDisplayName(match.trackB.format));
        // Any hot cue difference rides along: one choice settles the pair.
        const std::size_t more = seen.loopEnds.size() - 1 + seen.uncertain.size() + hotDifference.apart.size()
            + hotDifference.loopVsCue.size() + hotDifference.loopEnds.size() + hotDifference.differ.size();
        if (more > 0) {
            text += ", and " + pluralPads(more);
        }
        makeChoice(result, SyncPlan::Reason::LoopEndsDiffer, std::move(text));
        return result;
    }
    // An Engine pad at one of X's memory cues, on a pad Engine DJ's own
    // import would not have given it: a translation, or a hot cue the DJ
    // set on the player at that place? Nothing on the stick says which.
    if (!seen.uncertain.empty()) {
        // X's way: X's cues the way the import places them, so the pads in
        // question move to the translation's numbers (Engine's main cue is
        // kept; beside cues in the first second, so are the pads not in
        // question). Engine's way: those pads are hot cues, and X gets them.
        std::vector<CuePoint> kept;
        for (const CuePoint &cue : e.cues) {
            const bool inQuestion = std::any_of(seen.uncertain.begin(), seen.uncertain.end(), [&](const auto &pad) {
                return pad.pad.hotCueNumber == cue.hotCueNumber && pad.pad.isLoop == cue.isLoop;
            });
            if (cue.kind != CuePoint::Kind::Hot || (!startPads.empty() && !inQuestion)) {
                kept.push_back(cue);
            }
        }
        ifXWins = keepExistingColours(
            translateCuesForEngine(x.cues, kept, toleranceMs, e.engineCueWriteShiftMs, startPads, engineLoopSlots).cues,
            e.cues, toleranceMs);
        std::vector<CuePoint> hotFromEngine = seen.hotCues;
        for (const auto &pad : seen.uncertain) {
            hotFromEngine.push_back(pad.pad);
        }
        ifEWins = ontoX(hotFromEngine);
        result.cuesIfAWins = aIsEngine ? ifEWins : ifXWins;
        result.cuesIfBWins = aIsEngine ? ifXWins : ifEWins;
        makeChoice(result, SyncPlan::Reason::EngineMemoryOrHotCue, describeUncertainPads(seen.uncertain, catalogDisplayName(x.format)));
        return result;
    }
    result.cuesIfAWins = aIsEngine ? ifEWins : ifXWins;
    result.cuesIfBWins = aIsEngine ? ifXWins : ifEWins;

    if (!hotDifference.any()) {
        // Only memory cues differ: Engine lacks a translation of one of
        // X's, so Engine is written. It only gains: no clock is asked.
        result.direction = toE;
        result.cuesToApply = ifXWins;
        return result;
    }

    // Hot cues differ. Only one side has any: it wins, nothing is at risk.
    if (hotX.empty() != seen.hotCues.empty()) {
        const bool xHasHot = !hotX.empty();
        result.direction = xHasHot ? toE : toX;
        result.cuesToApply = xHasHot ? ifXWins : ifEWins;
        return result;
    }

    // Both have hot cues of their own and they differ: the DJ chooses. Said
    // in the pair's own order, A first, the way a page or the CLI lists it.
    const HotDifference inPairOrder = aIsEngine ? compareHotCues(seen.hotCues, hotX, toleranceMs) : hotDifference;
    auto [reason, text] = describeHotDifference(inPairOrder, catalogDisplayName(match.trackA.format),
                                                catalogDisplayName(match.trackB.format), tolerance);
    makeChoice(result, reason, std::move(text));
    return result;
}

SyncPlan planBetween(const SyncMatch &original, const SyncMatch &match, double toleranceMs,
                     const CueTolerance &tolerance)
{
    const bool aIsEngine = match.trackA.format == "engine";
    const bool bIsEngine = match.trackB.format == "engine";
    if (aIsEngine != bIsEngine) {
        return planWithEngine(original, match, aIsEngine, toleranceMs, tolerance);
    }

    SyncPlan result;
    result.match = original;

    const bool aHasCues = !match.trackA.cues.empty();
    const bool bHasCues = !match.trackB.cues.empty();

    if (!aHasCues && !bHasCues) {
        result.kind = SyncPlan::Kind::NoCues;
        return result;
    }

    if (aHasCues && !bHasCues) {
        result.kind = SyncPlan::Kind::AOnly;
        result.direction = SyncPlan::Direction::ToB;
        result.cuesToApply = keepExistingColours(match.trackA.cues, match.trackB.cues, toleranceMs);
        return result;
    }

    if (!aHasCues && bHasCues) {
        result.kind = SyncPlan::Kind::BOnly;
        result.direction = SyncPlan::Direction::ToA;
        result.cuesToApply = keepExistingColours(match.trackB.cues, match.trackA.cues, toleranceMs);
        return result;
    }

    // Both sides have cues, and both hold hot cues and memory cues alike.
    // Decided apart all the same: a hot cue is a pad, a memory cue a place.
    const std::vector<CuePoint> hotA = cuesOfKind(match.trackA.cues, CuePoint::Kind::Hot);
    const std::vector<CuePoint> hotB = cuesOfKind(match.trackB.cues, CuePoint::Kind::Hot);
    const std::vector<CuePoint> memoryA = cuesOfKind(match.trackA.cues, CuePoint::Kind::Memory);
    const std::vector<CuePoint> memoryB = cuesOfKind(match.trackB.cues, CuePoint::Kind::Memory);
    const HotDifference hotDifference = compareHotCues(hotA, hotB, toleranceMs);

    if (!hotDifference.any() && memorySetsEqual(memoryA, memoryB, toleranceMs)) {
        result.kind = SyncPlan::Kind::AlreadyConsistent;
        return result;
    }

    result.kind = SyncPlan::Kind::Conflict;

    // What each side would write onto the other: its own hot cues, plus
    // the union of memory cues. Whatever the target already knew about
    // these cues' colours stays: a format that has none for a kind is
    // silent rather than grey, and silence is not an instruction to erase.
    const auto writeOnto = [&](const Track &from, const Track &onto) {
        std::vector<CuePoint> cues = cuesOfKind(from.cues, CuePoint::Kind::Hot);
        for (const CuePoint &cue : unionByPosition(memoryA, memoryB, toleranceMs, Matching::OneToOne)) {
            cues.push_back(cue);
        }
        return keepExistingColours(std::move(cues), onto.cues, toleranceMs);
    };
    result.cuesIfAWins = writeOnto(match.trackA, match.trackB);
    result.cuesIfBWins = writeOnto(match.trackB, match.trackA);

    // A memory loop whose length changed on one side: the union above would
    // carry both lengths, so whatever else differs, the DJ chooses, and the
    // loop is named. Each side's own cues, not the union.
    if (const auto loops = memoryLoopEndsDiffer(memoryA, memoryB, toleranceMs)) {
        result.cuesIfAWins = keepExistingColours(match.trackA.cues, match.trackB.cues, toleranceMs);
        result.cuesIfBWins = keepExistingColours(match.trackB.cues, match.trackA.cues, toleranceMs);
        std::string text = describeLoopEnds("Memory loop at " + formatCuePosition(loops->first.positionMs),
                                            loops->first, loops->second, catalogDisplayName(match.trackA.format),
                                            catalogDisplayName(match.trackB.format));
        const std::size_t pads = hotDifference.apart.size() + hotDifference.loopVsCue.size()
            + hotDifference.loopEnds.size() + hotDifference.differ.size();
        if (pads > 0) {
            text += ", and " + std::to_string(pads) + (pads == 1 ? " pad differs" : " pads differ");
        }
        makeChoice(result, SyncPlan::Reason::LoopEndsDiffer, std::move(text));
        return result;
    }

    if (!hotDifference.any()) {
        // Hot cues agree, only memory cues differ. A side whose memory cues
        // are all among the other's only lacks some: it receives the
        // union and loses nothing. Both lacking something is two edits,
        // an addition on one side or a removal on the other, and only a
        // clock could say which came last; no clock on a stick can.
        // The side written keeps its own hot cues.
        const bool writeA = allWithin(memoryA, memoryB, toleranceMs, Matching::OneToOne);
        if (writeA || allWithin(memoryB, memoryA, toleranceMs, Matching::OneToOne)) {
            result.direction = writeA ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;
            const Track &target = writeA ? match.trackA : match.trackB;
            result.cuesToApply = writeOnto(target, target);
            return result;
        }
        // Each side's own cues, not the union: the union is the same
        // either way, and what is being chosen is whose edit stands.
        result.cuesIfAWins = keepExistingColours(match.trackA.cues, match.trackB.cues, toleranceMs);
        result.cuesIfBWins = keepExistingColours(match.trackB.cues, match.trackA.cues, toleranceMs);
        makeChoice(result, SyncPlan::Reason::BothChanged,
                   "Changed on both sides; the stick's clocks cannot say which is newer");
        return result;
    }

    // Only one side has hot cues at all: nothing is at risk, so that side
    // wins. Writing the other way would erase hot cues to make room for
    // none.
    if (hotA.empty() != hotB.empty()) {
        const bool aHasHot = !hotA.empty();
        result.direction = aHasHot ? SyncPlan::Direction::ToB : SyncPlan::Direction::ToA;
        result.cuesToApply = aHasHot ? result.cuesIfAWins : result.cuesIfBWins;
        return result;
    }

    // Both sides have hot cues and they differ: the DJ chooses.
    auto [reason, text] = describeHotDifference(hotDifference, catalogDisplayName(match.trackA.format),
                                                catalogDisplayName(match.trackB.format), tolerance);
    makeChoice(result, reason, std::move(text));
    return result;
}

}  // namespace

std::vector<CuePoint> keepExistingPlaces(std::vector<CuePoint> cues, const std::vector<CuePoint> &existing,
                                         double toleranceMs)
{
    constexpr double RoundingMs = 2.0;
    struct Pair
    {
        double apart;
        std::size_t cue;
        std::size_t stored;
    };
    std::vector<Pair> pairs;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        for (std::size_t j = 0; j < existing.size(); ++j) {
            if (existing[j].kind == cues[i].kind
                && (cues[i].kind != CuePoint::Kind::Hot || existing[j].hotCueNumber == cues[i].hotCueNumber)
                && samePlace(cues[i], existing[j], std::min(RoundingMs, toleranceMs))) {
                pairs.push_back({std::abs(existing[j].positionMs - cues[i].positionMs), i, j});
            }
        }
    }
    std::stable_sort(pairs.begin(), pairs.end(), [](const Pair &a, const Pair &b) { return a.apart < b.apart; });
    std::vector<bool> placed(cues.size(), false);
    std::vector<bool> used(existing.size(), false);
    for (const Pair &pair : pairs) {
        if (!placed[pair.cue] && !used[pair.stored]) {
            placed[pair.cue] = used[pair.stored] = true;
            cues[pair.cue].takePlaceOf(existing[pair.stored]);
        }
    }
    return cues;
}

std::string catalogDisplayName(const std::string &format)
{
    if (format == "engine") {
        return std::string(product_names::kEngineDj);
    }
    if (format == "onelibrary") {
        return "OneLibrary";
    }
    return format;
}

bool sameCuesAsRead(const std::vector<CuePoint> &asRead, const std::vector<CuePoint> &now, double withinMs,
                    bool positions)
{
    if (asRead.size() != now.size()) {
        return false;
    }
    const auto ordered = [](std::vector<CuePoint> cues) {
        std::sort(cues.begin(), cues.end(), [](const CuePoint &a, const CuePoint &b) {
            return std::tie(a.kind, a.hotCueNumber, a.isLoop, a.positionMs)
                < std::tie(b.kind, b.hotCueNumber, b.isLoop, b.positionMs);
        });
        return cues;
    };
    const std::vector<CuePoint> a = ordered(asRead);
    const std::vector<CuePoint> b = ordered(now);
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].kind != b[i].kind || a[i].hotCueNumber != b[i].hotCueNumber || a[i].isLoop != b[i].isLoop) {
            return false;
        }
        if (positions
            && (std::abs(a[i].positionMs - b[i].positionMs) > withinMs
                || (a[i].isLoop && std::abs(a[i].loopEndMs - b[i].loopEndMs) > withinMs))) {
            return false;
        }
    }
    return true;
}

std::string formatCuePosition(double positionMs)
{
    const long long total = std::llround(std::max(0.0, positionMs));
    char text[48];
    std::snprintf(text, sizeof text, "%lld:%02lld.%03lld", total / 60000, (total / 1000) % 60, total % 1000);
    return text;
}

std::string describePadDifference(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b,
                                  const std::string &labelA, const std::string &labelB,
                                  const CueTolerance &tolerance)
{
    // HotDifference points into these: they outlive it.
    const std::vector<CuePoint> hotA = cuesOfKind(a, CuePoint::Kind::Hot);
    const std::vector<CuePoint> hotB = cuesOfKind(b, CuePoint::Kind::Hot);
    const HotDifference difference = compareHotCues(hotA, hotB, tolerance.ms);
    if (!difference.any()) {
        return {};
    }
    return describeHotDifference(difference, labelA, labelB, tolerance).second;
}

bool sameCuesForSync(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b, double toleranceMs)
{
    return !compareHotCues(cuesOfKind(a, CuePoint::Kind::Hot), cuesOfKind(b, CuePoint::Kind::Hot), toleranceMs).any()
        && memorySetsEqual(cuesOfKind(a, CuePoint::Kind::Memory), cuesOfKind(b, CuePoint::Kind::Memory), toleranceMs);
}

bool engineHoldsLoopBesideHotCue(const Track &engine)
{
    for (int pad = 1; pad <= FreePadCount; ++pad) {
        bool cue = false;
        bool loop = false;
        for (const CuePoint &c : engine.cues) {
            if (c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad) {
                (c.isLoop ? loop : cue) = true;
            }
        }
        if (cue && loop) {
            return true;
        }
    }
    return false;
}

bool sameCuesForSyncWithEngine(const Track &other, const Track &engine)
{
    if (!engineHoldsLoopBesideHotCue(engine)) {
        return sameCuesForSync(other.cues, engine.cues, cueToleranceMsFor(other.bpm, engine.bpm));
    }
    // Read as Sync Cue Points reads the pair: the same cues when it plans
    // nothing.
    Track e = engine;
    e.format = "engine";
    const auto now = std::chrono::system_clock::now();
    const SyncPlan plan = SyncPlanner::plan(SyncMatch{other, e}, now, now);
    return !plan.needsChoice && plan.direction == SyncPlan::Direction::None;
}

std::string describeStartCuesOverEngine(const std::vector<StartCueOverEngine> &over)
{
    if (over.empty()) {
        return {};
    }
    std::string pads;
    std::string places;
    for (std::size_t i = 0; i < over.size(); ++i) {
        const char *joint = i == 0 ? "" : (i + 1 == over.size() ? " and " : ", ");
        pads += joint + std::to_string(over[i].pad);
        places += joint + formatCuePosition(over[i].engineCue.positionMs);
    }
    if (over.size() == 1) {
        return "rekordbox's export put a cue at 0:00 on pad " + pads + " over the cue "
            + std::string(product_names::kEngineDj) + " has at " + places
            + "; " + std::string(product_names::kEngineDj) + "'s goes back";
    }
    return "rekordbox's export put cues at 0:00 on pads " + pads + " over the cues "
        + std::string(product_names::kEngineDj) + " has at " + places
        + "; " + std::string(product_names::kEngineDj) + "'s go back";
}

std::string describeEngineCuesOverEmptyPads(const std::vector<EngineCuesOverEmptyPad> &over,
                                            const std::string &label)
{
    std::string text;
    const std::size_t shown = std::min<std::size_t>(over.size(), 3);
    for (std::size_t i = 0; i < shown; ++i) {
        const EngineCuesOverEmptyPad &o = over[i];
        const std::string pad = std::to_string(o.pad);
        const bool loops = std::all_of(o.engineCues.begin(), o.engineCues.end(),
                                       [](const CuePoint &cue) { return cue.isLoop; });
        const bool cues = std::none_of(o.engineCues.begin(), o.engineCues.end(),
                                       [](const CuePoint &cue) { return cue.isLoop; });
        std::string engine;
        for (std::size_t j = 0; j < o.engineCues.size(); ++j) {
            const CuePoint &cue = o.engineCues[j];
            engine += (j == 0 ? "" : (j + 1 == o.engineCues.size() ? " and " : ", "))
                + std::string(cue.isLoop ? "loop" : "cue") + " at " + formatCuePosition(cue.positionMs);
        }
        text += (i == 0 ? "" : "; ") + label + " has "
            + (o.rekordboxEmpty ? "nothing" : loops ? "no loop" : cues ? "no cue" : "no cue and no loop") + " on pad "
            + pad + "; " + std::string(product_names::kEngineDj) + "'s " + engine + (o.engineCues.size() == 1 ? " goes back" : " go back");
    }
    if (over.size() > shown) {
        const std::size_t more = over.size() - shown;
        text += "; and " + std::to_string(more) + (more == 1 ? " more pad" : " more pads");
    }
    return text;
}

std::string describeCuesLeftOut(const std::vector<CuePoint> &cuesLeftOut, const std::string &said)
{
    // A question that already says which cues no pad is left for (the
    // tempo question, describeNoPadLeft) is not told twice.
    if (cuesLeftOut.empty() || said.find("no pad is left for") != std::string::npos) {
        return {};
    }
    std::string places;
    for (const CuePoint &cue : cuesLeftOut) {
        places += (places.empty() ? "" : ", ") + formatCuePosition(cue.positionMs);
    }
    const std::size_t count = cuesLeftOut.size();
    return std::to_string(count) + (count == 1 ? " cue stays" : " cues stay")
        + " off " + std::string(product_names::kEngineDj) + ": its eight pads are full (" + places + ")";
}

std::vector<CuePoint> copiedCuesOf(const SyncPlan &plan)
{
    const Track &target = plan.direction == SyncPlan::Direction::ToA ? plan.match.trackA : plan.match.trackB;
    const std::vector<CuePoint> own = startCuesOf(target.cues);
    std::vector<CuePoint> copied = plan.cuesToApply;
    std::erase_if(copied, [&](const CuePoint &cue) {
        return !cue.isLoop && std::any_of(own.begin(), own.end(), [&](const CuePoint &had) {
            // Engine's one cue point may have moved off 0 (withStartCuesOf).
            const bool enginesCuePoint = target.format == "engine" && cue.kind == CuePoint::Kind::Memory && isJunkCue(cue);
            return had.kind == cue.kind && had.hotCueNumber == cue.hotCueNumber
                && (had.positionMs == cue.positionMs || enginesCuePoint);
        });
    });
    return copied;
}

namespace
{

// A write onto Engine keeps Engine's cues on the pads the other side holds
// nothing on (emptyPads): an empty pad never beats an Engine cue (#332).
// Those pads are Engine's before any of the other side's memory cues the
// import numbered onto them: such a memory cue or loop moves to the lowest
// pad the write leaves free, as the import gives one (not a pad of
// `startPads` for a cue). Returns the ones no pad is left for, which the
// write leaves out; a free pad is never taken from Engine for them.
std::vector<CuePoint> keepEngineCuesOverEmptyPads(std::vector<CuePoint> &written, const std::vector<CuePoint> &ownCues,
                                                  const std::vector<EngineCuesOverEmptyPad> &emptyPads,
                                                  const std::vector<int> &startPads, double toleranceMs,
                                                  double sameCueMs)
{
    const auto isHotOn = [](const CuePoint &cue, int pad) {
        return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad;
    };
    std::vector<CuePoint> moving;
    for (const EngineCuesOverEmptyPad &over : emptyPads) {
        // What is on the pad and stays: the other side's own hot cues there,
        // and a cue of the same kind within `sameCueMs` of Engine's there
        // (the answer says the two are one cue, the winner's place wins).
        const auto stays = [&](const CuePoint &cue) {
            const auto at = [&](double withinMs) {
                return [&cue, &isHotOn, &over, withinMs](const CuePoint &other) {
                    return isHotOn(other, over.pad) && other.isLoop == cue.isLoop && samePlace(other, cue, withinMs);
                };
            };
            return std::any_of(ownCues.begin(), ownCues.end(), at(toleranceMs))
                || std::any_of(over.engineCues.begin(), over.engineCues.end(), at(sameCueMs));
        };
        for (auto it = written.begin(); it != written.end();) {
            if (isHotOn(*it, over.pad) && !stays(*it)) {
                moving.push_back(*it);
                it = written.erase(it);
            } else {
                ++it;
            }
        }
        for (const CuePoint &cue : over.engineCues) {
            const bool there = std::any_of(written.begin(), written.end(), [&](const CuePoint &w) {
                return isHotOn(w, over.pad) && w.isLoop == cue.isLoop && samePlace(w, cue, sameCueMs);
            });
            if (!there) {
                written.push_back(cue);
            }
        }
    }
    // Memory cues first, then loops, each in time order, as the import does.
    std::stable_sort(moving.begin(), moving.end(), [](const CuePoint &a, const CuePoint &b) {
        if (a.isLoop != b.isLoop) {
            return !a.isLoop;
        }
        return a.positionMs < b.positionMs;
    });
    std::vector<CuePoint> noPad;
    for (CuePoint cue : moving) {
        int pad = 0;
        for (int candidate = 1; pad == 0 && candidate <= EngineHotCuePads; ++candidate) {
            const bool used = std::any_of(written.begin(), written.end(),
                                          [&](const CuePoint &w) { return isHotOn(w, candidate); })
                || std::any_of(emptyPads.begin(), emptyPads.end(),
                               [&](const EngineCuesOverEmptyPad &over) { return over.pad == candidate; })
                || (!cue.isLoop && std::find(startPads.begin(), startPads.end(), candidate) != startPads.end())
                || (cue.isLoop
                    && std::find(engineLoopSlots.taken.begin(), engineLoopSlots.taken.end(), candidate)
                        != engineLoopSlots.taken.end());
            if (!used) {
                pad = candidate;
            }
        }
        if (pad == 0) {
            noPad.push_back(cue);
            continue;
        }
        cue.hotCueNumber = pad;
        written.push_back(cue);
    }
    return noPad;
}

// "If rekordbox wins, Engine pad 2 stays, and no pad is left for
// rekordbox's memory loop at 0:10.000": what that answer leaves of
// Engine's pads and off Engine, said. A pad is said to stay when what is
// written on it is Engine's own cue there, not the other side's.
std::string describeNoPadLeft(const std::vector<CuePoint> &noPad, const std::vector<EngineCuesOverEmptyPad> &emptyPads,
                              const std::vector<CuePoint> &written, const std::string &label, double sameCueMs)
{
    std::vector<int> pads;
    for (const EngineCuesOverEmptyPad &over : emptyPads) {
        const bool engines = std::any_of(over.engineCues.begin(), over.engineCues.end(), [&](const CuePoint &cue) {
            return std::any_of(written.begin(), written.end(), [&](const CuePoint &w) {
                return w.kind == CuePoint::Kind::Hot && w.hotCueNumber == over.pad && w.isLoop == cue.isLoop
                    && sameCuePlace(w, cue, sameCueMs);
            });
        });
        if (engines && std::find(pads.begin(), pads.end(), over.pad) == pads.end()) {
            pads.push_back(over.pad);
        }
    }
    std::sort(pads.begin(), pads.end());
    std::string named;
    for (std::size_t i = 0; i < pads.size(); ++i) {
        named += (i == 0 ? "" : (i + 1 == pads.size() ? " and " : ", ")) + std::to_string(pads[i]);
    }
    std::string stays;
    if (!pads.empty()) {
        stays = std::string(product_names::kEngineDj) + " " + (pads.size() == 1 ? "pad " + named + " stays" : "pads " + named + " stay");
    }
    std::string what;
    if (noPad.size() == 1) {
        what = label + "'s " + (noPad.front().isLoop ? "memory loop" : "memory cue") + " at "
            + formatCuePosition(noPad.front().positionMs);
    } else if (noPad.size() > 1) {
        const std::size_t loops = static_cast<std::size_t>(
            std::count_if(noPad.begin(), noPad.end(), [](const CuePoint &c) { return c.isLoop; }));
        what = std::to_string(noPad.size()) + " of " + label + "'s memory "
            + (loops == 0 ? "cues" : (loops == noPad.size() ? "loops" : "cues and loops"));
    }
    const std::string head = "If " + label + " wins, ";
    if (what.empty()) {
        return stays.empty() ? std::string() : head + stays + ".";
    }
    return head + (stays.empty() ? "" : stays + ", and ") + "no pad is left for " + what + ".";
}

// #516: Engine keeps a loop beside a hot cue on one pad; rekordbox (and
// OneLibrary) hold one of the two per pad, or a player shows only one.
// Before the pads are compared, each Engine loop N beside Engine's hot cue
// N is read under the pad number it has on the other side:
// - the other side's one loop on M at the same place, start and end within
//   half a beat, where Engine holds no loop M (the loop the pad menu, or an
//   earlier Sync, moved): M; two or more such loops: the lowest, asked;
// - else the one loop of the other side on a pad M Engine holds nothing on
//   (a partner: the same loop changed on one side, or two loops; asked
//   when it is the only difference, else both kept);
// - else the first pad free in every library (domain::firstFreePad);
// - else none: left out of the comparison, never written onto the other
//   side, never taken off Engine.
// Engine is never renumbered: every write onto Engine maps the loop back.
struct LoopRenumbered
{
    int enginePad = 0;
    int otherPad = 0;
};

struct LoopPadPass
{
    std::vector<LoopRenumbered> renumbered;  // every one, mapped back onto Engine
    std::vector<LoopRenumbered> toFreePad;   // the ones the row names
    std::vector<CuePoint> leftOut;           // Engine's, in Engine's numbering
    std::optional<std::pair<CuePoint, CuePoint>> partner;  // Engine's loop, the other side's
    std::vector<CuePoint> keptLoops;         // the other side's, kept by every write onto it
    std::vector<LoopRenumbered> comparedWith;  // a partner compared on its pad, beside other differences
    // Engine's loop beside its hot cue at one of the other side's memory
    // loops, no hot loop there: that memory loop as Engine holds it. Both
    // stay in the comparison, as the same cue; a write onto Engine gives
    // that memory loop Engine's loop's slot (EngineLoopSlots::held).
    std::vector<std::pair<CuePoint, CuePoint>> asMemoryLoop;  // Engine's loop, the other side's memory loop
};

bool isHotLoop(const CuePoint &cue)
{
    return cue.kind == CuePoint::Kind::Hot && cue.isLoop;
}

const CuePoint *loopOn(const std::vector<CuePoint> &cues, int pad)
{
    for (const CuePoint &cue : cues) {
        if (isHotLoop(cue) && cue.hotCueNumber == pad) {
            return &cue;
        }
    }
    return nullptr;
}

bool hotCueOn(const std::vector<CuePoint> &cues, int pad)
{
    return std::any_of(cues.begin(), cues.end(), [pad](const CuePoint &cue) {
        return cue.kind == CuePoint::Kind::Hot && !cue.isLoop && cue.hotCueNumber == pad;
    });
}

std::vector<int> padsHolding(const std::vector<CuePoint> &cues)
{
    std::vector<int> pads;
    for (const CuePoint &cue : cues) {
        if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber >= 1 && cue.hotCueNumber <= FreePadCount) {
            pads.push_back(cue.hotCueNumber);
        }
    }
    return pads;
}

// The pad Engine's loop N goes to on the other side, `claimed` taken too.
// Both sides as compared (Engine's loops on the pads they are read on)
// and as scanned: a cue the preference ignores (one in the first second)
// still holds its pad, and stays there.
struct PadSides
{
    const Track &x;
    const Track &e;
    const Track &scannedX;
    const Track &scannedE;
};

int freePadFor(const PadSides &sides, const std::vector<int> &claimed, int pad)
{
    std::array<bool, FreePadCount> taken{};
    for (const std::vector<int> &pads : {padsHolding(sides.x.cues), padsHolding(sides.e.cues),
                                         padsHolding(sides.scannedX.cues), padsHolding(sides.scannedE.cues),
                                         sides.scannedX.padsTakenElsewhere, claimed}) {
        for (const int held : pads) {
            if (held >= 1 && held <= FreePadCount) {
                taken[static_cast<std::size_t>(held - 1)] = true;
            }
        }
    }
    return firstFreePad(taken, pad);
}

LoopPadPass readEngineLoopsOnOtherPads(const PadSides &sides, double toleranceMs)
{
    const Track &x = sides.x;
    const Track &e = sides.e;
    LoopPadPass pass;
    std::vector<CuePoint> engineLoops;
    for (const CuePoint &cue : e.cues) {
        if (isHotLoop(cue)) {
            engineLoops.push_back(cue);
        }
    }
    std::sort(engineLoops.begin(), engineLoops.end(),
              [](const CuePoint &a, const CuePoint &b) { return a.hotCueNumber < b.hotCueNumber; });
    std::vector<int> claimed;  // the other side's pads an Engine loop is read on
    const auto isClaimed = [&claimed](int pad) { return std::find(claimed.begin(), claimed.end(), pad) != claimed.end(); };
    std::vector<const CuePoint *> rest;

    // Only a loop beside Engine's own hot cue N: a loop alone on N is that
    // pad, and a cue there on the other side is LoopVsCue's. Engine's hot
    // cue as scanned: one in the first second holds the pad too. A loop
    // on N on the other side as well: compared as it is.
    std::vector<const CuePoint *> beside;
    for (const CuePoint &loop : engineLoops) {
        if (hotCueOn(sides.scannedE.cues, loop.hotCueNumber) && loopOn(x.cues, loop.hotCueNumber) == nullptr) {
            beside.push_back(&loop);
        }
    }

    // The same place first, for every loop, so that no loop is another's
    // partner while it is some Engine loop's own. One loop of the other
    // side's at most is at an Engine loop's place: a track where two are,
    // or where Engine holds one loop twice, is held out before it is
    // planned (sameLoopHoldOut, #516 round 5).
    for (const CuePoint *besideLoop : beside) {
        const CuePoint &loop = *besideLoop;
        const int pad = loop.hotCueNumber;
        const CuePoint *own = nullptr;
        for (const CuePoint &candidate : x.cues) {
            if (isHotLoop(candidate) && candidate.hotCueNumber != pad && loopOn(e.cues, candidate.hotCueNumber) == nullptr
                && !isClaimed(candidate.hotCueNumber) && sameCuePlace(candidate, loop, toleranceMs)) {
                own = &candidate;
                break;
            }
        }
        if (own == nullptr) {
            // No hot loop there, but one of the other side's memory loops:
            // Engine's loop is that memory loop as Engine holds it (Engine
            // DJ's import gives a memory loop a loop slot), for certain,
            // though the import would give it another pad: compared as that
            // translation (certainLoopTranslations), kept by every write,
            // and its slot taken for the other memory loops.
            const auto memory = std::find_if(x.cues.begin(), x.cues.end(), [&](const CuePoint &candidate) {
                return candidate.kind == CuePoint::Kind::Memory && candidate.isLoop
                    && sameCuePlace(candidate, loop, toleranceMs);
            });
            if (memory != x.cues.end()) {
                pass.asMemoryLoop.push_back({loop, *memory});
                continue;
            }
            rest.push_back(&loop);
            continue;
        }
        pass.renumbered.push_back({pad, own->hotCueNumber});
        claimed.push_back(own->hotCueNumber);
    }
    for (const CuePoint *loop : rest) {
        // Whether the other side's pad N holds a hot cue or not: Engine's
        // hot cue N is, or goes, there, so its loop needs a pad of its own.
        const int pad = loop->hotCueNumber;
        std::vector<const CuePoint *> partners;
        for (const CuePoint &own : x.cues) {
            // Engine's pad M empty: a cue of Engine's there is that pad's
            // own difference (LoopVsCue), not a partner.
            if (isHotLoop(own) && own.hotCueNumber != pad && loopOn(e.cues, own.hotCueNumber) == nullptr
                && !hotCueOn(e.cues, own.hotCueNumber) && !isClaimed(own.hotCueNumber)) {
                partners.push_back(&own);
            }
        }
        if (partners.size() == 1 && !pass.partner) {
            pass.partner = std::pair{*loop, *partners.front()};
            claimed.push_back(partners.front()->hotCueNumber);
            continue;
        }
        for (const CuePoint *own : partners) {
            pass.keptLoops.push_back(*own);
            claimed.push_back(own->hotCueNumber);
        }
        const int free = freePadFor(sides, claimed, pad);
        if (free == 0) {
            pass.leftOut.push_back(*loop);
            continue;
        }
        pass.renumbered.push_back({pad, free});
        pass.toFreePad.push_back({pad, free});
        claimed.push_back(free);
    }
    return pass;
}

// The pass applied to Engine's cues as compared (match only): Engine's
// loops on the pads they are read on, and those left out taken out.
void applyLoopPadPass(Track &e, const LoopPadPass &pass)
{
    std::vector<CuePoint> cues;
    for (CuePoint cue : e.cues) {
        if (isHotLoop(cue)) {
            const auto samePad = [&](const CuePoint &other) { return other.hotCueNumber == cue.hotCueNumber; };
            const bool out = std::any_of(pass.leftOut.begin(), pass.leftOut.end(), samePad);
            if (out) {
                continue;
            }
            for (const LoopRenumbered &moved : pass.renumbered) {
                if (moved.enginePad == cue.hotCueNumber) {
                    cue.hotCueNumber = moved.otherPad;
                    break;
                }
            }
        }
        cues.push_back(cue);
    }
    e.cues = std::move(cues);
}

// A list written onto Engine: each loop back on its own number, and the
// loops left out where they were. A loop read as a memory loop is on its
// slot already, as that memory loop's translation; it is added only if a
// write left it out.
void mapLoopsBackOntoEngine(std::vector<CuePoint> &cues, const LoopPadPass &pass)
{
    for (CuePoint &cue : cues) {
        if (!isHotLoop(cue)) {
            continue;
        }
        for (const LoopRenumbered &moved : pass.renumbered) {
            if (moved.otherPad == cue.hotCueNumber) {
                cue.hotCueNumber = moved.enginePad;
                break;
            }
        }
    }
    for (const CuePoint &left : pass.leftOut) {
        if (loopOn(cues, left.hotCueNumber) == nullptr) {
            cues.push_back(left);
        }
    }
    for (const auto &[engineLoop, memory] : pass.asMemoryLoop) {
        if (loopOn(cues, engineLoop.hotCueNumber) == nullptr) {
            cues.push_back(engineLoop);
        }
    }
}

// A list written onto the other side keeps the memory loops Engine's
// loops were read as.
void keepMemoryLoopsOnOther(std::vector<CuePoint> &cues, const LoopPadPass &pass)
{
    for (const auto &[engineLoop, memory] : pass.asMemoryLoop) {
        const bool there = std::any_of(cues.begin(), cues.end(), [&](const CuePoint &cue) {
            return cue.kind == CuePoint::Kind::Memory && cue.isLoop && cue.positionMs == memory.positionMs;
        });
        if (!there) {
            cues.push_back(memory);
        }
    }
}

// A list written onto the other side keeps its loops the pass kept.
void keepLoopsOnOther(std::vector<CuePoint> &cues, const std::vector<CuePoint> &kept)
{
    for (const CuePoint &own : kept) {
        if (loopOn(cues, own.hotCueNumber) == nullptr && !hotCueOn(cues, own.hotCueNumber)) {
            cues.push_back(own);
        }
    }
}

std::string loopSpan(const CuePoint &loop)
{
    return "(" + formatCuePosition(loop.positionMs) + " to " + formatCuePosition(loop.loopEndMs) + ")";
}

std::string padList(const std::vector<int> &pads)
{
    std::string out;
    for (std::size_t i = 0; i < pads.size(); ++i) {
        out += (i == 0 ? "" : i + 1 == pads.size() ? " and " : ", ") + std::to_string(pads[i]);
    }
    return out;
}

std::vector<const CuePoint *> padsHoldingAt(const std::vector<CuePoint> &cues, int pad)
{
    std::vector<const CuePoint *> out;
    for (const CuePoint &cue : cues) {
        if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
            out.push_back(&cue);
        }
    }
    return out;
}

// Why Engine's loop N cannot have pad N on the other side: a hot cue is
// there, or Engine's hot cue N goes there (that pad empty on that side).
// From the scanned cues: a hot cue in the first second holds its pad too
// where Engine's on that pad is one as well, and is not copied (round 4,
// S4); over a real one of Engine's it gives way.
bool padHoldsHotCue(const Track &scannedX, const Track &scannedE, int pad)
{
    if (hotCueOn(withoutJunkCues(scannedX.cues), pad)) {
        return true;
    }
    return hotCueOn(scannedX.cues, pad) && !hotCueOn(withoutJunkCues(scannedE.cues), pad);
}

std::string padNTaken(const Track &scannedX, const Track &scannedE, int pad)
{
    if (padHoldsHotCue(scannedX, scannedE, pad)) {
        return "pad " + std::to_string(pad) + " holds a hot cue there";
    }
    return std::string(product_names::kEngineDj) + "'s hot cue " + std::to_string(pad) + " goes there";
}

std::string describeLoopPads(const LoopPadPass &pass, const std::string &other, const PadSides &sides)
{
    std::string text;
    for (const LoopRenumbered &moved : pass.toFreePad) {
        text += (text.empty() ? "" : " ") + std::string("Pad ") + std::to_string(moved.enginePad) + " loop goes onto pad "
            + std::to_string(moved.otherPad) + " in " + other + ": " + padNTaken(sides.scannedX, sides.scannedE, moved.enginePad) + ".";
    }
    if (!pass.leftOut.empty()) {
        const std::size_t count = pass.leftOut.size();
        text += (text.empty() ? "" : " ") + std::to_string(count) + (count == 1 ? " loop of " : " loops of ")
            + std::string(product_names::kEngineDj) + (count == 1 ? " was" : " were") + " not copied to " + other
            + ": every other pad holds a cue point";
        // Which of the pads the DJ can clear where: one only Engine holds
        // (its own loop) or only OneLibrary's cue table, not in rekordbox.
        std::vector<int> engineOnly;
        std::vector<int> tableOnly;
        for (int pad = 1; pad <= FreePadCount; ++pad) {
            const bool inOther = !padsHoldingAt(sides.scannedX.cues, pad).empty();
            const bool inEngine = !padsHoldingAt(sides.scannedE.cues, pad).empty();
            const bool inTable = std::find(sides.scannedX.padsTakenElsewhere.begin(),
                                           sides.scannedX.padsTakenElsewhere.end(), pad)
                != sides.scannedX.padsTakenElsewhere.end();
            if (!inOther && inEngine) {
                engineOnly.push_back(pad);
            } else if (!inOther && inTable) {
                tableOnly.push_back(pad);
            }
        }
        if (!engineOnly.empty()) {
            text += ", pad" + std::string(engineOnly.size() == 1 ? " " : "s ") + padList(engineOnly) + " in "
                + std::string(product_names::kEngineDj) + " only";
        }
        if (!tableOnly.empty()) {
            text += std::string(engineOnly.empty() ? ", pad" : " and pad") + (tableOnly.size() == 1 ? " " : "s ")
                + padList(tableOnly) + " in OneLibrary's cue table only";
        }
        text += ". Clear one in Browse Library (or in rekordbox, then export the track again), then Sync again.";
    }
    return text;
}

int padPairsOf(const std::vector<CuePoint> &cues)
{
    int pairs = 0;
    for (int pad = 1; pad <= FreePadCount; ++pad) {
        if (hotCueOn(cues, pad) && loopOn(cues, pad) != nullptr) {
            ++pairs;
        }
    }
    return pairs;
}

// The partner as the only difference (LoopPadPass::partner): asked, with
// three ways out. Engine's answer puts its loop's place on the other
// side's pad M; the other side's answer puts the pad M loop's place on
// Engine's loop N; keeping both gives Engine the pad M loop as its loop M,
// and the next Sync puts Engine's loop N on the first free pad.
SyncPlan choiceOfLoops(const SyncMatch &original, const SyncMatch &match, bool aIsEngine, const LoopPadPass &pass)
{
    const Track &x = aIsEngine ? match.trackB : match.trackA;
    const Track &e = aIsEngine ? match.trackA : match.trackB;
    const PadSides sides{x, e, aIsEngine ? original.trackB : original.trackA, aIsEngine ? original.trackA : original.trackB};
    const CuePoint &engineLoop = pass.partner->first;
    const CuePoint &ownLoop = pass.partner->second;
    const int n = engineLoop.hotCueNumber;
    const int m = ownLoop.hotCueNumber;
    std::vector<CuePoint> ontoX = x.cues;
    for (CuePoint &cue : ontoX) {
        if (isHotLoop(cue) && cue.hotCueNumber == m) {
            cue.positionMs = engineLoop.positionMs;
            cue.loopEndMs = engineLoop.loopEndMs;
            cue.comment = isTypedCueName(engineLoop) ? engineLoop.comment : cue.comment;
        }
    }
    std::vector<CuePoint> ontoE = e.cues;
    for (CuePoint &cue : ontoE) {
        if (isHotLoop(cue) && cue.hotCueNumber == n) {
            cue.positionMs = ownLoop.positionMs;
            cue.loopEndMs = ownLoop.loopEndMs;
            cue.comment = isTypedCueName(ownLoop) ? ownLoop.comment : cue.comment;
        }
    }
    std::vector<CuePoint> keepBoth = e.cues;
    keepBoth.push_back(ownLoop);

    SyncPlan result;
    result.match = original;
    result.kind = SyncPlan::Kind::Conflict;
    const std::string engineName(product_names::kEngineDj);
    const std::string pad = std::to_string(m);
    // Room for Engine's loop once both are kept: the pad M loop is then
    // Engine's too, so the pads taken stay as they are.
    const bool room = freePadFor(sides, {}, n) != 0;
    const std::string other = catalogDisplayName(x.format);
    std::string text = engineName + "'s loop " + std::to_string(n) + " " + loopSpan(engineLoop) + " and the loop on pad "
        + pad + " in " + other + " " + loopSpan(ownLoop) + " differ. They may be one loop that was changed, or two "
        + "loops; " + (padHoldsHotCue(sides.scannedX, sides.scannedE, n) ? "pad " + std::to_string(n) + " in " + other + " holds a hot cue"
                                                        : engineName + "'s hot cue " + std::to_string(n) + " goes onto pad "
                               + std::to_string(n) + " in " + other)
        + ", so " + engineName + "'s loop cannot go there";
    if (!room) {
        text += ", and every other pad holds a cue point, so keeping both leaves " + engineName + "'s loop off " + other;
    }
    makeChoice(result, SyncPlan::Reason::LoopOnOtherPad, std::move(text));
    result.cuesIfAWins = aIsEngine ? ontoX : ontoE;
    result.cuesIfBWins = aIsEngine ? ontoE : ontoX;
    result.cuesIfKeepBoth = std::move(keepBoth);
    result.keepBothDirection = aIsEngine ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;
    const std::string replaceEngine = "Replace " + engineName + "'s Loop " + std::to_string(n);
    const std::string replaceOwn = "Replace the Loop on Pad " + pad;
    result.choiceLabelA = aIsEngine ? replaceOwn : replaceEngine;
    result.choiceLabelB = aIsEngine ? replaceEngine : replaceOwn;
    result.keepBothLabel = room ? "Keep Both" : "Keep the Pad " + pad + " Loop";
    return result;
}

// askWhenTempoUnsure off: the plan the fallback tolerance alone makes.
SyncPlan planOnce(const SyncMatch &original, bool askWhenTempoUnsure)
{
    // Preferences -> "Ignore cues at 0:00": a cue the preference
    // ignores is not part of a sync. It is not compared, so a track whose
    // only difference is such a cue is consistent; it is not copied; and it
    // stays on the track that has it when the other side's cues are written
    // there (withStartCuesOf, below). Up to 1.0.3 that write took it off.
    // Library Health's Stray Cues page is where those are cleaned off. With
    // the preference off this strips only a negative position, a format's
    // "no cue" sentinel (see domain::isJunkCue).
    //
    // The plan carries the tracks as scanned, those cues included, so the
    // page can show each side as it is and say what a write drops.
    certainLoopTranslations.clear();
    engineLoopSlots = {};
    struct ClearAfter
    {
        ClearAfter() = default;
        ClearAfter(const ClearAfter &) = delete;
        ClearAfter &operator=(const ClearAfter &) = delete;
        ~ClearAfter()
        {
            certainLoopTranslations.clear();
            engineLoopSlots = {};
        }
    } clearAfter;
    SyncMatch match = original;
    match.trackA.cues = withoutJunkCues(original.trackA.cues);
    match.trackB.cues = withoutJunkCues(original.trackB.cues);
    // One such cue counts after all: a hot cue on a pad where the other
    // side holds a real one, and this side none. Writing that pad would
    // take the cue off it, and nothing says it was not meant, so the pads
    // are compared and the DJ asked. Engine keeps a pad's loop beside its
    // cue, so there only a cue counts. Not on rekordbox's side against
    // Engine: that is startCuesOverEngine's, below.
    const auto compareStartPads = [](Track &side, const Track &scanned, const std::vector<CuePoint> &other) {
        const bool engine = scanned.format == "engine";
        const auto holds = [engine](const std::vector<CuePoint> &cues, int pad) {
            return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &cue) {
                return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad && !(engine && cue.isLoop);
            });
        };
        const std::vector<CuePoint> real = side.cues;
        for (const CuePoint &cue : startCuesOf(scanned.cues)) {
            if (cue.kind == CuePoint::Kind::Hot && holds(other, cue.hotCueNumber) && !holds(real, cue.hotCueNumber)) {
                side.cues.push_back(cue);
            }
        }
    };
    const std::vector<CuePoint> realA = match.trackA.cues;
    const std::vector<CuePoint> realB = match.trackB.cues;
    if (original.trackB.format != "engine" || original.trackA.format == "engine") {
        compareStartPads(match.trackA, original.trackA, realB);
    }
    if (original.trackA.format != "engine" || original.trackB.format == "engine") {
        compareStartPads(match.trackB, original.trackB, realA);
    }

    // Half a beat of the tempo both sides agree on; else the fallback.
    const CueTolerance tolerance = cueToleranceFor(match.trackA.bpm, match.trackB.bpm);

    // rekordbox's export puts a cue at 0:00 on a pad Engine holds a real
    // cue on (startCuesOverEngine): export noise over Engine's cue, not a
    // difference. Left out with the junk above, it would leave the pad
    // empty on rekordbox's side, so the pad would differ and the DJ be
    // asked. Instead rekordbox's side is read as holding Engine's cue
    // there, so that pad never differs, and a write onto rekordbox carries
    // Engine's cue over the 0:00 one. Planned that way only when the
    // plain plan does not already write Engine's cues onto rekordbox
    // (which it does when the 0:00 cues were rekordbox's only pads).
    const bool aIsEngine = match.trackA.format == "engine";
    const bool bIsEngine = match.trackB.format == "engine";
    const SyncPlan::Direction toX = aIsEngine ? SyncPlan::Direction::ToB : SyncPlan::Direction::ToA;
    const SyncPlan::Direction toE = aIsEngine ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;

    // #516: Engine's loops beside the other side's hot cues, read under the
    // pad number they have (or get) there, before anything is compared.
    LoopPadPass loopPads;
    bool partnerOnly = false;
    if (aIsEngine != bIsEngine) {
        Track &x = aIsEngine ? match.trackB : match.trackA;
        Track &e = aIsEngine ? match.trackA : match.trackB;
        const PadSides sides{x, e, aIsEngine ? original.trackB : original.trackA,
                             aIsEngine ? original.trackA : original.trackB};
        loopPads = readEngineLoopsOnOtherPads(sides, tolerance.ms);
        applyLoopPadPass(e, loopPads);
        for (const auto &[engineLoop, memory] : loopPads.asMemoryLoop) {
            certainLoopTranslations.push_back(engineLoop.hotCueNumber);
        }
        if (loopPads.partner) {
            const CuePoint engineLoop = loopPads.partner->first;
            const CuePoint ownLoop = loopPads.partner->second;
            const auto withoutLoop = [](std::vector<CuePoint> &cues, int pad) {
                cues.erase(std::remove_if(cues.begin(), cues.end(),
                                          [pad](const CuePoint &cue) { return isHotLoop(cue) && cue.hotCueNumber == pad; }),
                           cues.end());
            };
            SyncMatch rest = match;
            withoutLoop((aIsEngine ? rest.trackB : rest.trackA).cues, ownLoop.hotCueNumber);
            withoutLoop((aIsEngine ? rest.trackA : rest.trackB).cues, engineLoop.hotCueNumber);
            const SyncPlan others = planBetween(original, rest, tolerance.ms, tolerance);
            partnerOnly = others.kind == SyncPlan::Kind::AlreadyConsistent || others.kind == SyncPlan::Kind::NoCues;
            if (!partnerOnly) {
                // More differs than the two loops: Engine's loop is
                // compared with the pad M loop, as one pad of the usual
                // question, whose either answer settles both (Engine's
                // puts its loop's place on pad M, the other side's puts
                // the pad M loop's place on Engine's loop N). Said.
                loopPads.partner.reset();
                loopPads.renumbered.push_back({engineLoop.hotCueNumber, ownLoop.hotCueNumber});
                loopPads.comparedWith.push_back({engineLoop.hotCueNumber, ownLoop.hotCueNumber});
                for (CuePoint &cue : e.cues) {
                    if (isHotLoop(cue) && cue.hotCueNumber == engineLoop.hotCueNumber) {
                        cue.hotCueNumber = ownLoop.hotCueNumber;
                    }
                }
            }
        }
        // Round 4, M1: the slots of the loops read under other numbers, and
        // of those left out, hold Engine's loops once mapped back; a memory
        // loop of the other side's given one would overwrite it there. And
        // M2: a loop read as a memory loop keeps its own slot as that
        // memory loop's translation, so nothing is added beside it.
        const auto take = [](int slot) {
            if (std::find(engineLoopSlots.taken.begin(), engineLoopSlots.taken.end(), slot) == engineLoopSlots.taken.end()) {
                engineLoopSlots.taken.push_back(slot);
            }
        };
        for (const LoopRenumbered &moved : loopPads.renumbered) {
            if (moved.enginePad != moved.otherPad) {
                take(moved.enginePad);
                take(moved.otherPad);
            }
        }
        for (const CuePoint &left : loopPads.leftOut) {
            take(left.hotCueNumber);
        }
        for (const auto &[engineLoop, memory] : loopPads.asMemoryLoop) {
            take(engineLoop.hotCueNumber);
            engineLoopSlots.held.emplace_back(memory, engineLoop.hotCueNumber);
        }
    }
    //
    // An empty pad on the other side never beats an Engine cue
    // (engineCuesOverEmptyPads, Sebastian 2026-10-10): where that side
    // holds nothing of a kind on a pad Engine holds one on, its side is
    // read as holding Engine's there too, the same way, so the pad is not
    // a choice ("Pad 3: rekordbox empty, Engine 1:07.751" used to be) but
    // a write of Engine's onto it.
    std::vector<StartCueOverEngine> startCues;
    std::vector<EngineCuesOverEmptyPad> emptyPads;
    if (aIsEngine != bIsEngine) {
        const Track &scannedX = aIsEngine ? original.trackB : original.trackA;
        const Track &x = aIsEngine ? match.trackB : match.trackA;
        const Track &e = aIsEngine ? match.trackA : match.trackB;
        const CuesFromEngine asImported = cuesFromEngine(e.cues, x.cues, tolerance.ms);
        const std::vector<CuePoint> &engineHot = asImported.hotCues;
        startCues = startCuesOverEngine(scannedX.cues, engineHot);
        emptyPads = engineCuesOverEmptyPads(scannedX.cues, engineHot, tolerance.ms);
    }

    SyncPlan result = partnerOnly ? choiceOfLoops(original, match, aIsEngine, loopPads)
                                  : planBetween(original, match, tolerance.ms, tolerance);
    // Whether reading Engine's cues onto the other side's pads changed the
    // plan: a plan that already wrote Engine's cues onto that side keeps
    // its own reason for the empty pads (the 0:00 cues still name theirs).
    bool emptyPadsDecide = false;
    if (!partnerOnly && (!startCues.empty() || !emptyPads.empty()) && result.direction != toX) {
        Track &x = aIsEngine ? match.trackB : match.trackA;
        x.cues = withEngineCuesOverEmptyPads(withEngineCuesOverStartCues(x.cues, startCues), emptyPads);
        result = planBetween(original, match, tolerance.ms, tolerance);
        emptyPadsDecide = !emptyPads.empty();
    }
    result.positionToleranceMs = tolerance.ms;

    // Without an agreed tempo the fallback is a guess at what half a beat
    // would have been. Where half a beat of either side's tempo would have
    // decided otherwise, the DJ is asked, and told why.
    if (!partnerOnly && askWhenTempoUnsure && !tolerance.fromTempo && result.kind == SyncPlan::Kind::Conflict
        && tolerance.unsureUpToMs > tolerance.ms) {
        const SyncPlan wide = planBetween(original, match, tolerance.unsureUpToMs, tolerance);
        const bool decidedOtherwise = wide.kind != result.kind || wide.direction != result.direction
            || wide.needsChoice != result.needsChoice || wide.reason != result.reason;
        if (decidedOtherwise) {
            // A choice already had its own reason: kept in front, so the DJ
            // still sees which pad and how far.
            std::string text = describeTempoUnsure(match.trackA, match.trackB);
            if (!result.reasonText.empty()) {
                const char last = result.reasonText.back();
                text = result.reasonText + (last == '?' || last == '.' ? " " : ". ") + text;
            }
            makeChoice(result, SyncPlan::Reason::TempoUnsure, std::move(text));
            // Both sides agree at the widest half beat the missing tempo
            // could mean (the wide plan is consistent): whichever side the
            // DJ picks, a loser's cue within that range of one of the
            // winner's is that cue, so the save settles the track instead
            // of offering it again after every save (#267).
            if (wide.kind == SyncPlan::Kind::AlreadyConsistent) {
                takeWinnersPlace(result.cuesIfAWins, match.trackA.cues, match.trackB.cues, tolerance.unsureUpToMs,
                                 tolerance.ms);
                takeWinnersPlace(result.cuesIfBWins, match.trackB.cues, match.trackA.cues, tolerance.unsureUpToMs,
                                 tolerance.ms);
            }
            // Both writes keep Engine's cues on the pads the other side
            // holds nothing on, as a choice from the start does: an empty
            // pad never beats an Engine cue, whoever wins (#332). Where the
            // plan before the question already wrote onto that side, its
            // pads were not read as Engine's, so the write onto Engine
            // takes them here, before the import's memory cues: one the
            // import numbered onto such a pad moves to a free pad. A cue no
            // pad is left for stays off Engine, and the question says so.
            if (aIsEngine != bIsEngine) {
                std::vector<CuePoint> &ontoEngine = aIsEngine ? result.cuesIfBWins : result.cuesIfAWins;
                const Track &x = aIsEngine ? match.trackB : match.trackA;
                std::vector<CuePoint> noPad;
                if (!emptyPadsDecide && !emptyPads.empty()) {
                    std::vector<int> startPads;
                    for (const CuePoint &cue : startCuesOf((aIsEngine ? original.trackA : original.trackB).cues)) {
                        if (cue.kind == CuePoint::Kind::Hot) {
                            startPads.push_back(cue.hotCueNumber);
                        }
                    }
                    noPad = keepEngineCuesOverEmptyPads(ontoEngine, x.cues, emptyPads, startPads, tolerance.ms,
                                                        tolerance.unsureUpToMs);
                }
                // The import may have found no pad for one already, Engine's
                // pad being written before it: the question names those too.
                for (const CuePoint &out : result.cuesLeftOut) {
                    const bool listed = std::any_of(noPad.begin(), noPad.end(), [&](const CuePoint &cue) {
                        return cue.isLoop == out.isLoop && cue.positionMs == out.positionMs;
                    });
                    if (!listed) {
                        noPad.push_back(out);
                    }
                }
                std::sort(noPad.begin(), noPad.end(), [](const CuePoint &a, const CuePoint &b) {
                    return a.isLoop != b.isLoop ? !a.isLoop : a.positionMs < b.positionMs;
                });
                result.cuesLeftOut = noPad;
                // One sentence says what stays on Engine's pads and what no
                // pad is left for; the page and the CLI do not say the cues
                // again (describeCuesLeftOut).
                const std::string said = describeNoPadLeft(noPad, emptyPads, ontoEngine, catalogDisplayName(x.format),
                                                           tolerance.unsureUpToMs);
                if (!said.empty()) {
                    const char last = result.reasonText.empty() ? '.' : result.reasonText.back();
                    result.reasonText += std::string(last == '?' || last == '.' ? " " : ". ") + said;
                }
            }
        }
    }

    // The 0:00 cues were the only difference: Engine's cues go onto
    // rekordbox over them, the write a sync makes so the next one is clean.
    // A choice stays a choice (both of its writes keep Engine's cue on its
    // pad), and a write onto Engine leaves the 0:00 cue for the next sync:
    // a plan has one direction.
    // So are Engine's cues over the other side's empty pads.
    if ((!startCues.empty() || emptyPadsDecide) && !result.needsChoice) {
        if (result.kind == SyncPlan::Kind::AlreadyConsistent) {
            const Track &x = aIsEngine ? match.trackB : match.trackA;
            result.kind = SyncPlan::Kind::Conflict;
            result.direction = toX;
            result.cuesToApply = x.cues;
        }
        if (result.direction == toX) {
            std::string text = describeStartCuesOverEngine(startCues);
            if (emptyPadsDecide) {
                text += (text.empty() ? "" : "; ")
                    + describeEngineCuesOverEmptyPads(emptyPads,
                                                      catalogDisplayName((aIsEngine ? match.trackB : match.trackA).format));
            }
            result.reason =
                startCues.empty() ? SyncPlan::Reason::EngineOverEmptyPad : SyncPlan::Reason::StartCueOverEngine;
            result.reasonText = std::move(text);
        }
    }
    // Whoever wins, a cue that is only a rounding away stays where it is.
    const std::vector<CuePoint> &onA = match.trackA.cues;
    const std::vector<CuePoint> &onB = match.trackB.cues;
    result.cuesIfAWins = keepExistingPlaces(std::move(result.cuesIfAWins), onB, tolerance.ms);
    result.cuesIfBWins = keepExistingPlaces(std::move(result.cuesIfBWins), onA, tolerance.ms);
    if (result.direction != SyncPlan::Direction::None) {
        result.cuesToApply = keepExistingPlaces(std::move(result.cuesToApply),
                                                result.direction == SyncPlan::Direction::ToA ? onA : onB, tolerance.ms);
    }
    // What a write leaves on the track it goes onto.
    const auto onto = [&](bool a, std::vector<CuePoint> cues) {
        const Track &scanned = a ? original.trackA : original.trackB;
        return withStartCuesOf(scanned.cues, (a ? match.trackA : match.trackB).cues, std::move(cues),
                               scanned.format == "engine", nullptr, scanned.engineCueWriteShiftMs);
    };
    if (result.direction != SyncPlan::Direction::None) {
        result.cuesToApply = onto(result.direction == SyncPlan::Direction::ToA, std::move(result.cuesToApply));
    }
    if (result.kind == SyncPlan::Kind::Conflict) {
        result.cuesIfAWins = onto(false, std::move(result.cuesIfAWins));
        result.cuesIfBWins = onto(true, std::move(result.cuesIfBWins));
    }
    if (!result.cuesIfKeepBoth.empty()) {
        result.cuesIfKeepBoth = onto(result.keepBothDirection == SyncPlan::Direction::ToA, std::move(result.cuesIfKeepBoth));
    }
    // Every write from Engine onto the other side leaves through here.
    if (aIsEngine != bIsEngine) {
        const std::vector<CuePoint> &own = (aIsEngine ? original.trackB : original.trackA).cues;
        std::vector<CuePoint> &fromEngine = aIsEngine ? result.cuesIfAWins : result.cuesIfBWins;
        fromEngine = keepColoursOverEngineOwn(std::move(fromEngine), own);
        if (result.direction == toX) {
            result.cuesToApply = keepColoursOverEngineOwn(std::move(result.cuesToApply), own);
        }
    }
    if (result.kind == SyncPlan::Kind::Conflict) {
        if (result.needsChoice) {
            const std::string said = result.reasonText;
            for (const std::string &text :
                 {describeStartCuesReplaced(result.cuesIfAWins, original.trackA, original.trackB, said, tolerance.ms),
                  describeStartCuesReplaced(result.cuesIfBWins, original.trackB, original.trackA, said, tolerance.ms)}) {
                if (!text.empty()) {
                    const char last = result.reasonText.empty() ? '.' : result.reasonText.back();
                    result.reasonText += (last == '?' || last == '.' ? " " : ". ") + text;
                }
            }
            // A question that is not about the pads themselves (an Engine
            // pad over a memory cue, a missing tempo) names the pads that
            // Engine winning takes off the other side (#333).
            const bool aIsEngineHere = original.trackA.format == "engine";
            if ((result.reason == SyncPlan::Reason::TempoUnsure || result.reason == SyncPlan::Reason::EngineMemoryOrHotCue)
                && aIsEngineHere != (original.trackB.format == "engine")) {
                const std::string text = describePadsGone(
                    aIsEngineHere ? result.cuesIfAWins : result.cuesIfBWins, aIsEngineHere ? original.trackA : original.trackB,
                    aIsEngineHere ? match.trackB : match.trackA, result.reasonText,
                    result.reason == SyncPlan::Reason::TempoUnsure ? tolerance.unsureUpToMs : tolerance.ms);
                if (!text.empty()) {
                    const char last = result.reasonText.empty() ? '.' : result.reasonText.back();
                    result.reasonText += (last == '?' || last == '.' ? " " : ". ") + text;
                }
            }
        }
    }
    if (aIsEngine != bIsEngine) {
        const Track &x = aIsEngine ? match.trackB : match.trackA;
        const std::string other = catalogDisplayName(x.format);
        std::vector<CuePoint> kept = loopPads.keptLoops;
        std::vector<CuePoint> &ontoX = aIsEngine ? result.cuesIfAWins : result.cuesIfBWins;
        std::vector<CuePoint> &ontoE = aIsEngine ? result.cuesIfBWins : result.cuesIfAWins;
        if (!ontoX.empty()) {
            // A question names the pads its Engine answer clears, the kept
            // loops' among them: that answer does what it says.
            if (!result.needsChoice) {
                keepLoopsOnOther(ontoX, kept);
            }
            keepMemoryLoopsOnOther(ontoX, loopPads);
        }
        if (result.direction == toX) {
            keepLoopsOnOther(result.cuesToApply, kept);
            keepMemoryLoopsOnOther(result.cuesToApply, loopPads);
        }
        if (!ontoE.empty()) {
            mapLoopsBackOntoEngine(ontoE, loopPads);
        }
        if (result.direction == toE) {
            mapLoopsBackOntoEngine(result.cuesToApply, loopPads);
        }
        if (!result.cuesIfKeepBoth.empty()) {
            mapLoopsBackOntoEngine(result.cuesIfKeepBoth, loopPads);
        }
        // The same question names what the other side winning takes off
        // Engine: a cue whose place no pad of that write holds (one only
        // moved to another pad stays).
        if (result.needsChoice && !ontoE.empty()
            && (result.reason == SyncPlan::Reason::TempoUnsure
                || result.reason == SyncPlan::Reason::EngineMemoryOrHotCue)) {
            const Track &scannedE = aIsEngine ? original.trackA : original.trackB;
            const double within =
                result.reason == SyncPlan::Reason::TempoUnsure ? tolerance.unsureUpToMs : tolerance.ms;
            Track gone = scannedE;
            gone.cues.clear();
            for (const CuePoint &cue : withoutJunkCues(scannedE.cues)) {
                // Kept by a pad only: Engine's cue point at that place keeps
                // no hot cue (round 4, N5).
                const bool kept = std::any_of(ontoE.begin(), ontoE.end(), [&](const CuePoint &w) {
                    return w.kind == CuePoint::Kind::Hot && w.isLoop == cue.isLoop && sameCuePlace(w, cue, within);
                });
                if (cue.kind == CuePoint::Kind::Hot && !kept) {
                    gone.cues.push_back(cue);
                }
            }
            const std::string text =
                describePadsGone({}, aIsEngine ? original.trackB : original.trackA, gone, result.reasonText, within);
            if (!text.empty()) {
                const char last = result.reasonText.empty() ? '.' : result.reasonText.back();
                result.reasonText += (last == '?' || last == '.' ? " " : ". ") + text;
            }
        }
        // The last word: no write onto the other side holds a pad pair it
        // did not have (Engine's hot cue beside a loop there, or a loop
        // beside a hot cue). The loop moves to the next free pad, and the
        // row says so; with no pad free the DJ is asked.
        const Track &scannedX = aIsEngine ? original.trackB : original.trackA;
        const Track &scannedE = aIsEngine ? original.trackA : original.trackB;
        std::string pairNote;    // a write's moves, on the row
        struct AnswerMove {
            int pad;
            int free;
            std::string span;
            bool bothLoops;  // the question's first sentence names both loops
        };
        std::vector<AnswerMove> answerMoves;  // Engine's answer's moves, in the question
        std::vector<int> noRoom;
        const auto separate = [&](std::vector<CuePoint> &write, bool say) {
            for (int pad = 1; pad <= FreePadCount; ++pad) {
                const bool had = hotCueOn(scannedX.cues, pad) && loopOn(scannedX.cues, pad) != nullptr;
                if (had || !hotCueOn(write, pad) || loopOn(write, pad) == nullptr) {
                    continue;
                }
                std::array<bool, FreePadCount> taken{};
                for (const std::vector<int> &pads : {padsHolding(write), padsHolding(scannedX.cues),
                                                     padsHolding(scannedE.cues), scannedX.padsTakenElsewhere}) {
                    for (const int held : pads) {
                        if (held >= 1 && held <= FreePadCount) {
                            taken[static_cast<std::size_t>(held - 1)] = true;
                        }
                    }
                }
                const int free = firstFreePad(taken, pad);
                if (free == 0) {
                    if (std::find(noRoom.begin(), noRoom.end(), pad) == noRoom.end()) {
                        noRoom.push_back(pad);
                    }
                    continue;
                }
                std::string movedSpan;
                for (CuePoint &cue : write) {
                    if (isHotLoop(cue) && cue.hotCueNumber == pad) {
                        movedSpan = loopSpan(cue);
                        cue.hotCueNumber = free;
                        break;
                    }
                }
                if (say) {
                    pairNote += std::string(pairNote.empty() ? "" : " ") + "The loop on pad " + std::to_string(pad)
                        + " in " + other + " goes onto pad " + std::to_string(free) + ": pad " + std::to_string(pad)
                        + " gets " + std::string(product_names::kEngineDj) + "'s hot cue.";
                } else {
                    answerMoves.push_back({pad, free, movedSpan,
                                           loopOn(scannedX.cues, pad) != nullptr
                                               && loopOn(scannedE.cues, pad) != nullptr});
                }
            }
        };
        const bool wasChoice = result.needsChoice;
        if (result.direction == toX) {
            separate(result.cuesToApply, true);
        }
        // Only a question's answer is written; a row writing onto Engine
        // leaves the other side as it is, and moves nothing there.
        if (wasChoice && !ontoX.empty()) {
            separate(ontoX, false);
        }
        if (!noRoom.empty()) {
            // Engine's answer puts its hot cue on the pad, and the loop
            // stays on Engine only; the other side's answer takes the hot
            // cue off Engine.
            const std::string engineName(product_names::kEngineDj);
            std::vector<CuePoint> engineWins = result.direction == toX ? result.cuesToApply : ontoX;
            engineWins.erase(std::remove_if(engineWins.begin(), engineWins.end(),
                                            [&](const CuePoint &cue) {
                                                return isHotLoop(cue)
                                                    && std::find(noRoom.begin(), noRoom.end(), cue.hotCueNumber)
                                                    != noRoom.end()
                                                    && hotCueOn(scannedE.cues, cue.hotCueNumber);
                                            }),
                             engineWins.end());
            // The other side's answer, where the plan was no question
            // before: Engine as it is, without the hot cues on those pads.
            // Nothing else changes on Engine (its memory cues' pads, its
            // cue point, its own hot cues stay).
            const auto offNoRoomPads = [&](std::vector<CuePoint> &cues) {
                cues.erase(std::remove_if(cues.begin(), cues.end(),
                                          [&](const CuePoint &cue) {
                                              return cue.kind == CuePoint::Kind::Hot && !cue.isLoop
                                                  && std::find(noRoom.begin(), noRoom.end(), cue.hotCueNumber)
                                                  != noRoom.end();
                                          }),
                           cues.end());
            };
            std::vector<CuePoint> otherWins = ontoE;
            if (!wasChoice || otherWins.empty()) {
                otherWins = withoutJunkCues(scannedE.cues);
                offNoRoomPads(otherWins);
                otherWins = onto(aIsEngine, std::move(otherWins));
            } else {
                // A question before: its answer kept Engine's hot cue on
                // those pads, which this answer takes off (round 4: the
                // same question came back after it).
                offNoRoomPads(otherWins);
            }
            const std::string pads = padList(noRoom);
            // Each with its place, so the DJ knows which cue and which loop.
            std::string hotPlaces;
            std::string loopPlaces;
            std::string loopSpans;  // without brackets, for "loop (a to b)"
            // Round 6 (review 5, S3): a loop Engine holds is named as
            // Engine DJ's, not as "the loop on pad 1 in rekordbox", which
            // may hold another loop there.
            bool enginesLoops = true;
            for (const int pad : noRoom) {
                for (const CuePoint &cue : withoutJunkCues(scannedE.cues)) {
                    if (cue.kind == CuePoint::Kind::Hot && !cue.isLoop && cue.hotCueNumber == pad) {
                        hotPlaces += (hotPlaces.empty() ? "" : ", ") + formatCuePosition(cue.positionMs);
                    }
                }
                const std::vector<CuePoint> &written = result.direction == toX ? result.cuesToApply : ontoX;
                if (const CuePoint *loop = loopOn(written, pad)) {
                    loopPlaces += (loopPlaces.empty() ? "" : ", ") + loopSpan(*loop);
                    loopSpans += (loopSpans.empty() ? "" : ", ") + formatCuePosition(loop->positionMs) + " to "
                        + formatCuePosition(loop->loopEndMs);
                    const std::vector<CuePoint> engineCues = withoutJunkCues(scannedE.cues);
                    enginesLoops = enginesLoops
                        && std::any_of(engineCues.begin(), engineCues.end(), [&](const CuePoint &cue) {
                               return isHotLoop(cue) && sameCuePlace(cue, *loop, tolerance.ms)
                                   && std::abs(cue.loopEndMs - loop->loopEndMs) < tolerance.ms;
                           });
                } else {
                    enginesLoops = false;
                }
            }
            const bool one = noRoom.size() == 1;
            const std::string hotCues =
                engineName + "'s hot cue" + (one ? "" : "s") + (hotPlaces.empty() ? "" : " (" + hotPlaces + ")");
            const std::string share = enginesLoops
                ? hotCues + " and loop" + (one ? "" : "s") + " (" + loopSpans + ") would share pad" + (one ? " " : "s ")
                    + pads + " in " + other
                : hotCues + " and the loop" + (one ? "" : "s") + " on pad" + (one ? " " : "s ") + pads + " in " + other
                    + (loopPlaces.empty() ? "" : " " + loopPlaces) + " would share " + (one ? "that pad" : "those pads");
            const std::string text = share
                + ", and a player shows only one; every other pad holds a cue point. " + engineName
                + "'s cues put the hot cue there and take the loop off " + other + ", so it stays on " + engineName
                + " only; " + other
                + "'s cues take the hot cue off " + engineName + ". Or clear a pad in Browse Library, then Sync again";
            const std::string before = wasChoice ? result.reasonText : std::string();
            makeChoice(result, SyncPlan::Reason::LoopOnOtherPad,
                       before.empty() ? text : before + (before.back() == '.' ? " " : ". ") + text);
            (aIsEngine ? result.cuesIfAWins : result.cuesIfBWins) = std::move(engineWins);
            (aIsEngine ? result.cuesIfBWins : result.cuesIfAWins) = std::move(otherWins);
        }
        result.engineLoopsLeftOut = loopPads.leftOut;
        const PadSides padSides{x, aIsEngine ? match.trackA : match.trackB, scannedX, scannedE};
        // A row writing onto Engine moves nothing on the other side: no
        // move is said there (a loop left out still is, it stays so).
        LoopPadPass said = loopPads;
        if (!result.needsChoice && result.direction == toE) {
            said.toFreePad.clear();
        }
        result.padNote = describeLoopPads(said, other, padSides);
        if (!pairNote.empty()) {
            result.padNote += (result.padNote.empty() ? "" : " ") + pairNote;
        }
        if (result.needsChoice) {
            // Which loop each answer overwrites: they may be two loops,
            // and this question has no third way out.
            for (const LoopRenumbered &pair : loopPads.comparedWith) {
                const std::string engineName(product_names::kEngineDj);
                const CuePoint *engineLoop = loopOn(scannedE.cues, pair.enginePad);
                const CuePoint *ownLoop = loopOn(scannedX.cues, pair.otherPad);
                const std::string m = std::to_string(pair.otherPad);
                const std::string n = std::to_string(pair.enginePad);
                const char last = result.reasonText.empty() ? '.' : result.reasonText.back();
                result.reasonText += std::string(last == '?' || last == '.' ? " " : ". ") + engineName + "'s loop " + n
                    + (engineLoop ? " " + loopSpan(*engineLoop) : std::string()) + " is compared with the loop on pad " + m
                    + " in " + other + (ownLoop ? " " + loopSpan(*ownLoop) : std::string()) + ": "
                    + padNTaken(scannedX, scannedE, pair.enginePad) + ". They may be two loops: " + engineName
                    + "'s cues put its loop on pad " + m + " in " + other + ", over the loop there; " + other
                    + "'s cues put the pad " + m + " loop on " + engineName + " as its loop " + n + ", over "
                    + engineName + "'s";
            }
        }
        if (result.needsChoice) {
            // #516: a pad's first difference is a cue, so compareHotCues
            // never reached its loops. Where both sides hold a different
            // loop there, each answer loses one of them: say so, unless the
            // text names that pad already.
            const auto named = [&](int pad) {
                const std::string needle = "ad " + std::to_string(pad);
                for (std::size_t at = result.reasonText.find(needle); at != std::string::npos;
                     at = result.reasonText.find(needle, at + 1)) {
                    const std::size_t end = at + needle.size();
                    if (at > 0 && (result.reasonText[at - 1] == 'P' || result.reasonText[at - 1] == 'p')
                        && (end >= result.reasonText.size()
                            || !std::isdigit(static_cast<unsigned char>(result.reasonText[end])))) {
                        return true;
                    }
                }
                return false;
            };
            for (int pad = 1; pad <= FreePadCount; ++pad) {
                const CuePoint *xLoop = loopOn(scannedX.cues, pad);
                const CuePoint *eLoop = loopOn(scannedE.cues, pad);
                if (xLoop == nullptr || eLoop == nullptr || sameCuePlace(*xLoop, *eLoop, tolerance.ms)) {
                    continue;
                }
                const bool compared = std::any_of(loopPads.comparedWith.begin(), loopPads.comparedWith.end(),
                                                  [&](const LoopRenumbered &pair) {
                                                      return pair.enginePad == pad || pair.otherPad == pad;
                                                  });
                // The same loop on another pad is renumbered, not replaced.
                const auto elsewhere = [&](const std::vector<CuePoint> &cues, const CuePoint &loop) {
                    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
                        return c.isLoop && c.hotCueNumber != loop.hotCueNumber && sameCuePlace(c, loop, tolerance.ms);
                    });
                };
                if (compared || elsewhere(scannedE.cues, *xLoop) || elsewhere(scannedX.cues, *eLoop)
                    || (result.reason == SyncPlan::Reason::LoopEndsDiffer && named(pad))) {
                    continue;
                }
                const char last = result.reasonText.empty() ? '.' : result.reasonText.back();
                result.reasonText += std::string(last == '?' || last == '.' ? " " : ". ") + "On pad "
                    + std::to_string(pad) + ", each side's cues take the other's loop off.";
            }
        }
        if (!answerMoves.empty()) {
            std::string answerNote;
            for (const AnswerMove &move : answerMoves) {
                const std::string pad = std::to_string(move.pad);
                const std::string free = std::to_string(move.free);
                const std::string engineName(product_names::kEngineDj);
                answerNote += std::string(answerNote.empty() ? "" : ", and ");
                if (move.bothLoops) {
                    answerNote += std::string("its loop") + (answerMoves.size() > 1 ? " on pad " + pad : std::string())
                        + " goes onto pad " + free + " in " + other + ", as pad " + pad + " gets " + engineName
                        + "'s hot cue";
                } else {
                    answerNote += engineName + "'s loop on pad " + pad + " " + move.span + " goes onto pad " + free
                        + " in " + other + ", as pad " + pad + " gets " + engineName + "'s hot cue";
                }
            }
            const char last = result.reasonText.empty() ? '.' : result.reasonText.back();
            result.reasonText += std::string(last == '?' || last == '.' ? " " : ". ") + "If "
                + std::string(product_names::kEngineDj) + " wins, " + answerNote + ".";
        }
        result.padPairs = padPairsOf((aIsEngine ? original.trackB : original.trackA).cues);
    } else if (result.reason == SyncPlan::Reason::PadsDiffer) {
        // Neither side is Engine: a pad holding a hot cue and a loop is a
        // difference like any other, named for what it is.
        for (const Track *side : {&original.trackA, &original.trackB}) {
            for (int pad = 1; pad <= FreePadCount; ++pad) {
                if (hotCueOn(side->cues, pad) && loopOn(side->cues, pad) != nullptr) {
                    result.reasonText += "; pad " + std::to_string(pad) + " holds a hot cue and a loop in "
                        + catalogDisplayName(side->format) + ", and a player shows only one";
                }
            }
        }
    }
    return result;
}

// The write leaves the track it goes onto as it is, to the millisecond.
bool changesNothing(const std::vector<CuePoint> &onto, const std::vector<CuePoint> &written)
{
    const CueChange change = describeCueChange(onto, written, 0.5);
    return onto.size() == written.size() && change.gainedHot == 0 && change.gainedMemory == 0
        && change.droppedHot == 0 && change.droppedMemory == 0;
}

}  // namespace

namespace
{

// A loop of Engine's own on a pad where the other side has none, kept by a
// write that also puts the other side's loop at that place onto the pad the
// other side has it on: written twice (#516, round 4). The other side's
// pad stands, as the write it is in takes the other side's pads; Engine's
// copy goes. Not for a loop beside a hot cue on its pad: that pad is
// Engine's own, and the last check says no to such a write. Only in the
// other side's answer to a question, whose text names the pad.
void dropEngineLoopCopies(SyncPlan &plan)
{
    const Track &a = plan.match.trackA;
    const Track &b = plan.match.trackB;
    if ((a.format == "engine") == (b.format == "engine")) {
        return;
    }
    const bool engineIsA = a.format == "engine";
    const Track &engine = engineIsA ? a : b;
    const Track &other = engineIsA ? b : a;
    const double toleranceMs = cueToleranceFor(a.bpm, b.bpm).ms;
    const auto samePlace = [&](const CuePoint &x, const CuePoint &y) {
        return x.isLoop && y.isLoop && std::abs(x.positionMs - y.positionMs) < toleranceMs
            && std::abs(x.loopEndMs - y.loopEndMs) < toleranceMs;
    };
    const auto padHolds = [](const std::vector<CuePoint> &cues, int pad, const auto &match) {
        return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
            return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad && match(c);
        });
    };
    const auto clean = [&](std::vector<CuePoint> &written) {
        std::erase_if(written, [&](const CuePoint &copy) {
            if (copy.kind != CuePoint::Kind::Hot || !copy.isLoop) {
                return false;
            }
            const int pad = copy.hotCueNumber;
            const auto same = [&](const CuePoint &c) { return samePlace(c, copy); };
            const bool engines = padHolds(engine.cues, pad, same);
            const bool besideHotCue = padHolds(engine.cues, pad, [](const CuePoint &c) { return !c.isLoop; });
            const bool othersHere = padHolds(other.cues, pad, [](const CuePoint &c) { return c.isLoop; });
            if (!engines || besideHotCue || othersHere) {
                return false;
            }
            // A pad it frees below a new cue of the write would be a pad an
            // import fills first: the next Sync would ask about it.
            const bool newAbove = std::any_of(written.begin(), written.end(), [&](const CuePoint &c) {
                return c.kind == CuePoint::Kind::Hot && c.hotCueNumber > pad
                    && !padHolds(engine.cues, c.hotCueNumber, [&](const CuePoint &own) {
                           return own.isLoop == c.isLoop && std::abs(own.positionMs - c.positionMs) < toleranceMs;
                       });
            });
            if (newAbove) {
                return false;
            }
            return std::any_of(written.begin(), written.end(), [&](const CuePoint &c) {
                return &c != &copy && c.kind == CuePoint::Kind::Hot && c.hotCueNumber != pad && samePlace(c, copy)
                    && padHolds(other.cues, c.hotCueNumber, same);
            });
        });
    };
    // Only an answer: unasked, no loop of Engine's moves.
    if (plan.needsChoice) {
        clean(engineIsA ? plan.cuesIfBWins : plan.cuesIfAWins);
    }
}

SyncPlan planChecked(const SyncMatch &original)
{
    SyncPlan result = planOnce(original, true);
    dropEngineLoopCopies(result);
    // A TempoUnsure choice one of whose answers writes nothing new would
    // be offered again after that save, every time (#267). Not offered:
    // the plan the fallback tolerance makes stands instead, and says why
    // it writes.
    if (result.needsChoice && result.reason == SyncPlan::Reason::TempoUnsure
        && (changesNothing(original.trackB.cues, result.cuesIfAWins)
            || changesNothing(original.trackA.cues, result.cuesIfBWins))) {
        SyncPlan fallback = planOnce(original, false);
        dropEngineLoopCopies(fallback);
        if (fallback.kind == SyncPlan::Kind::Conflict && fallback.reasonText.empty()) {
            fallback.reasonText = describeTempoUnsure(original.trackA, original.trackB)
                + ". Cues farther apart than that are both kept";
        }
        return fallback;
    }
    return result;
}

// Every write of the plan with the names and colours of the cues it keeps
// (#549): the target's own where nothing was asked, the picked side's in an
// answer to a question. Keeping both loops picks no side.
void keepLabels(SyncPlan &plan)
{
    const auto onto = [&](std::vector<CuePoint> &cues, bool a, bool answer) {
        const Track &target = a ? plan.match.trackA : plan.match.trackB;
        const Track &source = a ? plan.match.trackB : plan.match.trackA;
        cues = bringNamesAndColours(std::move(cues), source.cues, plan.positionToleranceMs, source.format == "engine");
        if (source.format == "engine") {
            // Not the shade Engine gave the target's own colour.
            cues = keepColoursOverEngineOwn(std::move(cues), target.cues);
        }
        cues = keepNamesAndColours(std::move(cues), target.cues, plan.positionToleranceMs, target.format == "engine",
                                   source.format == "engine", [&](const CuePoint &) { return LabelsBrought{answer, answer}; });
    };
    if (plan.direction != SyncPlan::Direction::None) {
        plan.cuesIfPicked = plan.cuesToApply;
        onto(plan.cuesIfPicked, plan.direction == SyncPlan::Direction::ToA, true);
        onto(plan.cuesToApply, plan.direction == SyncPlan::Direction::ToA, false);
    }
    onto(plan.cuesIfAWins, false, true);
    onto(plan.cuesIfBWins, true, true);
    onto(plan.cuesIfKeepBoth, plan.keepBothDirection == SyncPlan::Direction::ToA, false);
}

}  // namespace

SyncPlan SyncPlanner::plan(const SyncMatch &original, std::chrono::system_clock::time_point /*mtimeA*/,
                           std::chrono::system_clock::time_point /*mtimeB*/)
{
    // #516: the last word on every write, whatever planned it.
    SyncPlan result = planChecked(original);
    // Round 5: the same loop on two pads (sameLoopHoldOut). The planner's
    // rules cannot tell which pad is which, so they are not trusted with
    // it: with anything to do, the track is held out and the pads named.
    if (result.needsChoice || result.direction != SyncPlan::Direction::None) {
        const Track &a = original.trackA;
        const Track &b = original.trackB;
        if ((a.format == "engine") != (b.format == "engine")) {
            const bool aIsEngine = a.format == "engine";
            const std::string why =
                sameLoopHoldOut(aIsEngine ? a : b, aIsEngine ? b : a, cueToleranceFor(a.bpm, b.bpm).ms);
            if (!why.empty()) {
                holdOutTrack(result, why, "the same loop on two pads");
                return result;
            }
        }
    }
    applyLastCheck(result);
    keepLabels(result);
    return result;
}

namespace
{

// A loop is kept only as a loop ending where it did.
bool sameCue(const CuePoint &a, const CuePoint &b, double toleranceMs)
{
    return a.kind == b.kind && sameCuePlace(a, b, toleranceMs)
        && (a.kind != CuePoint::Kind::Hot || a.hotCueNumber == b.hotCueNumber);
}

bool containsCue(const std::vector<CuePoint> &cues, const CuePoint &cue, double toleranceMs)
{
    for (const CuePoint &other : cues) {
        if (sameCue(cue, other, toleranceMs)) {
            return true;
        }
    }
    return false;
}

}  // namespace

CueChange describeCueChange(const std::vector<CuePoint> &current, const std::vector<CuePoint> &written,
                            double toleranceMs)
{
    CueChange change;
    for (const CuePoint &cue : written) {
        const bool hot = cue.kind == CuePoint::Kind::Hot;
        if (containsCue(current, cue, toleranceMs)) {
            (hot ? change.keptHot : change.keptMemory)++;
        } else {
            (hot ? change.gainedHot : change.gainedMemory)++;
        }
    }
    for (const CuePoint &cue : current) {
        if (!containsCue(written, cue, toleranceMs)) {
            (cue.kind == CuePoint::Kind::Hot ? change.droppedHot : change.droppedMemory)++;
        }
    }
    return change;
}

}  // namespace seabass::domain
