// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #516 slice 2: a table of small shapes of hot cues, hot loops, memory
// cues and memory loops on two or three pads, rekordbox against Engine DJ,
// Engine as A and as B; also hot cues in the first second, cues a few ms
// apart, two memory cues, and every other pad full. Every way out of every
// plan (the one write, or each answer offered: either side, Keep both) is
// applied the way a save would, and the track planned again. Each write
// is held to the rules of the last check (#516 round 4), with this file's
// own code, not the product's:
// 1. no pad pair (a hot cue and a loop on one pad) new on rekordbox (on
//    Engine DJ, whose import does that, only counted);
// 2. no two loops, and no two hot cues, on one Engine slot;
// 3. nothing twice at one place that was there once;
// 4. every cue and loop of the target stays, or the texts name it, with
//    its place or its own pad number;
// 5. every hot cue and loop of the source arrives, or is said to stay out;
// 6. no loop of Engine's own renumbered.
// Then the next Sync asks nothing, and is quiet after at most two writes
// that ask nothing either (a plan writes one way, so what each side alone
// has goes over in turn), each checked as the first. Every shape that is
// not held out is quiet after at most three answers on every path, the
// writes that ask nothing counted apart (round 5). Tracks held out are
// counted by kind: the same loop on two pads (held out before planning,
// on purpose), or by the last check; tracks the last check holds out, and
// answers it takes away, are named; the aim is none. TABLE_LONG=1 prints
// the states asked again that need more than six answers.
// A failing shape prints on one line, so it can be read back as a case;
// TABLE_ALL=1 prints every one, else the first 60. TABLE_DUMP=<file>
// writes the states asked again without a pad pair. About 60,000 shapes in
// some 30 s of a debug build.

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"
#include "domain/sync_planning.hpp"

using namespace seabass::domain;

namespace
{

constexpr double HotOwn = 10000.0;   // pad p's hot cue at p * HotOwn
constexpr double HotOther = 4000.0;  // rekordbox's other place for it: p * HotOwn + HotOther
constexpr double LoopA = 120000.0;
constexpr double LoopB = 150000.0;
constexpr double LoopLength = 2000.0;
constexpr double MemoryCue = 180000.0;
constexpr double MemoryCue2 = 190000.0;
constexpr double EarlyMs = 400.0;  // a hot cue in the first second (Ignore cues at 0:00 is on)
constexpr double NearMs = 3.0;     // a cue a few ms from another
constexpr double EngineCuePoint = 200000.0;

CuePoint hot(int pad, double ms)
{
    CuePoint c;
    c.kind = CuePoint::Kind::Hot;
    c.hotCueNumber = pad;
    c.positionMs = ms;
    return c;
}

CuePoint loop(int pad, double ms)
{
    CuePoint c = hot(pad, ms);
    c.isLoop = true;
    c.loopEndMs = ms + LoopLength;
    return c;
}

CuePoint memory(double ms, bool isLoop)
{
    CuePoint c;
    c.kind = CuePoint::Kind::Memory;
    c.positionMs = ms;
    c.isLoop = isLoop;
    c.loopEndMs = isLoop ? ms + LoopLength : 0.0;
    return c;
}

// One pad of a side.
enum class Pad {
    Empty,
    Hot,        // the pad's own place
    HotMoved,   // rekordbox only: another place than Engine's
    HotMemory,  // Engine only: a hot cue at rekordbox's memory cue (its translation)
    LoopA,
    LoopB,
    HotLoopA,  // Engine only: a hot cue and a loop on one pad
    HotLoopB,
    HotEarly,       // a hot cue in the first second
    HotNear,        // rekordbox only: a few ms from Engine's
    HotEarlyLoopA,  // Engine only: a hot cue in the first second and a loop on one pad
};

const char *nameOf(Pad pad)
{
    switch (pad) {
    case Pad::Empty:
        return ".";
    case Pad::Hot:
        return "H";
    case Pad::HotMoved:
        return "H'";
    case Pad::HotMemory:
        return "Hm";
    case Pad::LoopA:
        return "La";
    case Pad::LoopB:
        return "Lb";
    case Pad::HotLoopA:
        return "HLa";
    case Pad::HotLoopB:
        return "HLb";
    case Pad::HotEarly:
        return "H0";
    case Pad::HotNear:
        return "H~";
    case Pad::HotEarlyLoopA:
        return "H0La";
    }
    return "?";
}

// rekordbox's memory list.
enum class Memory { None, Cue, LoopA, LoopB, TwoCues, CueNear, CueAndLoopA };

const char *nameOf(Memory memory)
{
    switch (memory) {
    case Memory::None:
        return "-";
    case Memory::Cue:
        return "mc";
    case Memory::LoopA:
        return "mLa";
    case Memory::LoopB:
        return "mLb";
    case Memory::TwoCues:
        return "mc mc2";
    case Memory::CueNear:
        return "mc mc~";
    case Memory::CueAndLoopA:
        return "mc mLa";
    }
    return "?";
}

struct Shape
{
    std::vector<Pad> rekordbox;
    Memory rekordboxMemory = Memory::None;
    std::vector<Pad> engine;
    bool engineCuePoint = false;
    bool fullPads = false;  // pads after these hold a hot cue each, on both sides, up to 8
};

std::string nameOf(const Shape &shape)
{
    std::string out = "rekordbox [";
    for (std::size_t i = 0; i < shape.rekordbox.size(); ++i) {
        out += std::string(i ? " " : "") + nameOf(shape.rekordbox[i]);
    }
    out += std::string("] memory ") + nameOf(shape.rekordboxMemory) + ", Engine [";
    for (std::size_t i = 0; i < shape.engine.size(); ++i) {
        out += std::string(i ? " " : "") + nameOf(shape.engine[i]);
    }
    return out + "]" + (shape.engineCuePoint ? " cue point" : "") + (shape.fullPads ? " full pads" : "");
}

void addPad(std::vector<CuePoint> &cues, int pad, Pad what)
{
    const double own = pad * HotOwn;
    switch (what) {
    case Pad::Empty:
        break;
    case Pad::Hot:
        cues.push_back(hot(pad, own));
        break;
    case Pad::HotMoved:
        cues.push_back(hot(pad, own + HotOther));
        break;
    case Pad::HotMemory:
        cues.push_back(hot(pad, MemoryCue));
        break;
    case Pad::LoopA:
        cues.push_back(loop(pad, LoopA));
        break;
    case Pad::LoopB:
        cues.push_back(loop(pad, LoopB));
        break;
    case Pad::HotLoopA:
        cues.push_back(hot(pad, own));
        cues.push_back(loop(pad, LoopA));
        break;
    case Pad::HotLoopB:
        cues.push_back(hot(pad, own));
        cues.push_back(loop(pad, LoopB));
        break;
    case Pad::HotEarly:
        cues.push_back(hot(pad, EarlyMs));
        break;
    case Pad::HotNear:
        cues.push_back(hot(pad, own + NearMs));
        break;
    case Pad::HotEarlyLoopA:
        cues.push_back(hot(pad, EarlyMs));
        cues.push_back(loop(pad, LoopA));
        break;
    }
}

void addFullPads(std::vector<CuePoint> &cues, const Shape &shape)
{
    if (shape.fullPads) {
        for (int pad = static_cast<int>(shape.engine.size()) + 1; pad <= 8; ++pad) {
            cues.push_back(hot(pad, pad * HotOwn));
        }
    }
}

Track sideOf(const std::string &format, std::vector<CuePoint> cues)
{
    Track t;
    t.sourceId = format == "engine" ? "e1" : "r1";
    t.filename = "Nachtfahrt.mp3";
    t.title = "Nachtfahrt";
    t.artist = "Seabass Test";
    t.durationSeconds = 300.0;
    t.format = format;
    t.bpm = 128.0;
    t.cues = std::move(cues);
    return t;
}

Track rekordboxOf(const Shape &shape)
{
    std::vector<CuePoint> cues;
    for (std::size_t i = 0; i < shape.rekordbox.size(); ++i) {
        addPad(cues, static_cast<int>(i) + 1, shape.rekordbox[i]);
    }
    addFullPads(cues, shape);
    switch (shape.rekordboxMemory) {
    case Memory::None:
        break;
    case Memory::Cue:
        cues.push_back(memory(MemoryCue, false));
        break;
    case Memory::LoopA:
        cues.push_back(memory(LoopA, true));
        break;
    case Memory::LoopB:
        cues.push_back(memory(LoopB, true));
        break;
    case Memory::TwoCues:
        cues.push_back(memory(MemoryCue, false));
        cues.push_back(memory(MemoryCue2, false));
        break;
    case Memory::CueNear:
        cues.push_back(memory(MemoryCue, false));
        cues.push_back(memory(MemoryCue + NearMs, false));
        break;
    case Memory::CueAndLoopA:
        cues.push_back(memory(MemoryCue, false));
        cues.push_back(memory(LoopA, true));
        break;
    }
    return sideOf("rekordbox", cues);
}

Track engineOf(const Shape &shape)
{
    std::vector<CuePoint> cues;
    for (std::size_t i = 0; i < shape.engine.size(); ++i) {
        addPad(cues, static_cast<int>(i) + 1, shape.engine[i]);
    }
    addFullPads(cues, shape);
    if (shape.engineCuePoint) {
        cues.push_back(memory(EngineCuePoint, false));
    }
    return sideOf("engine", cues);
}

// What a save leaves: rekordbox and OneLibrary write the list as it is;
// Engine DJ holds one cue and one loop per pad and one cue point, the
// earliest memory cue (its writer drops the others).
std::vector<CuePoint> saved(const std::vector<CuePoint> &written, bool engine, std::string &problem)
{
    if (!engine) {
        return written;
    }
    std::vector<CuePoint> out;
    const CuePoint *cuePoint = nullptr;
    std::set<std::pair<int, bool>> slots;
    for (const CuePoint &cue : written) {
        if (cue.kind == CuePoint::Kind::Memory) {
            if (!cuePoint || cue.positionMs < cuePoint->positionMs) {
                cuePoint = &cue;
            }
            continue;
        }
        if (!slots.insert({cue.hotCueNumber, cue.isLoop}).second) {
            problem = "two " + std::string(cue.isLoop ? "loops" : "hot cues") + " on Engine's pad "
                + std::to_string(cue.hotCueNumber);
        }
        out.push_back(cue);
    }
    if (cuePoint) {
        out.push_back(*cuePoint);
    }
    return out;
}

bool cueOnPad(const std::vector<CuePoint> &cues, int pad, bool isLoop)
{
    for (const CuePoint &c : cues) {
        if (c.kind == CuePoint::Kind::Hot && c.hotCueNumber == pad && c.isLoop == isLoop) {
            return true;
        }
    }
    return false;
}

std::set<int> pairsOf(const std::vector<CuePoint> &cues)
{
    std::set<int> pads;
    for (int pad = 1; pad <= 8; ++pad) {
        if (cueOnPad(cues, pad, false) && cueOnPad(cues, pad, true)) {
            pads.insert(pad);
        }
    }
    return pads;
}

// The pair's cue tolerance: half a beat at 128 BPM. A's rules compare
// with it (domain::applyLastCheck); so does this table, with its own code.
const double PlaceMs = cueToleranceFor(128.0, 128.0).ms;

bool atPlace(const CuePoint &a, const CuePoint &b)
{
    return a.isLoop == b.isLoop && std::abs(a.positionMs - b.positionMs) < PlaceMs
        && (!a.isLoop || std::abs(a.loopEndMs - b.loopEndMs) < PlaceMs);
}

bool isPad(const CuePoint &c)
{
    return c.kind == CuePoint::Kind::Hot;
}

// The same cue after a write: by its place, on any pad, hot or memory (a
// moved loop and a translation are the same cue). Doubles, moves and
// renumbering are rules of their own below.
bool keeps(const std::vector<CuePoint> &after, const CuePoint &cue)
{
    return std::any_of(after.begin(), after.end(), [&](const CuePoint &c) { return atPlace(c, cue); });
}

// Without the cues the preference ignores (the first second): no rule is
// about them, a write leaves them where they are.
std::vector<CuePoint> real(const std::vector<CuePoint> &cues)
{
    std::vector<CuePoint> out;
    for (const CuePoint &c : cues) {
        if (!isJunkCue(c)) {
            out.push_back(c);
        }
    }
    return out;
}

bool padDiffers(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b, int pad)
{
    std::vector<CuePoint> onA;
    std::vector<CuePoint> onB;
    for (const CuePoint &c : a) {
        if (isPad(c) && c.hotCueNumber == pad) {
            onA.push_back(c);
        }
    }
    for (const CuePoint &c : b) {
        if (isPad(c) && c.hotCueNumber == pad) {
            onB.push_back(c);
        }
    }
    return onA.size() != onB.size()
        || std::any_of(onA.begin(), onA.end(), [&](const CuePoint &c) { return !keeps(onB, c); });
}

// Whether the plan's texts name a cue of `side` (labelled `label`): its
// place, or its pad number said of that side: "rekordbox's pad 3",
// "Engine DJ pads 2 and 3", "pad 3 in rekordbox", "pads 3 and 4 off
// rekordbox", or "Pad 3: rekordbox ..., Engine DJ ...", which shows both
// sides' pad. A question's "and 2 more pads differ" names the pads that do
// differ: its panel shows both sides' pads.
bool names(const SyncPlan &plan, const CuePoint &cue, const std::string &label, const Track &side, const Track &other)
{
    const std::string text =
        plan.reasonText + " " + plan.padNote + " " + describeCuesLeftOut(plan.cuesLeftOut, plan.reasonText);
    if (text.find(formatCuePosition(cue.positionMs)) != std::string::npos
        || (cue.isLoop && text.find(formatCuePosition(cue.loopEndMs)) != std::string::npos)) {
        return true;
    }
    if (!isPad(cue)) {
        return false;
    }
    if (plan.needsChoice && text.find(" more pad") != std::string::npos && padDiffers(side.cues, other.cues, cue.hotCueNumber)) {
        return true;
    }
    static const std::regex mention(
        R"((?:(rekordbox|Engine DJ)(?:'s)? )?[Pp]ads? ([0-9]+(?:, [0-9]+)*(?: and [0-9]+)?)(:| in (rekordbox|Engine DJ)| off (rekordbox|Engine DJ))?)");
    static const std::regex number("[0-9]+");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), mention); it != std::sregex_iterator(); ++it) {
        const std::smatch &m = *it;
        const bool ofSide = m[1] == label || m[4] == label || m[5] == label || m[3] == ":";
        if (!ofSide) {
            continue;
        }
        const std::string list = m[2];
        for (auto n = std::sregex_iterator(list.begin(), list.end(), number); n != std::sregex_iterator(); ++n) {
            if (std::stoi(n->str()) == cue.hotCueNumber) {
                return true;
            }
        }
    }
    return false;
}

std::string describe(const std::vector<CuePoint> &cues)
{
    std::string out;
    for (const CuePoint &c : cues) {
        out += out.empty() ? "" : " ";
        if (c.kind == CuePoint::Kind::Memory) {
            out += std::string(c.isLoop ? "mL@" : "m@") + std::to_string(static_cast<long>(c.positionMs));
        } else {
            out += std::string(c.isLoop ? "L" : "H") + std::to_string(c.hotCueNumber) + "@"
                + std::to_string(static_cast<long>(c.positionMs));
        }
    }
    return "{" + out + "}";
}

std::string said(const SyncPlan &plan)
{
    return "reason " + std::to_string(static_cast<int>(plan.reason)) + ", choice " + std::to_string(plan.needsChoice)
        + ", direction " + std::to_string(static_cast<int>(plan.direction)) + ": \"" + plan.reasonText + "\" note \""
        + plan.padNote + "\"";
}

SyncPlan planOf(const Track &x, const Track &e, bool engineIsA)
{
    const auto now = std::chrono::system_clock::now();
    return engineIsA ? SyncPlanner::plan(SyncMatch{e, x}, now, now) : SyncPlanner::plan(SyncMatch{x, e}, now, now);
}

bool quiet(const SyncPlan &plan)
{
    return !plan.needsChoice && plan.direction == SyncPlan::Direction::None;
}

int failures = 0;
int printed = 0;
std::map<std::string, int> failuresByKind;
std::map<std::string, long> counts;

void fail(const std::string &kind, const std::string &line)
{
    ++failures;
    ++failuresByKind[kind];
    static const bool all = std::getenv("TABLE_ALL") != nullptr;
    if (all || printed < 60) {
        ++printed;
        std::cerr << "FAILED " << kind << ": " << line << "\n";
    }
}

// A's six rules, this table's own code, for `after` (as saved) written
// onto `target` from `source`. Each broken rule fails with `where`.
void checkRules(const std::string &where, const SyncPlan &plan, const Track &source, const Track &target,
                const std::vector<CuePoint> &written, const std::vector<CuePoint> &after, bool onEngine)
{
    const std::string targetLabel = onEngine ? "Engine DJ" : "rekordbox";
    const std::string sourceLabel = onEngine ? "rekordbox" : "Engine DJ";
    const std::string tail = describe(target.cues) + " -> " + describe(after) + "; " + said(plan);
    const std::vector<CuePoint> from = real(source.cues);
    const std::vector<CuePoint> had = real(target.cues);
    const std::vector<CuePoint> now = real(written);
    // 1. No pad pair the side did not have.
    const std::set<int> before = pairsOf(target.cues);
    // Engine shows a hot cue and a loop on one pad both, and a memory loop
    // goes beside a hot cue in the first second there by design (Engine
    // DJ's import): counted, not a failure.
    for (const int pad : pairsOf(after)) {
        if (!before.count(pad)) {
            if (onEngine) {
                ++counts["a new pad pair on Engine (allowed)"];
            } else {
                fail("1-new-pair-other", where + ": pad " + std::to_string(pad) + " pair, " + tail);
            }
        }
    }
    // 2. is saved()'s: one cue and one loop an Engine pad.
    // 3. Nothing twice at one place that either side held once.
    for (const CuePoint &c : now) {
        if (onEngine && !isPad(c)) {
            continue;
        }
        const auto count = [&](const std::vector<CuePoint> &list, bool padsOnly, bool kindToo) {
            return std::count_if(list.begin(), list.end(), [&](const CuePoint &o) {
                return (!padsOnly || isPad(o)) && (!kindToo || o.kind == c.kind) && atPlace(o, c);
            });
        };
        const long times = count(now, onEngine, !onEngine);
        const long allowed = std::max({1L, static_cast<long>(count(had, onEngine, !onEngine)),
                                       static_cast<long>(onEngine ? count(from, false, false) : count(from, true, false))});
        if (times > allowed) {
            fail("3-twice", where + ": " + describe({c}) + " " + std::to_string(times) + " times, " + tail);
            break;
        }
    }
    // 4. Nothing of the target's lost unsaid.
    for (const CuePoint &cue : had) {
        if (!keeps(now, cue) && !names(plan, cue, targetLabel, target, source)) {
            fail(onEngine ? "4-lost-engine" : "4-lost-other", where + ": " + describe({cue}) + " gone unnamed, " + tail);
        }
    }
    // 5. Every pad and loop of the source arrives, or is said to stay out.
    std::vector<CuePoint> out = plan.cuesLeftOut;
    out.insert(out.end(), plan.engineLoopsLeftOut.begin(), plan.engineLoopsLeftOut.end());
    for (const CuePoint &cue : from) {
        if ((isPad(cue) || cue.isLoop) && !keeps(now, cue) && !keeps(out, cue)
            && !names(plan, cue, sourceLabel, source, target)) {
            fail(onEngine ? "5-missing-engine" : "5-missing-other",
                 where + ": " + describe({cue}) + " of the source does not arrive, unsaid, " + tail);
        }
    }
    // 6. Engine's own never renumbered: a pad that is no memory cue of
    // rekordbox's, at its place on another pad and not on its own. A loop
    // beside Engine's hot cue never; anything else only where rekordbox
    // holds it on that pad.
    if (onEngine) {
        for (const CuePoint &own : had) {
            if (!isPad(own)) {
                continue;
            }
            const bool translation = std::any_of(from.begin(), from.end(), [&](const CuePoint &c) {
                return c.kind == CuePoint::Kind::Memory && atPlace(c, own);
            });
            const bool stays = std::any_of(now.begin(), now.end(), [&](const CuePoint &c) {
                return isPad(c) && c.hotCueNumber == own.hotCueNumber && atPlace(c, own);
            });
            if (translation || stays) {
                continue;
            }
            const bool beside = own.isLoop && cueOnPad(target.cues, own.hotCueNumber, false);
            for (const CuePoint &c : now) {
                const bool rekordboxHasIt = std::any_of(from.begin(), from.end(), [&](const CuePoint &s) {
                    return isPad(s) && s.hotCueNumber == c.hotCueNumber && atPlace(s, c);
                });
                const bool ownCopy = std::any_of(had.begin(), had.end(), [&](const CuePoint &o) {
                    return isPad(o) && o.hotCueNumber == c.hotCueNumber && atPlace(o, c);
                });
                if (isPad(c) && c.hotCueNumber != own.hotCueNumber && atPlace(c, own) && !ownCopy
                    && (beside || !rekordboxHasIt)) {
                    fail("6-renumbered", where + ": Engine's " + describe({own}) + " becomes pad "
                                             + std::to_string(c.hotCueNumber) + ", " + tail);
                }
            }
        }
    }
}

// Every way out of a plan, applied, until it is quiet; false when some
// path is not within `depth` plans.
bool endsByAnswering(const Track &x, const Track &e, bool engineIsA, int depth)
{
    const SyncPlan plan = planOf(x, e, engineIsA);
    if (quiet(plan) || plan.reason == SyncPlan::Reason::LoopsHeldOut) {
        return true;
    }
    if (depth == 0) {
        return false;
    }
    const SyncPlan::Direction toE = engineIsA ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;
    std::vector<std::pair<bool, std::vector<CuePoint>>> ways;
    if (!plan.needsChoice) {
        ways.push_back({plan.direction == toE, plan.cuesToApply});
    } else {
        if (engineIsA ? plan.offersA : plan.offersB) {
            ways.push_back({false, engineIsA ? plan.cuesIfAWins : plan.cuesIfBWins});
        }
        if (engineIsA ? plan.offersB : plan.offersA) {
            ways.push_back({true, engineIsA ? plan.cuesIfBWins : plan.cuesIfAWins});
        }
        if (!plan.cuesIfKeepBoth.empty()) {
            ways.push_back({plan.keepBothDirection == toE, plan.cuesIfKeepBoth});
        }
    }
    for (const auto &[ontoEngine, write] : ways) {
        std::string ignored;
        Track x2 = x;
        Track e2 = e;
        (ontoEngine ? e2 : x2).cues = saved(write, ontoEngine, ignored);
        if (!endsByAnswering(x2, e2, engineIsA, depth - 1)) {
            return false;
        }
    }
    return true;
}

// The most answers, and apart from them the most writes that ask
// nothing, any path from a plan takes until Sync is quiet (or holds the
// track out). {-1, -1} when some path goes past `maxAnswers` answers or
// `maxWrites` writes.
std::pair<int, int> longestWayToQuiet(const Track &x, const Track &e, bool engineIsA, int maxAnswers, int maxWrites)
{
    const SyncPlan plan = planOf(x, e, engineIsA);
    if (quiet(plan) || plan.reason == SyncPlan::Reason::LoopsHeldOut) {
        return {0, 0};
    }
    const SyncPlan::Direction toE = engineIsA ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;
    std::vector<std::pair<bool, std::vector<CuePoint>>> ways;
    if (!plan.needsChoice) {
        if (maxWrites == 0) {
            return {-1, -1};
        }
        ways.push_back({plan.direction == toE, plan.cuesToApply});
    } else {
        if (maxAnswers == 0) {
            return {-1, -1};
        }
        if (engineIsA ? plan.offersA : plan.offersB) {
            ways.push_back({false, engineIsA ? plan.cuesIfAWins : plan.cuesIfBWins});
        }
        if (engineIsA ? plan.offersB : plan.offersA) {
            ways.push_back({true, engineIsA ? plan.cuesIfBWins : plan.cuesIfAWins});
        }
        if (!plan.cuesIfKeepBoth.empty()) {
            ways.push_back({plan.keepBothDirection == toE, plan.cuesIfKeepBoth});
        }
    }
    const int answer = plan.needsChoice ? 1 : 0;
    std::pair<int, int> longest{answer, 1 - answer};
    for (const auto &[ontoEngine, write] : ways) {
        std::string ignored;
        Track x2 = x;
        Track e2 = e;
        (ontoEngine ? e2 : x2).cues = saved(write, ontoEngine, ignored);
        const auto [answers, writes] =
            longestWayToQuiet(x2, e2, engineIsA, maxAnswers - answer, maxWrites - (1 - answer));
        if (answers < 0) {
            return {-1, -1};
        }
        longest.first = std::max(longest.first, answers + answer);
        longest.second = std::max(longest.second, writes + 1 - answer);
    }
    return longest;
}

std::ofstream *dump = nullptr;

void dumpCues(const std::vector<CuePoint> &cues)
{
    *dump << cues.size();
    for (const CuePoint &c : cues) {
        *dump << " " << static_cast<int>(c.kind) << " " << c.hotCueNumber << " " << c.isLoop << " " << c.positionMs << " "
              << c.loopEndMs;
    }
    *dump << "\n";
}

// One way out: `written` goes onto Engine (onEngine) or the other side.
void tryAnswer(const Shape &shape, bool engineIsA, const std::string &answer, const SyncPlan &plan,
               const std::vector<CuePoint> &written, bool onEngine, bool mayAskAgain)
{
    const Track x = rekordboxOf(shape);
    const Track e = engineOf(shape);
    const std::string where = nameOf(shape) + (engineIsA ? " [Engine as A]" : " [Engine as B]") + ", " + answer;
    std::string problem;
    const Track &target = onEngine ? e : x;
    const Track &source = onEngine ? x : e;
    const std::vector<CuePoint> after = saved(written, onEngine, problem);
    if (!problem.empty()) {
        fail("2-engine-slot", where + ": " + problem + " in " + describe(written));
    }
    checkRules(where, plan, source, target, written, after, onEngine);
    Track x2 = x;
    Track e2 = e;
    (onEngine ? e2 : x2).cues = after;
    SyncPlan next = planOf(x2, e2, engineIsA);
    // A plan writes one way: what the other side alone has goes over at
    // the next Sync, unasked (#267's rule, older than #516). Such writes
    // follow, each checked as the first, up to two; then it is quiet.
    const SyncPlan::Direction toE = engineIsA ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;
    for (int step = 0; step < 2 && !next.needsChoice && next.direction != SyncPlan::Direction::None; ++step) {
        const bool ontoEngine = next.direction == toE;
        Track &t = ontoEngine ? e2 : x2;
        const Track &s = ontoEngine ? x2 : e2;
        std::string again;
        const std::vector<CuePoint> then = saved(next.cuesToApply, ontoEngine, again);
        if (!again.empty()) {
            fail("2-engine-slot", where + ", then a write: " + again + " in " + describe(next.cuesToApply));
        }
        checkRules(where + ", then a write", next, s, t, next.cuesToApply, then, ontoEngine);
        t.cues = then;
        next = planOf(x2, e2, engineIsA);
    }
    if (next.reason == SyncPlan::Reason::LoopsHeldOut) {
        fail("held-out-after", where + ": then " + describe(x2.cues) + " / Engine " + describe(e2.cues) + ": "
                                   + next.lastCheck);
        return;
    }
    // Asked again about a memory cue's translation: older than #516 where
    // no Engine pad holds a hot cue and a loop, before or after (S5 of the
    // review: counted in two groups, each followed until it ends).
    const bool translationAgain = next.needsChoice && next.reason == SyncPlan::Reason::EngineMemoryOrHotCue;
    if ((mayAskAgain && next.needsChoice) || (translationAgain && !engineHoldsLoopBesideHotCue(e2))) {
        const bool noPair = !engineHoldsLoopBesideHotCue(e) && !engineHoldsLoopBesideHotCue(e2);
        const std::string group = noPair ? "no pair before or after" : "a pair before";
        ++counts["asked again, " + group];
        if (!endsByAnswering(x2, e2, engineIsA, 6)) {
            ++counts["asked again, " + group + ", not ending within 6 answers"];
            if (std::getenv("TABLE_LONG")) {
                std::cout << "LONG " << group << ": " << where << ": then " << describe(x2.cues) << " / Engine "
                          << describe(e2.cues) << " plans " << said(next) << "\n";
            }
        }
        if (noPair && dump) {
            *dump << engineIsA << " " << where << "\n";
            dumpCues(x2.cues);
            dumpCues(e2.cues);
        }
        return;
    }
    // Known, round 4: a write onto Engine that fills the last free pad, the
    // pad the other side's loop would have moved to beside Engine's hot
    // cue; the next Sync asks about that pad once (no room) and ends.
    if (answer == "the write" && shape.fullPads && next.needsChoice
        && next.reason == SyncPlan::Reason::LoopOnOtherPad) {
        ++counts["asked once after a write filled the last free pad (known)"];
        if (!endsByAnswering(x2, e2, engineIsA, 2)) {
            fail("asks-again", where + ": the no-room question does not end: " + said(next));
        }
        return;
    }
    if (!quiet(next)) {
        fail(next.needsChoice ? "asks-again" : "writes-again",
             where + ": then " + describe(x2.cues) + " / Engine " + describe(e2.cues) + " plans " + said(next));
    }
}

// Engine DJ holds two hot cues at one place on two pads, and rekordbox a
// memory cue there. Which of the two pads is that memory cue's translation
// (cuesFromEngine) nothing says, so Sync asks "a translated memory cue or a
// new hot cue?", and after Engine's answer it may ask again about the other
// pad. Older than #516 and none of its rules (no loop beside a hot cue
// decides it): such a shape may ask again; every other check holds for it
// too. Two loops at one place are held out before planning (round 5).
bool twoEngineCuesAtAMemoryCue(const Shape &shape)
{
    const Track x = rekordboxOf(shape);
    const Track e = engineOf(shape);
    for (const CuePoint &a : e.cues) {
        for (const CuePoint &b : e.cues) {
            if (&a == &b || a.kind != CuePoint::Kind::Hot || b.kind != CuePoint::Kind::Hot || a.isLoop || b.isLoop
                || a.hotCueNumber == b.hotCueNumber || std::abs(a.positionMs - b.positionMs) >= 1.0) {
                continue;
            }
            for (const CuePoint &own : x.cues) {
                if (own.kind == CuePoint::Kind::Memory && own.isLoop == a.isLoop
                    && std::abs(own.positionMs - a.positionMs) < 1.0) {
                    return true;
                }
            }
        }
    }
    return false;
}

std::map<std::string, std::string> heldOutShapes;

void tryShape(const Shape &shape, bool engineIsA)
{
    const Track x = rekordboxOf(shape);
    const Track e = engineOf(shape);
    const SyncPlan plan = planOf(x, e, engineIsA);
    const SyncPlan::Direction toE = engineIsA ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;
    if (quiet(plan)) {
        return;
    }
    const std::string where = nameOf(shape) + (engineIsA ? " [Engine as A]" : " [Engine as B]");
    // A, the last check, held the track out: counted and named, nothing to
    // apply. The aim is none.
    if (plan.reason == SyncPlan::Reason::LoopsHeldOut) {
        // Round 5: held out by kind. A loop on two pads is held out before
        // planning, on purpose (rare, and said); the last check's own
        // hold-outs are named, the aim is none.
        if (plan.lastCheck == "the same loop on two pads") {
            // Round 6: loops within 60 ms are the same loop, farther
            // apart they are too close together to tell apart.
            const bool tooClose = plan.reasonText.find(" too close together ") != std::string::npos;
            ++counts[std::string(tooClose ? "held out: loops too close to tell apart" : "held out: the same loop")
                     + (plan.reasonText.rfind("Engine DJ", 0) == 0 ? " on two Engine DJ pads" : " on two rekordbox pads")];
        } else {
            ++counts["held out by the last check, rule " + plan.lastCheck.substr(0, 1)];
            heldOutShapes[where] = plan.lastCheck;
        }
        return;
    }
    // Round 5: every shape not held out ends within three answers; the
    // writes that ask nothing are counted apart (at most six followed).
    const auto [answers, writes] = longestWayToQuiet(x, e, engineIsA, 3, 6);
    if (answers < 0) {
        fail("does-not-end", where + ": not quiet within 3 answers and 6 writes: " + said(plan));
    } else {
        ++counts["ends after at most " + std::to_string(answers) + " answers and " + std::to_string(writes)
                 + " writes that ask nothing"];
    }
    const bool mayAskAgain = twoEngineCuesAtAMemoryCue(shape);
    if (!plan.needsChoice) {
        tryAnswer(shape, engineIsA, "the write", plan, plan.cuesToApply, plan.direction == toE, mayAskAgain);
        return;
    }
    const bool offersE = engineIsA ? plan.offersA : plan.offersB;
    const bool offersX = engineIsA ? plan.offersB : plan.offersA;
    if (!offersE || !offersX) {
        ++counts["an answer taken away by the last check, rule " + plan.lastCheck.substr(0, 1)];
        heldOutShapes[where + " (one answer)"] = plan.lastCheck;
    }
    const std::vector<CuePoint> &ontoE = engineIsA ? plan.cuesIfBWins : plan.cuesIfAWins;
    const std::vector<CuePoint> &ontoX = engineIsA ? plan.cuesIfAWins : plan.cuesIfBWins;
    if (offersE) {
        tryAnswer(shape, engineIsA, "Engine's answer", plan, ontoX, false, mayAskAgain);
    }
    if (offersX) {
        tryAnswer(shape, engineIsA, "rekordbox's answer", plan, ontoE, true, mayAskAgain);
    }
    if (!plan.cuesIfKeepBoth.empty()) {
        tryAnswer(shape, engineIsA, "Keep both", plan, plan.cuesIfKeepBoth, plan.keepBothDirection == toE, mayAskAgain);
    }
}


// Every combination of `options` on `pads` pads.
void eachPads(const std::vector<Pad> &options, int pads, const std::function<void(const std::vector<Pad> &)> &visit)
{
    std::vector<std::size_t> at(static_cast<std::size_t>(pads), 0);
    while (true) {
        std::vector<Pad> shape;
        for (const std::size_t i : at) {
            shape.push_back(options[i]);
        }
        visit(shape);
        std::size_t i = 0;
        while (i < at.size() && ++at[i] == options.size()) {
            at[i++] = 0;
        }
        if (i == at.size()) {
            return;
        }
    }
}

}  // namespace

int main()
{
    const auto started = std::chrono::steady_clock::now();
    // TABLE_DUMP=<file>: the tracks asked again with no Engine pad pair
    // before or after, to plan on an older tree (S5 of the review).
    std::ofstream dumpFile;
    if (const char *path = std::getenv("TABLE_DUMP")) {
        dumpFile.open(path);
        dump = &dumpFile;
    }
    long shapes = 0;
    struct Table
    {
        int pads;
        std::vector<Pad> rekordbox;
        std::vector<Memory> memory;
        std::vector<Pad> engine;
        std::vector<bool> cuePoint;
        bool fullPads = false;
    };
    const std::vector<Table> tables{
        // Two pads, every kind.
        {2,
         {Pad::Empty, Pad::Hot, Pad::HotMoved, Pad::LoopA, Pad::LoopB},
         {Memory::None, Memory::Cue, Memory::LoopA, Memory::LoopB},
         {Pad::Empty, Pad::Hot, Pad::HotMemory, Pad::LoopA, Pad::LoopB, Pad::HotLoopA, Pad::HotLoopB},
         {false, true}},
        // Three pads, one loop place.
        {3,
         {Pad::Empty, Pad::Hot, Pad::LoopA, Pad::LoopB},
         {Memory::None, Memory::LoopA},
         {Pad::Empty, Pad::Hot, Pad::LoopA, Pad::HotLoopA},
         {false}},
        // Round 4: hot cues in the first second (M1), two memory cues (M2),
        // cues a few ms apart.
        {2,
         {Pad::Empty, Pad::Hot, Pad::HotEarly, Pad::HotNear, Pad::LoopA},
         {Memory::None, Memory::LoopA, Memory::TwoCues, Memory::CueNear, Memory::CueAndLoopA},
         {Pad::Empty, Pad::Hot, Pad::HotEarly, Pad::LoopA, Pad::HotLoopA, Pad::HotEarlyLoopA},
         {false, true}},
        // Round 4: eight full pads, two of them varied.
        {2,
         {Pad::Empty, Pad::Hot, Pad::HotEarly, Pad::LoopA},
         {Memory::None, Memory::Cue, Memory::LoopA, Memory::LoopB},
         {Pad::Empty, Pad::Hot, Pad::HotEarly, Pad::LoopA, Pad::HotLoopA, Pad::HotLoopB, Pad::HotEarlyLoopA},
         {false},
         true},
    };
    for (const Table &table : tables) {
        eachPads(table.rekordbox, table.pads, [&](const std::vector<Pad> &rekordbox) {
            for (const Memory memory : table.memory) {
                eachPads(table.engine, table.pads, [&](const std::vector<Pad> &engine) {
                    for (const bool cuePoint : table.cuePoint) {
                        const Shape shape{rekordbox, memory, engine, cuePoint, table.fullPads};
                        for (const bool engineIsA : {false, true}) {
                            tryShape(shape, engineIsA);
                            ++shapes;
                        }
                    }
                });
            }
        });
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::cout << shapes << " shapes in " << seconds << " s\n";
    for (const auto &[what, count] : counts) {
        std::cout << "  " << what << ": " << count << "\n";
    }
    // Each shape the last check holds out, or takes an answer of, with the
    // rule: the aim is none.
    for (const auto &[shape, why] : heldOutShapes) {
        std::cout << "  last check: " << shape << ": " << why << "\n";
    }
    for (const auto &[kind, count] : failuresByKind) {
        std::cout << "  " << kind << ": " << count << "\n";
    }
    if (failures) {
        std::cerr << failures << " FAILED\n";
        return 1;
    }
    std::cout << "all settled\n";
    return 0;
}
