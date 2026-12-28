// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <vector>

#include "domain/sync_planning.hpp"

namespace seabass::domain
{

// #516, the last check before a write is offered. Three rounds of review
// found a write that lost a loop, each time by a way the planner's own
// rules did not see. So every write a plan of Engine DJ and another
// catalog offers is compared here with both sides as scanned, knowing
// nothing of how the plan came about, and with none of the planner's
// helpers. Only where Engine holds a loop: every other track stays
// exactly as it was planned.
//
// A write passes when:
// 1. it puts no hot cue and loop on one pad of the other side that the
//    pad did not hold before;
// 2. it puts no two loops, and no two hot cues, in one Engine pad;
// 3. it holds nothing twice at one place that either side holds once;
// 4. every cue and loop its target had is still there, or the plan's
//    texts name it;
// 5. every hot cue and loop of its source is on the target afterwards,
//    or the plan's texts say it stays out (a write meant to carry only
//    part of its source, the record's merge, skips this rule);
// 6. it renumbers nothing of Engine's own.
// Positions compare within the pair's cue tolerance (cueToleranceFor).

// lastCheckProblem's finding as the DJ reads it: what that write of
// `source`'s cues onto `target` would do ("Engine DJ would get the loop at
// 2:00.000 twice"), then `toHaveIt` and what to change to have it.
std::string lastCheckSays(const std::string &problem, const Track &source, const Track &target,
                          const std::string &toHaveIt = "To use them");

// Why `written`, cues of `source` written onto `target` (both as scanned),
// fails the check: the first rule it breaks, in a line for a log and a
// test. Empty when it passes. `said` is what the plan tells the DJ,
// `saidOut` the cues it says stay off. `question` is set for an answer
// of a question, whose panel shows both sides' pads. `wholeSource` false
// skips rule 5: the write carries only part of its source on purpose (the
// three-way merge of the rekordbox Export page, where the record decides
// what goes over and its rows say so).
std::string lastCheckProblem(const Track &source, const Track &target, const std::vector<CuePoint> &written,
                             const std::string &said, const std::vector<CuePoint> &saidOut, bool question,
                             double toleranceMs, double placeMs, bool wholeSource = true);

// Applies the check to every write of `plan` (plan.match as scanned). A
// write that fails is not offered: an answer of a question is taken away
// (SyncPlan::offersA, offersB, the Keep both answer), and a plan with
// nothing left to offer holds the track out (Reason::LoopsHeldOut).
// Nothing happens for a pair without Engine, or where Engine holds no loop.
void applyLastCheck(SyncPlan &plan);

// `plan` holds the track out (Reason::LoopsHeldOut): nothing offered,
// nothing written, `text` for the DJ, `why` for a log and the tests.
void holdOutTrack(SyncPlan &plan, const std::string &text, const std::string &why);

// #516 round 5: `track` holds the same loop on two pads or more: two
// loops whose start and end are within `withinMs`, or both within that of
// one loop of `other`, as either could be that one. The pads of each such
// loop, lowest first; empty for none. Loops the preference ignores (in the
// first second) do not count, nor a loop `other` holds on the same pads,
// pad for pad.
std::vector<std::vector<int>> sameLoopOnPads(const Track &track, const Track &other, double withinMs);

// Why a track of Engine DJ and another catalog is held out before it is
// planned (#516 round 5), or empty. Rare shapes the planner's rules cannot
// tell apart are left alone and said, not handled:
// - Engine holds the same loop on two pads: nothing tells which of them
//   the other side's loop is;
// - the other side holds the same loop on two pads: a write onto Engine
//   puts it there twice (the first rule then), and which of them Engine's
//   loop is nothing tells either.
// The text names the pads and what to do: "Engine DJ has the same loop on
// pads 1 and 4. Delete one of them in Browse Library, then Sync again".
// That only where the loops are within 60 ms of each other (the last
// check's rule 3); loops farther apart (half and a quarter beat from one
// start) are two loops: "Engine DJ's loops on pads 2 (2:00.000 to
// 2:00.234) and 3 (2:00.000 to 2:00.117) are too close together for
// Seabass to tell apart, so it leaves the cues of this track alone".
std::string sameLoopHoldOut(const Track &engine, const Track &other, double withinMs);

}  // namespace seabass::domain
