// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/engine_cue_translation.hpp"

#include "domain/junk_cue.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>

namespace seabass::domain
{

namespace
{

// Within the planner's tolerance (domain/cue_tolerance.hpp), so a cue
// that drifted by a cross-format rounding is still the same cue.
bool samePlace(const CuePoint &a, const CuePoint &b, double toleranceMs)
{
    return a.isLoop == b.isLoop && std::abs(a.positionMs - b.positionMs) < toleranceMs;
}

bool isHot(const CuePoint &cue)
{
    return cue.kind == CuePoint::Kind::Hot;
}

bool padIsValid(int pad)
{
    return pad >= 1 && pad <= EngineHotCuePads;
}

}  // namespace

EngineCueTranslation translateCuesForEngine(const std::vector<CuePoint> &cues, const std::vector<CuePoint> &existing,
                                            double toleranceMs, double shiftMs, const std::vector<int> &takenPads,
                                            const EngineLoopSlots &loopSlots)
{
    EngineCueTranslation result;
    bool padTaken[EngineHotCuePads + 1] = {};
    // Taken for a cue; Engine keeps a pad's loop beside its cue. A loop
    // slot of one of Engine's loops read under another number is taken
    // for a loop.
    const auto in = [](const std::vector<int> &pads, int pad) {
        return std::find(pads.begin(), pads.end(), pad) != pads.end();
    };
    const auto freeFor = [&](const CuePoint &cue, int pad) {
        return !padTaken[pad] && (cue.isLoop ? !in(loopSlots.taken, pad) : !in(takenPads, pad));
    };
    // The slot Engine holds this memory loop's translation on, or 0.
    const auto heldSlot = [&](const CuePoint &cue) {
        for (const auto &[memory, slot] : loopSlots.held) {
            if (cue.isLoop && memory.isLoop && cue.positionMs == memory.positionMs && cue.loopEndMs == memory.loopEndMs
                && padIsValid(slot)) {
                return slot;
            }
        }
        return 0;
    };

    // Hot cues and hot loops keep their pads.
    for (const CuePoint &cue : cues) {
        if (isHot(cue) && padIsValid(cue.hotCueNumber)) {
            padTaken[cue.hotCueNumber] = true;
            result.cues.push_back(cue);
        }
    }

    // Memory cues first, then memory loops, each in time order.
    std::vector<CuePoint> memory;
    for (const CuePoint &cue : cues) {
        if (!isHot(cue)) {
            memory.push_back(cue);
        }
    }
    std::stable_sort(memory.begin(), memory.end(), [](const CuePoint &a, const CuePoint &b) {
        if (a.isLoop != b.isLoop) {
            return !a.isLoop;
        }
        return a.positionMs < b.positionMs;
    });

    std::optional<CuePoint> existingMain;
    for (const CuePoint &cue : existing) {
        if (!isHot(cue)) {
            existingMain = cue;
            break;
        }
    }

    // Already on a pad: one of the hot cues sits here.
    const auto onAPad = [&](const CuePoint &cue) {
        return std::any_of(result.cues.begin(), result.cues.end(), [&](const CuePoint &hot) {
            return isHot(hot) && samePlace(hot, cue, toleranceMs);
        });
    };
    const auto putOn = [&](const CuePoint &cue, int pad) {
        padTaken[pad] = true;
        CuePoint translated = cue;
        translated.kind = CuePoint::Kind::Hot;
        translated.hotCueNumber = pad;
        if (translated.color == "#000000") {
            translated.color.clear();
        }
        result.cues.push_back(translated);
    };
    const auto hotCues = static_cast<int>(result.cues.size());
    // With pads taken, the free ones are not the ones the import would
    // give, and a new cue must not get the pad of one Engine holds: those
    // keep theirs first, each pad its nearest cue.
    if (!takenPads.empty()) {
        const auto ownHotCues = std::to_array(padTaken);  // Engine's cue and loop on one pad both stay
        for (const CuePoint &had : existing) {
            if (!isHot(had) || !padIsValid(had.hotCueNumber) || ownHotCues[had.hotCueNumber]
                || (!had.isLoop && std::find(takenPads.begin(), takenPads.end(), had.hotCueNumber) != takenPads.end())) {
                continue;
            }
            const CuePoint *nearest = nullptr;
            for (const CuePoint &cue : memory) {
                if (samePlace(had, cue, toleranceMs) && !onAPad(cue)
                    && (!nearest || std::abs(cue.positionMs - had.positionMs) < std::abs(nearest->positionMs - had.positionMs))) {
                    nearest = &cue;
                }
            }
            if (nearest) {
                putOn(*nearest, had.hotCueNumber);
            }
        }
    }

    // Cues and loops the import has no pad for stay off here too, though a
    // loop's place beside a taken pad may be free: a track that was in sync
    // stays so.
    int importPads = EngineHotCuePads;
    for (int pad = 1; pad <= EngineHotCuePads; ++pad) {
        importPads -= std::any_of(cues.begin(), cues.end(), [&](const CuePoint &cue) {
            return isHot(cue) && cue.hotCueNumber == pad;
        });
    }
    const auto held = static_cast<int>(std::count_if(result.cues.begin(), result.cues.end(), isHot));
    int wantPads = 0;

    for (const CuePoint &cue : memory) {
        // Engine holds it already, on its own slot beside a hot cue: there,
        // whatever the pad's hot cue, and on no second slot.
        if (const int slot = heldSlot(cue); slot != 0 && !isHot(cue)) {
            // Kept on its pad above already (a cue in the first second there).
            if (onAPad(cue)) {
                continue;
            }
            CuePoint translated = cue;
            translated.kind = CuePoint::Kind::Hot;
            translated.hotCueNumber = slot;
            if (translated.color == "#000000") {
                translated.color.clear();
            }
            result.cues.push_back(translated);
            continue;
        }
        const bool heldItself = std::any_of(result.cues.begin() + hotCues, result.cues.begin() + held, [&](const CuePoint &hot) {
            return hot.isLoop == cue.isLoop && hot.positionMs == cue.positionMs;
        });
        wantPads += heldItself ? 1 : 0;
        if (onAPad(cue)) {
            continue;
        }
        if (++wantPads > importPads && !takenPads.empty()) {
            result.leftOut.push_back(cue);
            continue;
        }
        int pad = 0;
        // The pad Engine already holds this cue on, when it is still free.
        for (const CuePoint &had : existing) {
            if (isHot(had) && padIsValid(had.hotCueNumber) && freeFor(cue, had.hotCueNumber)
                && samePlace(had, cue, toleranceMs)) {
                pad = had.hotCueNumber;
                break;
            }
        }
        for (int candidate = 1; pad == 0 && candidate <= EngineHotCuePads; ++candidate) {
            if (freeFor(cue, candidate)) {
                pad = candidate;
            }
        }
        if (pad == 0) {
            result.leftOut.push_back(cue);
            continue;
        }
        putOn(cue, pad);
    }

    // The main cue: Engine's own if it has one, else the earliest memory
    // cue Engine can hold. A loop is a loop, not a cue point.
    if (existingMain) {
        result.cues.push_back(*existingMain);
        return result;
    }
    const CuePoint *earliest = nullptr;
    for (const CuePoint &cue : memory) {
        if (cue.isLoop || !engineCanHoldMemoryCue(cue, shiftMs)) {
            continue;
        }
        if (!earliest || cue.positionMs < earliest->positionMs) {
            earliest = &cue;
        }
    }
    if (earliest) {
        CuePoint main = *earliest;
        main.kind = CuePoint::Kind::Memory;
        main.hotCueNumber = 0;
        result.cues.push_back(main);
    }
    return result;
}

namespace
{

// Whether Engine's pads at `cues`' memory cues are the ones a sync that
// left `takenPads` alone put them on. Cues Engine held kept their pads and
// new ones got the lowest free, so of n memory cues each has one pad, among
// the first n free ones, in any order. The track as a whole, or not.
bool onTranslationsPads(const std::vector<CuePoint> &engineCues, const std::vector<CuePoint> &cues, double toleranceMs,
                        const std::vector<int> &takenPads, const EngineLoopSlots &loopSlots)
{
    const auto ownHotCue = [&](const CuePoint &cue, bool onItsPad) {
        return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &own) {
            return isHot(own) && (!onItsPad || own.hotCueNumber == cue.hotCueNumber) && samePlace(own, cue, toleranceMs);
        });
    };
    std::vector<const CuePoint *> memory;
    for (const CuePoint &cue : cues) {
        const bool listed = std::any_of(memory.begin(), memory.end(), [&](const CuePoint *have) {
            return samePlace(*have, cue, toleranceMs);
        });
        if (!isHot(cue) && !listed && !ownHotCue(cue, false)) {
            memory.push_back(&cue);
        }
    }
    // A memory loop Engine holds on a known slot (#516) is there, and on
    // no free pad of the import's.
    std::vector<const CuePoint *> heldLoops;
    for (const CuePoint &cue : engineCues) {
        for (const auto &[held, slot] : loopSlots.held) {
            if (isHot(cue) && cue.isLoop && cue.hotCueNumber == slot && samePlace(held, cue, toleranceMs)) {
                heldLoops.push_back(&cue);
                std::erase_if(memory, [&](const CuePoint *m) { return m->isLoop && samePlace(*m, held, toleranceMs); });
            }
        }
    }
    const auto count = static_cast<int>(memory.size());
    for (const CuePoint &cue : engineCues) {
        if (!isHot(cue) || ownHotCue(cue, true)
            || std::find(heldLoops.begin(), heldLoops.end(), &cue) != heldLoops.end()) {
            continue;
        }
        const auto isFree = [&](int pad) {
            const bool hotCue = std::any_of(cues.begin(), cues.end(), [&](const CuePoint &own) {
                return isHot(own) && own.hotCueNumber == pad;
            });
            // A held slot is no free pad of the import's, nor a taken loop
            // slot for a loop.
            const bool held = std::any_of(heldLoops.begin(), heldLoops.end(),
                                          [&](const CuePoint *h) { return h->hotCueNumber == pad; });
            const bool loopSlotTaken =
                cue.isLoop
                && std::find(loopSlots.taken.begin(), loopSlots.taken.end(), pad) != loopSlots.taken.end();
            return !hotCue && !held && !loopSlotTaken
                && (cue.isLoop || std::find(takenPads.begin(), takenPads.end(), pad) == takenPads.end());
        };
        int rank = 1;
        for (int pad = 1; pad < cue.hotCueNumber; ++pad) {
            rank += isFree(pad) ? 1 : 0;
        }
        const bool amongTheFirst = isFree(cue.hotCueNumber) && rank <= count;
        const bool atAMemoryCue = std::any_of(cues.begin(), cues.end(), [&](const CuePoint &own) {
            return !isHot(own) && samePlace(own, cue, toleranceMs);
        });
        if (!atAMemoryCue) {
            // A hot cue of Engine's own on one of their pads: no sync left
            // the track like this.
            if (amongTheFirst) {
                return false;
            }
            continue;
        }
        auto nearest = memory.end();
        for (auto it = memory.begin(); it != memory.end(); ++it) {
            if (samePlace(**it, cue, toleranceMs)
                && (nearest == memory.end()
                    || std::abs((*it)->positionMs - cue.positionMs) < std::abs((*nearest)->positionMs - cue.positionMs))) {
                nearest = it;
            }
        }
        if (nearest == memory.end() || !amongTheFirst) {
            return false;
        }
        memory.erase(nearest);
    }
    return true;
}

}  // namespace

CuesFromEngine cuesFromEngine(const std::vector<CuePoint> &engineCues, const std::vector<CuePoint> &cues,
                              double toleranceMs, const std::vector<int> &takenPads, const EngineLoopSlots &loopSlots)
{
    CuesFromEngine result;
    // The pads Engine DJ's own import gives the memory cues: free pads in
    // time order, nothing Engine had before taken into account. Worked out
    // only once a pad is found at a memory cue.
    std::optional<std::vector<CuePoint>> imported;
    const auto importPadOf = [&](const CuePoint &memory) {
        if (!imported) {
            imported = translateCuesForEngine(cues, {}, toleranceMs).cues;
        }
        for (const CuePoint &pad : *imported) {
            if (isHot(pad) && pad.positionMs == memory.positionMs && pad.isLoop == memory.isLoop) {
                return pad.hotCueNumber;
            }
        }
        return 0;
    };
    for (const CuePoint &cue : engineCues) {
        if (!isHot(cue)) {
            result.memoryCues.push_back(cue);
            continue;
        }
        const bool isOwnHotCue = std::any_of(cues.begin(), cues.end(), [&](const CuePoint &own) {
            return isHot(own) && own.hotCueNumber == cue.hotCueNumber && samePlace(own, cue, toleranceMs);
        });
        // One in the first second is no translation of a memory cue after
        // it. The planners leave those before it out of `cues`, and give an
        // early pad only to compare it with the other side's hot cue there.
        const bool atAnEarlyMemoryCue = std::any_of(cues.begin(), cues.end(), [&](const CuePoint &own) {
            return !isHot(own) && isJunkCue(own) && samePlace(own, cue, toleranceMs);
        });
        if (isOwnHotCue || (isJunkCue(cue) && !atAnEarlyMemoryCue)) {
            result.hotCues.push_back(cue);
            continue;
        }
        // The memory cue this pad translates. Of several within the
        // tolerance (two markers half a beat apart), the one the import
        // put on this very pad, else the nearest.
        const CuePoint *translationOf = nullptr;
        bool onImportsPad = false;
        for (const CuePoint &memory : cues) {
            if (memory.kind != CuePoint::Kind::Memory || !samePlace(memory, cue, toleranceMs)) {
                continue;
            }
            if (importPadOf(memory) == cue.hotCueNumber) {
                translationOf = &memory;
                onImportsPad = true;
                break;
            }
            if (translationOf == nullptr
                || std::abs(memory.positionMs - cue.positionMs) < std::abs(translationOf->positionMs - cue.positionMs)) {
                translationOf = &memory;
            }
        }
        if (translationOf == nullptr) {
            result.hotCues.push_back(cue);
            continue;
        }
        // The memory cue it translates, as that catalog knows it, so a
        // write back carries that catalog's own colour and comment.
        result.memoryCues.push_back(*translationOf);
        if (!onImportsPad) {
            result.uncertain.push_back({cue, *translationOf});
        }
        if (cue.isLoop && std::abs(cue.loopEndMs - translationOf->loopEndMs) >= toleranceMs) {
            result.loopEnds.push_back({cue, *translationOf});
        }
    }
    if (!result.uncertain.empty() && !takenPads.empty() && onTranslationsPads(engineCues, cues, toleranceMs, takenPads, loopSlots)) {
        result.uncertain.clear();
    }
    return result;
}

std::vector<CuePoint> cuesInTermsOf(const std::vector<CuePoint> &engineCues, const std::vector<CuePoint> &cues,
                                    double toleranceMs)
{
    CuesFromEngine seen = cuesFromEngine(engineCues, cues, toleranceMs);
    std::vector<CuePoint> out = std::move(seen.hotCues);
    for (const CuePoint &memory : seen.memoryCues) {
        const bool already = std::any_of(out.begin(), out.end(), [&](const CuePoint &have) {
            return have.kind == CuePoint::Kind::Memory && samePlace(have, memory, toleranceMs);
        });
        if (!already) {
            CuePoint cue = memory;
            cue.kind = CuePoint::Kind::Memory;
            cue.hotCueNumber = 0;
            out.push_back(cue);
        }
    }
    return out;
}

}  // namespace seabass::domain
