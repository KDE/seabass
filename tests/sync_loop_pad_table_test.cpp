// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #516 slice 2: a table of small shapes of hot cues, hot loops, memory
// cues and memory loops on two or three pads, rekordbox against Engine DJ,
// Engine as A and as B. Every way out of every plan (the one write, or
// each answer of a question: either side, Keep both) is applied the way a
// save would, and the track planned again. Each time:
// - no write leaves a pad pair (a hot cue and a loop on one pad) that the
//   side did not have before;
// - no cue of the side written goes unless the plan's texts name it;
// - the next Sync asks nothing, and is quiet after at most two writes
//   that ask nothing either (a plan writes one way, so what each side alone
//   has goes over in turn; after Keep both, Engine's loop goes to its own
//   pad on the other side), each checked as the first.
// A failing shape prints on one line, so it can be read back as a case;
// TABLE_ALL=1 prints every one, else the first 60. About 36,000 shapes in
// some 15 s of a debug build.

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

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
    }
    return "?";
}

// rekordbox's memory list.
enum class Memory { None, Cue, LoopA, LoopB };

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
    }
    return "?";
}

struct Shape
{
    std::vector<Pad> rekordbox;
    Memory rekordboxMemory = Memory::None;
    std::vector<Pad> engine;
    bool engineCuePoint = false;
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
    return out + "]" + (shape.engineCuePoint ? " cue point" : "");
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
    }
    return sideOf("rekordbox", cues);
}

Track engineOf(const Shape &shape)
{
    std::vector<CuePoint> cues;
    for (std::size_t i = 0; i < shape.engine.size(); ++i) {
        addPad(cues, static_cast<int>(i) + 1, shape.engine[i]);
    }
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

// The same cue after a write: a loop by its place (any pad, hot or memory
// loop: a moved loop and the translation are the same loop), a cue by its
// place (a memory cue Engine holds on a pad is that cue).
bool keeps(const std::vector<CuePoint> &after, const CuePoint &cue)
{
    for (const CuePoint &c : after) {
        if (c.isLoop == cue.isLoop && std::abs(c.positionMs - cue.positionMs) < 1.0
            && (!cue.isLoop || std::abs(c.loopEndMs - cue.loopEndMs) < 1.0)) {
            return true;
        }
    }
    return false;
}

// Whether the plan's texts name a cue: its place, or its pad ("pad 3",
// "pads 2, 5 and 7").
bool names(const SyncPlan &plan, const CuePoint &cue)
{
    const std::string text =
        plan.reasonText + " " + plan.padNote + " " + describeCuesLeftOut(plan.cuesLeftOut, plan.reasonText);
    if (text.find(formatCuePosition(cue.positionMs)) != std::string::npos) {
        return true;
    }
    if (cue.kind != CuePoint::Kind::Hot) {
        return false;
    }
    // "Pad 1 is a loop on Engine DJ and a cue on rekordbox ..., and 1 more
    // pad differs": a question shows both sides' pads beside it, each one
    // named there.
    if (plan.needsChoice && text.find(" more pad") != std::string::npos) {
        return true;
    }
    static const std::regex pads("[Pp]ads? ([0-9]+(?:, [0-9]+)*(?: and [0-9]+)?)");
    static const std::regex number("[0-9]+");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), pads); it != std::sregex_iterator(); ++it) {
        const std::string list = (*it)[1];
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
            out += std::string(c.isLoop ? "mL@" : "m@") + std::to_string(static_cast<long>(c.positionMs / 1000));
        } else {
            out += std::string(c.isLoop ? "L" : "H") + std::to_string(c.hotCueNumber) + "@"
                + std::to_string(static_cast<long>(c.positionMs / 1000));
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
long askedAgainKnown = 0;
std::map<std::string, int> failuresByKind;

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

// One way out: `written` goes onto Engine (onEngine) or the other side.
void tryAnswer(const Shape &shape, bool engineIsA, const std::string &answer, const SyncPlan &plan,
               const std::vector<CuePoint> &written, bool onEngine, bool mayAskAgain)
{
    const Track x = rekordboxOf(shape);
    const Track e = engineOf(shape);
    const std::string where = nameOf(shape) + (engineIsA ? " [Engine as A]" : " [Engine as B]") + ", " + answer;
    std::string problem;
    const Track &target = onEngine ? e : x;
    const std::vector<CuePoint> after = saved(written, onEngine, problem);
    if (!problem.empty()) {
        fail("engine-slot", where + ": " + problem + " in " + describe(written));
    }
    // No pad pair the side did not have.
    const std::set<int> before = pairsOf(target.cues);
    for (const int pad : pairsOf(after)) {
        if (!before.count(pad)) {
            fail(onEngine ? "new-pair-engine" : "new-pair-other",
                 where + ": pad " + std::to_string(pad) + " pair in " + describe(after) + "; " + said(plan));
        }
    }
    // Nothing lost unsaid.
    for (const CuePoint &cue : target.cues) {
        if (!keeps(after, cue) && !names(plan, cue)) {
            fail(onEngine ? "lost-engine" : "lost-other",
                 where + ": " + describe({cue}) + " gone unnamed, " + describe(target.cues) + " -> " + describe(after)
                     + "; " + said(plan));
        }
    }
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
        std::string again;
        const std::vector<CuePoint> then = saved(next.cuesToApply, ontoEngine, again);
        for (const int pad : pairsOf(then)) {
            if (!pairsOf(t.cues).count(pad)) {
                fail(ontoEngine ? "new-pair-engine" : "new-pair-other",
                     where + ", then a write: pad " + std::to_string(pad) + " pair in " + describe(then) + "; " + said(next));
            }
        }
        for (const CuePoint &cue : t.cues) {
            if (!keeps(then, cue) && !names(next, cue)) {
                fail(ontoEngine ? "lost-engine" : "lost-other",
                     where + ", then a write: " + describe({cue}) + " gone unnamed, " + describe(t.cues) + " -> "
                         + describe(then) + "; " + said(next));
            }
        }
        t.cues = then;
        next = planOf(x2, e2, engineIsA);
    }
    if (mayAskAgain && next.needsChoice) {
        ++askedAgainKnown;
        return;
    }
    // "A translated memory cue or a new hot cue?" about a loop or a cue
    // alone on its Engine pad, no Engine pad holding both: the pads Engine
    // DJ's import gives memory cues follow rekordbox's pads, which the
    // answer changed (cuesFromEngine). Older than #516, none of its rules.
    if (next.needsChoice && next.reason == SyncPlan::Reason::EngineMemoryOrHotCue && !engineHoldsLoopBesideHotCue(e2)) {
        ++askedAgainKnown;
        return;
    }
    if (!quiet(next)) {
        fail(next.needsChoice ? "asks-again" : "writes-again",
             where + ": then " + describe(x2.cues) + " / Engine " + describe(e2.cues) + " plans " + said(next));
    }
}

// Engine DJ holds two cues of one kind (two loops, or two hot cues) at one
// place on two pads, and rekordbox a memory cue or loop there. Which of the
// two pads is that memory cue's translation (cuesFromEngine) nothing says,
// so Sync asks "a translated memory cue or a new hot cue?", and after
// Engine's answer it may ask again about the other pad. Older than #516
// and none of its rules (no loop beside a hot cue decides it): such a
// shape may ask again; every other check holds for it too.
bool twoEngineCuesAtAMemoryCue(const Shape &shape)
{
    const Track x = rekordboxOf(shape);
    const Track e = engineOf(shape);
    for (const CuePoint &a : e.cues) {
        for (const CuePoint &b : e.cues) {
            if (&a == &b || a.kind != CuePoint::Kind::Hot || b.kind != CuePoint::Kind::Hot || a.isLoop != b.isLoop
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

void tryShape(const Shape &shape, bool engineIsA)
{
    const Track x = rekordboxOf(shape);
    const Track e = engineOf(shape);
    const SyncPlan plan = planOf(x, e, engineIsA);
    const SyncPlan::Direction toE = engineIsA ? SyncPlan::Direction::ToA : SyncPlan::Direction::ToB;
    if (quiet(plan)) {
        return;
    }
    const bool mayAskAgain = twoEngineCuesAtAMemoryCue(shape);
    if (!plan.needsChoice) {
        tryAnswer(shape, engineIsA, "the write", plan, plan.cuesToApply, plan.direction == toE, mayAskAgain);
        return;
    }
    const std::vector<CuePoint> &ontoE = engineIsA ? plan.cuesIfBWins : plan.cuesIfAWins;
    const std::vector<CuePoint> &ontoX = engineIsA ? plan.cuesIfAWins : plan.cuesIfBWins;
    tryAnswer(shape, engineIsA, "Engine's answer", plan, ontoX, false, mayAskAgain);
    tryAnswer(shape, engineIsA, "rekordbox's answer", plan, ontoE, true, mayAskAgain);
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
    long shapes = 0;
    struct Table
    {
        int pads;
        std::vector<Pad> rekordbox;
        std::vector<Memory> memory;
        std::vector<Pad> engine;
        std::vector<bool> cuePoint;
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
    };
    for (const Table &table : tables) {
        eachPads(table.rekordbox, table.pads, [&](const std::vector<Pad> &rekordbox) {
            for (const Memory memory : table.memory) {
                eachPads(table.engine, table.pads, [&](const std::vector<Pad> &engine) {
                    for (const bool cuePoint : table.cuePoint) {
                        const Shape shape{rekordbox, memory, engine, cuePoint};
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
    std::cout << shapes << " shapes in " << seconds << " s; " << askedAgainKnown
              << " answers asked again about a memory cue's translation (older than #516)\n";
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
