// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/sync_last_check.hpp"

#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"
#include "domain/product_names.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <set>
#include <tuple>

namespace seabass::domain
{

namespace
{

// Its own small words on purpose (see the header): nothing here comes from
// the planner, so a mistake there is not repeated here.

constexpr int Pads = 8;

bool onPad(const CuePoint &cue)
{
    return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber >= 1 && cue.hotCueNumber <= Pads;
}

// One cue at one place: a cue against a cue, a loop against a loop that
// also ends there.
bool atPlace(const CuePoint &a, const CuePoint &b, double withinMs)
{
    return a.isLoop == b.isLoop && std::abs(a.positionMs - b.positionMs) < withinMs
        && (!a.isLoop || std::abs(a.loopEndMs - b.loopEndMs) < withinMs);
}

// The cues a Sync deals with: a cue the preference ignores (one in the
// first second) is never written over and never copied.
std::vector<CuePoint> counted(const std::vector<CuePoint> &cues)
{
    std::vector<CuePoint> out;
    for (const CuePoint &cue : cues) {
        if (!isJunkCue(cue)) {
            out.push_back(cue);
        }
    }
    return out;
}

bool holdsAt(const std::vector<CuePoint> &cues, const CuePoint &cue, double withinMs)
{
    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) { return atPlace(c, cue, withinMs); });
}

int countAt(const std::vector<CuePoint> &cues, const CuePoint &cue, double withinMs, bool hotOnly,
            bool sameKind)
{
    return static_cast<int>(std::count_if(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return (!hotOnly || onPad(c)) && (!sameKind || c.kind == cue.kind) && atPlace(c, cue, withinMs);
    }));
}

bool hasOn(const std::vector<CuePoint> &cues, int pad, bool isLoop)
{
    return std::any_of(cues.begin(), cues.end(),
                       [&](const CuePoint &c) { return onPad(c) && c.hotCueNumber == pad && c.isLoop == isLoop; });
}

// The four kinds a rule counts apart: a hot cue, a hot loop, a memory cue
// (on Engine its cue point) and a memory loop.
int kindOf(const CuePoint &cue)
{
    return (cue.kind == CuePoint::Kind::Hot ? 0 : 2) + (cue.isLoop ? 1 : 0);
}

int countOfKind(const std::vector<CuePoint> &cues, const CuePoint &cue, double withinMs)
{
    return static_cast<int>(std::count_if(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return kindOf(c) == kindOf(cue) && atPlace(c, cue, withinMs);
    }));
}

// A text names a place only as itself: "0:10.000" is not in "10:10.000".
bool namesPlace(const std::string &text, const std::string &at)
{
    for (std::size_t i = text.find(at); i != std::string::npos; i = text.find(at, i + 1)) {
        if (i == 0 || !std::isdigit(static_cast<unsigned char>(text[i - 1]))) {
            return true;
        }
    }
    return false;
}

// m:ss.mmm, the way every text spells a place.
std::string place(double ms)
{
    const long long total = std::llround(std::max(0.0, ms));
    char text[48];
    std::snprintf(text, sizeof text, "%lld:%02lld.%03lld", total / 60000, (total / 1000) % 60, total % 1000);
    return text;
}

// The pad numbers a text names for one side: "pad 3", "Pad 3", "pads 2, 5
// and 7". A mention given to the other side ("rekordbox's pad 2", "pad 2 in
// rekordbox", "off rekordbox") is not this side's; one given to neither
// side counts for both.
std::set<int> padsNamed(const std::string &text, const std::string &side, const std::string &otherSide)
{
    std::set<int> out;
    const auto before = [&](std::size_t at, const std::string &name) {
        for (const std::string &head : {name + "'s ", name + " "}) {
            if (at >= head.size() && text.compare(at - head.size(), head.size(), head) == 0) {
                return true;
            }
        }
        return false;
    };
    const auto after = [&](std::size_t end, const std::string &name) {
        for (const std::string &tail : {" in " + name, " off " + name, " on " + name}) {
            if (text.compare(end, tail.size(), tail) == 0) {
                return true;
            }
        }
        return false;
    };
    for (std::size_t at = 0; at < text.size(); ++at) {
        if ((text[at] != 'p' && text[at] != 'P') || text.compare(at + 1, 2, "ad") != 0
            || (at > 0 && std::isalpha(static_cast<unsigned char>(text[at - 1])))) {
            continue;
        }
        std::size_t i = at + 3;
        if (i < text.size() && text[i] == 's') {
            ++i;
        }
        // A list: numbers joined by ", " and " and ", each perhaps with
        // its place in brackets.
        std::set<int> list;
        while (i < text.size() && text[i] == ' ') {
            ++i;
            if (i >= text.size() || !std::isdigit(static_cast<unsigned char>(text[i]))) {
                break;
            }
            int n = 0;
            while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
                n = n * 10 + (text[i] - '0');
                ++i;
            }
            list.insert(n);
            if (text.compare(i, 2, " (") == 0) {
                const std::size_t close = text.find(')', i);
                if (close == std::string::npos) {
                    break;
                }
                i = close + 1;
            }
            if (text.compare(i, 2, ", ") == 0) {
                ++i;
            } else if (text.compare(i, 5, " and ") == 0) {
                i += 4;
            } else {
                break;
            }
        }
        const bool others = before(at, otherSide) || after(i, otherSide);
        const bool ours = before(at, side) || after(i, side);
        if (ours || !others) {
            out.insert(list.begin(), list.end());
        }
    }
    return out;
}

// A pad that holds other things on the two sides.
bool padDiffers(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b, int pad, double withinMs)
{
    const auto on = [pad](const std::vector<CuePoint> &cues) {
        std::vector<CuePoint> out;
        for (const CuePoint &c : cues) {
            if (onPad(c) && c.hotCueNumber == pad) {
                out.push_back(c);
            }
        }
        return out;
    };
    const std::vector<CuePoint> onA = on(a);
    const std::vector<CuePoint> onB = on(b);
    if (onA.size() != onB.size()) {
        return true;
    }
    return std::any_of(onA.begin(), onA.end(), [&](const CuePoint &c) { return !holdsAt(onB, c, withinMs); });
}

}  // namespace

std::string lastCheckProblem(const Track &source, const Track &target, const std::vector<CuePoint> &written,
                             const std::string &said, const std::vector<CuePoint> &saidOut, bool question,
                             double toleranceMs, double placeMs, bool wholeSource)
{
    const bool ontoEngine = target.format == "engine";
    const std::vector<CuePoint> from = counted(source.cues);
    const std::vector<CuePoint> had = counted(target.cues);
    const std::vector<CuePoint> after = counted(written);
    const Track &engine = ontoEngine ? target : source;
    const Track &other = ontoEngine ? source : target;
    const std::set<int> named =
        padsNamed(said, catalogDisplayName(target.format), catalogDisplayName(source.format));
    const bool morePads = question && said.find(" more pad") != std::string::npos;
    // #516: "rekordbox loop (2:00.000 to 2:02.000)" describes a pad's own
    // loop in a row. For the target's loop it says what goes; for the
    // source's loop it says nothing of what the target loses at that place.
    std::string placesSaid = said;
    const std::string sourceLoop = " " + catalogDisplayName(source.format) + " loop (";
    for (std::size_t open = placesSaid.find(sourceLoop); open != std::string::npos; open = placesSaid.find(sourceLoop, open)) {
        const std::size_t close = placesSaid.find(')', open);
        if (close == std::string::npos) {
            break;
        }
        placesSaid.erase(open, close - open + 1);
    }
    const auto saysSo = [&](const CuePoint &cue) {
        // A loop whose length a question is about is named by its end.
        if (namesPlace(placesSaid, place(cue.positionMs))
            || (cue.isLoop && namesPlace(placesSaid, place(cue.loopEndMs)))) {
            return true;
        }
        if (!onPad(cue)) {
            return false;
        }
        // #516: where the source holds another loop on this pad, "pad 4"
        // does not say which loop goes: only its place does. Only a question
        // that names no further pads says it so: an Export row names the
        // record's place, and the merge names its pads.
        if (question && !morePads && cue.isLoop
            && std::any_of(from.begin(), from.end(), [&](const CuePoint &c) {
                   return c.isLoop && onPad(c) && c.hotCueNumber == cue.hotCueNumber && !atPlace(c, cue, placeMs);
               })) {
            return false;
        }
        return named.count(cue.hotCueNumber) != 0
            || (morePads && padDiffers(counted(source.cues), counted(target.cues), cue.hotCueNumber, placeMs));
    };

    // 1. No pad pair on the other side it did not have.
    if (!ontoEngine) {
        for (int pad = 1; pad <= Pads; ++pad) {
            if (hasOn(written, pad, false) && hasOn(written, pad, true)
                && !(hasOn(target.cues, pad, false) && hasOn(target.cues, pad, true))) {
                return "1: pad " + std::to_string(pad) + " would hold a hot cue and a loop";
            }
        }
    }
    // 2. One hot cue and one loop an Engine pad.
    if (ontoEngine) {
        for (int pad = 1; pad <= Pads; ++pad) {
            for (const bool isLoop : {false, true}) {
                const auto count = std::count_if(written.begin(), written.end(), [&](const CuePoint &c) {
                    return onPad(c) && c.hotCueNumber == pad && c.isLoop == isLoop;
                });
                if (count > 1) {
                    return std::string("2: two ") + (isLoop ? "loops" : "hot cues") + " on Engine pad "
                        + std::to_string(pad);
                }
            }
        }
    }
    // 3. Nothing twice at a place either side holds once. Engine holds a
    // memory cue as a pad and as its cue point, so only its pads count;
    // the other side's pads and memory cues count apart. Twice is within
    // the fallback tolerance (60 ms, which holds the 52 ms an MP3 decoder
    // shifts by), not half a beat: two hot cues 100 ms apart on two pads
    // are two cues (round 4 of the review, S1). Loops within the pair's
    // tolerance, as the hold-out before planning and the planner read
    // them: two loops 100 ms apart are one loop twice (round 6, review 5's
    // S1).
    for (const CuePoint &cue : after) {
        if (ontoEngine && !onPad(cue)) {
            continue;
        }
        const double twiceMs = cue.isLoop ? placeMs : std::min(placeMs, CueFallbackToleranceMs);
        const int now = countAt(after, cue, twiceMs, ontoEngine, !ontoEngine);
        const int before = countAt(had, cue, twiceMs, ontoEngine, !ontoEngine);
        // Onto Engine, as often as the source holds it as one kind: a loop
        // rekordbox holds as a hot loop and as a memory loop is one loop
        // (Engine's import gives that memory loop no slot of its own).
        int there = countAt(from, cue, twiceMs, true, false);
        if (ontoEngine) {
            there = 0;
            for (const CuePoint &own : from) {
                if (atPlace(own, cue, twiceMs)) {
                    there = std::max(there, countOfKind(from, own, twiceMs));
                }
            }
        }
        if (now > std::max({1, before, there})) {
            // Loops counted at the wider tolerance that are not all within
            // the 60 ms are two loops or more, too close together for
            // Seabass to tell apart, not one loop twice: named with their
            // places, so the text gives no advice to delete one (round 7,
            // review 6's M1, as sameLoopHoldOut says it).
            std::vector<CuePoint> loops;
            for (const CuePoint &c : after) {
                if ((!ontoEngine || onPad(c)) && (ontoEngine || c.kind == cue.kind) && atPlace(c, cue, twiceMs)) {
                    loops.push_back(c);
                }
            }
            const double sameMs = std::min(placeMs, CueFallbackToleranceMs);
            const bool allSame = std::all_of(loops.begin(), loops.end(), [&](const CuePoint &a) {
                return std::all_of(loops.begin(), loops.end(), [&](const CuePoint &b) { return atPlace(a, b, sameMs); });
            });
            if (cue.isLoop && !allSame) {
                std::sort(loops.begin(), loops.end(), [](const CuePoint &a, const CuePoint &b) {
                    return std::tie(a.hotCueNumber, a.positionMs, a.loopEndMs)
                        < std::tie(b.hotCueNumber, b.positionMs, b.loopEndMs);
                });
                const bool pads = onPad(cue);
                std::string text = pads ? "the loops on pads " : "the memory loops ";
                for (std::size_t i = 0; i < loops.size(); ++i) {
                    text += (i == 0 ? "" : i + 1 == loops.size() ? " and " : ", ")
                        + (pads ? std::to_string(loops[i].hotCueNumber) + " " : std::string()) + "("
                        + place(loops[i].positionMs) + " to " + place(loops[i].loopEndMs) + ")";
                }
                return "3: " + text + " would be too close together";
            }
            return "3: " + std::string(cue.isLoop ? "the loop" : "the cue") + " at " + place(cue.positionMs)
                + " would be there " + std::to_string(now) + " times";
        }
    }
    // 4. What the target had stays, one for one and of its kind, or is
    // named: a cue on a pad stays on that pad, a memory cue (Engine's cue
    // point) as often at its place.
    for (const CuePoint &cue : had) {
        const bool stays = onPad(cue) ? std::any_of(after.begin(), after.end(),
                                                    [&](const CuePoint &c) {
                                                        return onPad(c) && c.hotCueNumber == cue.hotCueNumber
                                                            && kindOf(c) == kindOf(cue) && atPlace(c, cue, toleranceMs);
                                                    })
                                      : countOfKind(after, cue, toleranceMs) >= countOfKind(had, cue, toleranceMs);
        if (!stays && !saysSo(cue)) {
            return "4: " + std::string(cue.isLoop ? "the loop" : "the cue")
                + (onPad(cue) ? " on pad " + std::to_string(cue.hotCueNumber) : std::string()) + " at "
                + place(cue.positionMs) + " would go unsaid";
        }
    }
    // 5. What the source holds on its pads, and its memory loops, arrives,
    // or is said to stay out. Not for a write that carries only part of
    // its source on purpose (round 6, review 5's M1).
    for (const CuePoint &cue : wholeSource ? from : std::vector<CuePoint>{}) {
        if (!onPad(cue) && !cue.isLoop) {
            continue;
        }
        // Engine DJ's import keeps one loop a start: a memory loop that
        // starts where a hot loop of the source starts is held by it, and
        // never arrives on its own (as translateCuesForEngine does; round 4
        // of the review, S1).
        const bool heldByHotLoop = ontoEngine && !onPad(cue) && std::any_of(from.begin(), from.end(), [&](const CuePoint &c) {
            return onPad(c) && c.isLoop && std::abs(c.positionMs - cue.positionMs) < 1.0;
        });
        if (heldByHotLoop) {
            continue;
        }
        if (!holdsAt(after, cue, toleranceMs) && !holdsAt(saidOut, cue, toleranceMs) && !saysSo(cue)) {
            return "5: " + std::string(cue.isLoop ? "the loop" : "the cue") + " at " + place(cue.positionMs)
                + " would not arrive, unsaid";
        }
    }
    // 6. Engine's own stays on its number: a pad of Engine's that is no
    // memory cue of the other side's, written at its place on another pad.
    // A loop beside Engine's hot cue never moves; anything else only where
    // the source holds it on that pad itself.
    if (ontoEngine) {
        const std::vector<CuePoint> otherCues = counted(other.cues);
        for (const CuePoint &own : counted(engine.cues)) {
            if (!onPad(own)) {
                continue;
            }
            const bool translation = std::any_of(otherCues.begin(), otherCues.end(), [&](const CuePoint &c) {
                return c.kind == CuePoint::Kind::Memory && atPlace(c, own, toleranceMs);
            });
            const bool stays = std::any_of(after.begin(), after.end(), [&](const CuePoint &c) {
                return onPad(c) && c.hotCueNumber == own.hotCueNumber && atPlace(c, own, toleranceMs);
            });
            if (translation || stays) {
                continue;
            }
            const bool besideHotCue = own.isLoop && hasOn(engine.cues, own.hotCueNumber, false);
            for (const CuePoint &c : after) {
                // Engine's own second copy at that place, on its own pad,
                // is no move (a hot cue: a loop twice is held out first).
                const bool ownCopy = std::any_of(engine.cues.begin(), engine.cues.end(), [&](const CuePoint &o) {
                    return onPad(o) && o.hotCueNumber == c.hotCueNumber && atPlace(o, c, toleranceMs);
                });
                if (!onPad(c) || c.hotCueNumber == own.hotCueNumber || !atPlace(c, own, toleranceMs) || ownCopy) {
                    continue;
                }
                const bool sourceHasIt = std::any_of(from.begin(), from.end(), [&](const CuePoint &s) {
                    return onPad(s) && s.hotCueNumber == c.hotCueNumber && atPlace(s, c, toleranceMs);
                });
                if (besideHotCue || !sourceHasIt) {
                    return "6: Engine's " + std::string(own.isLoop ? "loop " : "hot cue ") + std::to_string(own.hotCueNumber)
                        + " would become pad " + std::to_string(c.hotCueNumber);
                }
            }
        }
    }
    return {};
}

void holdOutTrack(SyncPlan &plan, const std::string &text, const std::string &why)
{
    plan.kind = SyncPlan::Kind::Conflict;
    plan.needsChoice = true;
    plan.direction = SyncPlan::Direction::None;
    plan.cuesToApply.clear();
    plan.cuesIfAWins.clear();
    plan.cuesIfBWins.clear();
    plan.cuesIfKeepBoth.clear();
    plan.keepBothDirection = SyncPlan::Direction::None;
    plan.keepBothLabel.clear();
    plan.choiceLabelA.clear();
    plan.choiceLabelB.clear();
    plan.offersA = false;
    plan.offersB = false;
    plan.reason = SyncPlan::Reason::LoopsHeldOut;
    plan.reasonText = text;
    plan.padNote.clear();
    // Nothing is written, so nothing "stays off" either.
    plan.cuesLeftOut.clear();
    plan.engineLoopsLeftOut.clear();
    plan.lastCheck = why;
}

// The last check's finding, "3: the loop at 2:00.000 would be there 2
// times", as the DJ reads it: what the answer not offered would do to
// `target`, and what to change to have it back.
std::string lastCheckSays(const std::string &problem, const Track &source, const Track &target,
                          const std::string &toHaveIt)
{
    const std::string targetName = catalogDisplayName(target.format);
    const std::string sourceName = catalogDisplayName(source.format);
    const bool ontoEngine = target.format == "engine";
    const std::string rest = problem.size() > 3 ? problem.substr(3) : problem;
    const auto cut = [&](const std::string &tail) {
        const std::size_t at = rest.rfind(tail);
        return at == std::string::npos ? rest : rest.substr(0, at);
    };
    std::string what;
    std::string thing = rest.rfind("the cue", 0) == 0 ? "that cue" : "that loop";
    switch (problem.empty() ? '0' : problem.front()) {
    case '1':
        what = targetName + "'s " + rest;
        thing = "that hot cue or that loop";
        break;
    case '3': {
        // Loops too close together to tell apart: deleting or moving one
        // would lose a loop the DJ made, so no advice follows.
        const std::string tooClose = " would be too close together";
        if (rest.size() > tooClose.size() && rest.compare(rest.size() - tooClose.size(), tooClose.size(), tooClose) == 0) {
            return targetName + "'s " + rest.substr(4) + " for Seabass to tell apart.";
        }
        const std::size_t at = rest.find(" would be there ");
        const std::string times = at == std::string::npos ? "" : rest.substr(at + 16);
        what = targetName + " would get " + rest.substr(0, at)
            + (times.rfind("2 times", 0) == 0 ? " twice" : " " + times);
        break;
    }
    case '4':
        what = targetName + "'s " + cut(" would go unsaid").substr(4) + " would go";
        break;
    case '5':
        what = sourceName + "'s " + cut(" would not arrive, unsaid").substr(4) + " would not reach " + targetName;
        break;
    case '6': {
        std::string moved = cut("");
        const std::string engine = "Engine's ";
        if (moved.rfind(engine, 0) == 0) {
            moved = std::string(product_names::kEngineDj) + "'s " + moved.substr(engine.size());
        }
        const std::size_t at = moved.find(" would become pad ");
        what = at == std::string::npos ? moved : moved.substr(0, at) + " would move to pad " + moved.substr(at + 18);
        thing = moved.find("'s loop ") != std::string::npos ? "that loop" : "that hot cue";
        break;
    }
    default:
        what = targetName + " would lose a loop or get one twice";
        break;
    }
    return what + ". " + toHaveIt + ", delete or move " + thing + " in "
        + (ontoEngine ? std::string("Browse Library, then Sync again.")
                      : targetName + ", export the track again, then Sync again.");
}

namespace
{

// Takes the sentences about an answer that is not offered off a question:
// "If rekordbox wins, ...", "Choosing rekordbox also replaces ...",
// "rekordbox's cues put ...", and the clause "; rekordbox's cues take ..."
// after what the other answer does.
void dropSentencesAbout(std::string &text, const std::string &side)
{
    const auto sentenceEnd = [&](std::size_t from) {
        const std::size_t end = text.find(". ", from);
        return end == std::string::npos ? text.size() : end;
    };
    for (const std::string &head : {"If " + side + " wins, ", "Choosing " + side + " also ", side + "'s cues "}) {
        for (std::size_t at = text.find(head); at != std::string::npos; at = text.find(head, at)) {
            if (at >= 2 && text.compare(at - 2, 2, "; ") == 0) {
                // A clause: the sentence keeps its start and its period.
                text.erase(at - 2, sentenceEnd(at) - (at - 2));
                continue;
            }
            if (at != 0 && (at < 2 || (text.compare(at - 2, 2, ". ") != 0 && text.compare(at - 2, 2, "? ") != 0))) {
                ++at;
                continue;
            }
            const std::size_t end = sentenceEnd(at);
            text.erase(at, std::min(text.size(), end + 2) - at);
        }
    }
    while (!text.empty() && text.back() == ' ') {
        text.pop_back();
    }
}

}  // namespace

void applyLastCheck(SyncPlan &plan)
{
    const Track &a = plan.match.trackA;
    const Track &b = plan.match.trackB;
    const bool aIsEngine = a.format == "engine";
    if (aIsEngine == (b.format == "engine")) {
        return;
    }
    const Track &engine = aIsEngine ? a : b;
    const bool engineHasLoop = std::any_of(engine.cues.begin(), engine.cues.end(),
                                           [](const CuePoint &c) { return onPad(c) && c.isLoop; });
    if (!engineHasLoop) {
        return;
    }
    const CueTolerance tolerance = cueToleranceFor(a.bpm, b.bpm);
    const double placeMs = tolerance.ms;
    const double withinMs = plan.reason == SyncPlan::Reason::TempoUnsure ? std::max(tolerance.ms, tolerance.unsureUpToMs)
                                                                         : tolerance.ms;
    const std::string said = plan.reasonText + " " + plan.padNote;
    std::vector<CuePoint> saidOut = plan.cuesLeftOut;
    saidOut.insert(saidOut.end(), plan.engineLoopsLeftOut.begin(), plan.engineLoopsLeftOut.end());
    // Onto A from B, or onto B from A.
    const auto problem = [&](const std::vector<CuePoint> &written, bool ontoA) {
        return lastCheckProblem(ontoA ? b : a, ontoA ? a : b, written, said, saidOut, plan.needsChoice, withinMs,
                                placeMs);
    };

    // Round 4 of the review, N1: the text says what the write would do
    // (a loop lost, one twice, one moved, a hot cue moved), not always
    // "losing one". `why` is the first finding; its write went onto A or
    // onto B.
    const auto holdOut = [&](const std::string &why, bool ontoA, const std::string &all) {
        std::string text = "Seabass leaves the cues of this track alone: syncing them, "
            + lastCheckSays(why, ontoA ? b : a, ontoA ? a : b, "To sync it");
        text.pop_back();  // the held-out texts end without a period
        holdOutTrack(plan, text, all);
    };

    if (!plan.needsChoice) {
        if (plan.direction == SyncPlan::Direction::None) {
            return;
        }
        const bool ontoA = plan.direction == SyncPlan::Direction::ToA;
        const std::string why = problem(plan.cuesToApply, ontoA);
        if (!why.empty()) {
            holdOut(why, ontoA, why);
        }
        return;
    }
    const std::string whyA = problem(plan.cuesIfAWins, false);
    const std::string whyB = problem(plan.cuesIfBWins, true);
    std::string whyBoth;
    if (!plan.cuesIfKeepBoth.empty()) {
        whyBoth = problem(plan.cuesIfKeepBoth, plan.keepBothDirection == SyncPlan::Direction::ToA);
    }
    const bool keepsBoth = !plan.cuesIfKeepBoth.empty() && whyBoth.empty();
    if (!whyA.empty() && !whyB.empty() && !keepsBoth) {
        holdOut(whyA, false, whyA + "; " + whyB + (whyBoth.empty() ? "" : "; " + whyBoth));
        return;
    }
    std::string why;
    for (const auto &[failing, offers, cues, side] :
         {std::tuple{&whyA, &plan.offersA, &plan.cuesIfAWins, &a}, std::tuple{&whyB, &plan.offersB, &plan.cuesIfBWins, &b}}) {
        if (failing->empty()) {
            continue;
        }
        *offers = false;
        cues->clear();
        // Round 4 of the review, S3: what that answer would do, and how
        // to have it back; nothing more of what it would take.
        const Track &target = side == &a ? b : a;
        dropSentencesAbout(plan.reasonText, catalogDisplayName(side->format));
        const char last = plan.reasonText.empty() ? '.' : plan.reasonText.back();
        plan.reasonText += std::string(last == '.' || last == '?' ? " " : ". ") + catalogDisplayName(side->format)
            + "'s cues are not offered here: " + lastCheckSays(*failing, *side, target);
        why += (why.empty() ? "" : "; ") + *failing;
    }
    if (!whyBoth.empty()) {
        plan.cuesIfKeepBoth.clear();
        plan.keepBothLabel.clear();
        plan.keepBothDirection = SyncPlan::Direction::None;
        why += (why.empty() ? "" : "; ") + whyBoth;
    }
    plan.lastCheck = why;
}

namespace
{

// `cues` holds `loop` on its own pad, at its place.
bool holdsOnPad(const std::vector<CuePoint> &cues, const CuePoint &loop, double withinMs)
{
    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &c) {
        return onPad(c) && c.isLoop && c.hotCueNumber == loop.hotCueNumber && atPlace(c, loop, withinMs);
    });
}

}  // namespace

namespace
{

// The loops of `track` that are one loop on two pads or more (see
// sameLoopOnPads), each group's loops one a pad, lowest pad first.
std::vector<std::vector<CuePoint>> sameLoopGroups(const Track &track, const Track &other, double withinMs)
{
    std::vector<CuePoint> loops;
    for (const CuePoint &cue : counted(track.cues)) {
        if (onPad(cue) && cue.isLoop) {
            loops.push_back(cue);
        }
    }
    std::sort(loops.begin(), loops.end(), [](const CuePoint &a, const CuePoint &b) { return a.hotCueNumber < b.hotCueNumber; });
    std::vector<CuePoint> bridges;
    for (const CuePoint &cue : counted(other.cues)) {
        if (cue.isLoop) {
            bridges.push_back(cue);
        }
    }
    // Two loops are one where they are at one place, or both at the place
    // of one loop of the other side's: either could be that loop.
    const auto one = [&](const CuePoint &a, const CuePoint &b) {
        return atPlace(a, b, withinMs) || std::any_of(bridges.begin(), bridges.end(), [&](const CuePoint &c) {
                   return atPlace(a, c, withinMs) && atPlace(b, c, withinMs);
               });
    };
    std::vector<int> group(loops.size());
    for (std::size_t i = 0; i < loops.size(); ++i) {
        group[i] = static_cast<int>(i);
    }
    for (std::size_t i = 0; i < loops.size(); ++i) {
        for (std::size_t j = i + 1; j < loops.size(); ++j) {
            if (loops[i].hotCueNumber != loops[j].hotCueNumber && one(loops[i], loops[j])) {
                const int from = group[j];
                for (int &g : group) {
                    if (g == from) {
                        g = group[i];
                    }
                }
            }
        }
    }
    std::vector<std::vector<CuePoint>> out;
    for (std::size_t i = 0; i < loops.size(); ++i) {
        if (group[i] != static_cast<int>(i)) {
            continue;
        }
        std::vector<CuePoint> members;
        for (std::size_t j = 0; j < loops.size(); ++j) {
            const bool padListed = std::any_of(members.begin(), members.end(), [&](const CuePoint &c) {
                return c.hotCueNumber == loops[j].hotCueNumber;
            });
            if (group[j] == static_cast<int>(i) && !padListed) {
                members.push_back(loops[j]);
            }
        }
        // Held by `other` pad for pad, the same loop on the same pads, it
        // is one way to read and nothing to place: it is left to plan.
        const bool padForPad = std::all_of(members.begin(), members.end(), [&](const CuePoint &mine) {
            return holdsOnPad(counted(other.cues), mine, withinMs);
        });
        if (members.size() > 1 && !padForPad) {
            out.push_back(std::move(members));
        }
    }
    return out;
}

}  // namespace

std::vector<std::vector<int>> sameLoopOnPads(const Track &track, const Track &other, double withinMs)
{
    std::vector<std::vector<int>> out;
    for (const std::vector<CuePoint> &loops : sameLoopGroups(track, other, withinMs)) {
        std::vector<int> pads;
        for (const CuePoint &loop : loops) {
            pads.push_back(loop.hotCueNumber);
        }
        out.push_back(std::move(pads));
    }
    return out;
}

std::string sameLoopHoldOut(const Track &engine, const Track &other, double withinMs)
{
    const auto list = [](const std::vector<std::string> &items) {
        std::string text;
        for (std::size_t i = 0; i < items.size(); ++i) {
            text += (i == 0 ? "" : i + 1 == items.size() ? " and " : ", ") + items[i];
        }
        return text;
    };
    // Round 6 (review 5, M2): "the same loop" only where every two of the
    // group are within the 60 ms of the last check's rule 3. Loops of half
    // and a quarter beat from one start are two loops, too close together
    // for Seabass to tell apart: named with their places, and no advice
    // to delete either.
    const double sameMs = std::min(withinMs, CueFallbackToleranceMs);
    const auto say = [&](const Track &side, const std::vector<std::vector<CuePoint>> &groups, const std::string &where) {
        std::vector<std::vector<CuePoint>> same;
        std::vector<std::vector<CuePoint>> close;
        for (const std::vector<CuePoint> &loops : groups) {
            const bool allSame = std::all_of(loops.begin(), loops.end(), [&](const CuePoint &a) {
                return std::all_of(loops.begin(), loops.end(), [&](const CuePoint &b) { return atPlace(a, b, sameMs); });
            });
            (allSame ? same : close).push_back(loops);
        }
        const std::string name = catalogDisplayName(side.format);
        std::string text;
        if (!close.empty()) {
            text = name + "'s loops on pads ";
            for (std::size_t i = 0; i < close.size(); ++i) {
                std::vector<std::string> pads;
                for (const CuePoint &loop : close[i]) {
                    pads.push_back(std::to_string(loop.hotCueNumber) + " (" + place(loop.positionMs) + " to "
                                   + place(loop.loopEndMs) + ")");
                }
                text += (i == 0 ? "" : ", and on pads ") + list(pads);
            }
            text += " are too close together for Seabass to tell apart, so it leaves the cues of this track alone";
        }
        if (same.empty()) {
            return text;
        }
        text += close.empty() ? name + " has the same loop on pads " : ". " + name + " also has the same loop on pads ";
        for (std::size_t i = 0; i < same.size(); ++i) {
            std::vector<std::string> pads;
            for (const CuePoint &loop : same[i]) {
                pads.push_back(std::to_string(loop.hotCueNumber));
            }
            text += (i == 0 ? "" : ", and another on pads ") + list(pads);
        }
        if (!close.empty()) {
            return text;  // deleting one would not let the track be synced
        }
        const bool one = same.size() == 1 && same.front().size() == 2;
        return text + (one ? ". Delete one of them" : ". Keep one pad of each loop and delete the others") + where;
    };
    if (const auto groups = sameLoopGroups(engine, other, withinMs); !groups.empty()) {
        return say(engine, groups, " in Browse Library, then Sync again");
    }
    const bool engineHasLoop = std::any_of(engine.cues.begin(), engine.cues.end(), [](const CuePoint &c) {
        return onPad(c) && c.isLoop && !isJunkCue(c);
    });
    if (const auto groups = sameLoopGroups(other, engine, withinMs); !groups.empty() && engineHasLoop) {
        return say(other, groups, " in " + catalogDisplayName(other.format) + ", export the track again, then Sync again");
    }
    return {};
}

}  // namespace seabass::domain
