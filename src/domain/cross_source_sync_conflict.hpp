// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <string>

#include <vector>

#include "domain/sync_planning.hpp"
#include "domain/track.hpp"

namespace seabass::domain
{

// Two different SyncPlans -- each from a DIFFERENT pairwise comparison
// (rekordbox<->Engine, rekordbox<->OneLibrary, Engine<->OneLibrary, see
// application::SyncLibraries) -- that both propose writing cues to the
// exact same physical track in a third catalog, and whose proposals
// actually disagree. Neither pairwise SyncPlanner can detect this on its
// own: it only ever sees two catalogs at a time, so it has no way to know
// a third pair independently wants to write something different to the
// same target. See CrossSourceConflictDetector::detect().
//
// Also carries one pair's own choice (samePair, from
// SyncPlan::needsChoice), so the page lists every decision the same way.
// Either way it is surfaced for a manual pick instead of guessed at, with
// the reason a DJ is shown.
struct CrossSourceSyncConflict
{
    Track target;  // the shared target track, currently missing/behind on both proposals

    Track sourceA;
    std::vector<CuePoint> cuesFromA;
    // A 0:00 memory cue is almost always accidental (see
    // domain::JunkCueFinder's own doc comment) -- flagged here as a hint
    // toward resolving the conflict, e.g. by cleaning that cue up first
    // and re-syncing, rather than a reason to silently drop it: it's not
    // itself proof the two sides agree once removed, just something
    // worth knowing before making the manual choice.
    bool sourceAHasJunkCue = false;

    Track sourceB;
    std::vector<CuePoint> cuesFromB;
    bool sourceBHasJunkCue = false;

    // Not two catalogs disagreeing about a third, but one pair's own two
    // sides the planner could not settle (SyncPlan::needsChoice). Then
    // sourceA and sourceB are the two tracks as they are, cuesFromA is what
    // choosing A writes onto B, cuesFromB what choosing B writes onto A, and
    // target is just sourceA, for the heading.
    bool samePair = false;
    // SyncPlan::cuesLeftOut of the plan this came from: what a pick that
    // writes Engine leaves off it.
    std::vector<CuePoint> cuesLeftOut;

    // Why this needs a pick: the plan's own reason for a samePair choice,
    // SyncPlan::Reason::SourcesDisagree otherwise. reasonText is the line
    // the page and the CLI show.
    SyncPlan::Reason reason = SyncPlan::Reason::None;
    std::string reasonText;
    // The plan's SyncPlan::positionToleranceMs, for counting a pick's cues.
    double positionToleranceMs = CueFallbackToleranceMs;

    // #516: a choice between Engine's loop and a rekordbox loop on another
    // pad (SyncPlan::cuesIfKeepBoth and its labels). labelA and labelB name
    // each side's pick in its own words ("Replace the Loop on Pad 3"),
    // empty for the page's usual "Use These Cues"; keepBothLabel is a third
    // way out, empty for none, that writes cuesKeepBoth the way
    // keepBothDirection says.
    std::vector<CuePoint> cuesKeepBoth;
    SyncPlan::Direction keepBothDirection = SyncPlan::Direction::None;
    std::string labelA;
    std::string labelB;
    std::string keepBothLabel;
    // SyncPlan::offersA and offersB: whether picking each side is offered
    // at all (#516's last check). A side not offered has an empty list and
    // is never staged.
    bool offersA = true;
    bool offersB = true;
};

struct CrossSourceConflictSplit
{
    std::vector<SyncPlan> nonConflicting;            // safe to apply directly, unchanged
    std::vector<CrossSourceSyncConflict> conflicts;  // need a manual pick first
};

class CrossSourceConflictDetector
{
public:
    // actionablePlans: every actionable plan (direction != None) across
    // every pair computed for one stick, already combined into one list
    // (see gui::SyncController::analyze()). Groups plans by (target
    // format, target track's exact file path) -- see
    // domain::matchTracks()'s own doc comment for why file path is this
    // codebase's most reliable cross-catalog track identity signal, and
    // therefore the right key for "is this actually the same target
    // track" here too.
    //
    // A group of size 1 passes through untouched. A group of size 2
    // whose two proposals agree (domain::sameCuesForSync -- the same
    // order/comment/color-tolerant comparison SyncPlanner itself
    // uses to avoid manufacturing a mismatch that could never resolve)
    // collapses to a single plan, since either proposal produces the
    // same result. A group of size 2 that genuinely disagrees becomes a
    // CrossSourceSyncConflict instead, and is not present in
    // nonConflicting at all until a caller resolves it.
    //
    // A group larger than 2 isn't possible with today's three-catalog
    // ceiling (a target format can only receive proposals from the other
    // two), so it isn't modeled -- TODO if a fourth catalog is ever
    // added, this needs real N-way resolution, not just a pairwise
    // comparison.
    static CrossSourceConflictSplit detect(const std::vector<SyncPlan> &actionablePlans);

    // detect() over the plans in `plans` that would write something,
    // done in place: the conflicts are returned, the plans they came from
    // leave `plans`, a pair of agreeing proposals stays as one, and every
    // other plan (those writing nothing included) keeps its place. For a
    // caller that lists the plans in the order the pairs made them, as
    // the CLI's sync does. Run after takeHotCueChoices(), as in the app.
    static std::vector<CrossSourceSyncConflict> takeSourceConflicts(std::vector<SyncPlan> &plans);

    // Moves every plan that needs the DJ's choice out of `plans` and
    // returns one samePair conflict for each file. A choice for the DJ,
    // never a plan to apply: see SyncPlan::needsChoice. Run
    // before detect(), so a plan waiting on a choice cannot also be collapsed
    // or grouped with another pair's proposal.
    //
    // Two rules keyed on the file, because rekordbox, OneLibrary and Engine
    // rows naming one file are one track:
    //
    // - One choice per file. rekordbox and OneLibrary are one library in two
    //   formats, so an Engine track whose hot cues differ from rekordbox's
    //   raises a choice in both the rekordbox<->Engine and the
    //   Engine<->OneLibrary pair. Two independent picks for one track can
    //   swap its hot cues rather than settle them, so only the rekordbox
    //   choice is kept -- writing rekordbox mirrors into OneLibrary anyway.
    //   A OneLibrary choice stays when nothing else raised one for that file.
    //
    // - Nothing else touches a file while its choice is open. Every other
    //   plan naming that file, in any format, is held back too, so staging
    //   cannot write to a track before the DJ has decided about it. They
    //   come back on the analysis after the choice is saved. A track held
    //   out over its loops (SyncPlan::Reason::LoopsHeldOut) has nothing to
    //   answer, so its reason says that the other catalog's cues wait too,
    //   if any do (#539).
    //
    // "The file" is both sides of a plan, compared through `fileKey`, never
    // one side's raw path. Each reader spells a path its own way (rekordbox
    // joins strings, Engine normalizes, OneLibrary uses the platform's
    // separators), so on Windows one file arrives as "E:\/Contents/x.mp3"
    // and "E:\Contents\x.mp3". And a pair matched by title can name two
    // different paths for one track. A choice therefore links every key its
    // two sides carry, and a plan is held back when either of its sides
    // shares a key with an open choice. Callers pass
    // application::normalizedPathKey; the domain does not depend on it.
    using FileKey = std::function<std::string(const std::string &)>;
    static std::vector<CrossSourceSyncConflict> takeHotCueChoices(std::vector<SyncPlan> &plans,
                                                                  const FileKey &fileKey);
};

}  // namespace seabass::domain
