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
//    or the plan's texts say it stays out;
// 6. it renumbers nothing of Engine's own.
// Positions compare within the pair's cue tolerance (cueToleranceFor).

// Why `written`, cues of `source` written onto `target` (both as scanned),
// fails the check: the first rule it breaks, in a line for a log and a
// test. Empty when it passes. `said` is what the plan tells the DJ,
// `saidOut` the cues it says stay off. `question` is set for an answer
// of a question, whose panel shows both sides' pads.
std::string lastCheckProblem(const Track &source, const Track &target, const std::vector<CuePoint> &written,
                             const std::string &said, const std::vector<CuePoint> &saidOut, bool question,
                             double toleranceMs, double placeMs);

// Applies the check to every write of `plan` (plan.match as scanned). A
// write that fails is not offered: an answer of a question is taken away
// (SyncPlan::offersA, offersB, the Keep both answer), and a plan with
// nothing left to offer holds the track out (Reason::LoopsHeldOut).
// Nothing happens for a pair without Engine, or where Engine holds no loop.
void applyLastCheck(SyncPlan &plan);

}  // namespace seabass::domain
