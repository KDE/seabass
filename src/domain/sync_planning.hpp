// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <string>
#include <vector>

#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"
#include "domain/track.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

// Two tracks from different catalogs believed to be the same underlying
// song. Deliberately generic (trackA/trackB, not named after specific
// formats) -- this is reused for every pair of catalogs a stick might
// have (rekordbox<->Engine, rekordbox<->OneLibrary, Engine<->OneLibrary),
// see application::SyncLibraries's own doc comment. Each Track already
// carries its own catalog in Track::format, so callers needing to know
// which is which read trackA.format/trackB.format rather than this
// struct assuming fixed roles.
struct SyncMatch
{
    Track trackA;
    Track trackB;
};

// What to do about one SyncMatch's cues, decided without touching
// anything -- applying a plan is a separate, infrastructure-backed step.
//
// The rule (2026-10-04): everything the planner cannot know for sure is a
// choice for the DJ, and every choice says why (reason, reasonText). No
// clock decides anything: an XDJ-RX2 was measured stamping 2017, a Prime 4
// two hours off, and FAT times shift with the time zone. Measurements
// remove reasons over time; until something is measured, the DJ is asked.
struct SyncPlan
{
    enum class Kind {
        // Only one side has cues: propagate them to the other side.
        AOnly,
        BOnly,
        // Both sides have cues, and they differ. Either one side is only
        // missing something the other has, and the plan copies it across
        // (direction set, nothing of the target's is lost: memory cues go
        // as a union, and a side with no hot cues of its own receives the
        // other's), or the planner cannot tell which side is right, and
        // needsChoice is set with a reason.
        //
        // An Engine track whose memory cues are all among the other side's
        // is not a conflict: Engine holds one memory cue, and one of
        // rekordbox's three is agreement, not a difference.
        Conflict,
        // Both sides already have the same cues.
        AlreadyConsistent,
        // Neither side has any cues.
        NoCues,
    };
    enum class Direction { None, ToA, ToB };

    // Why a plan needs the DJ's choice (and, for StartCueOverEngine and
    // EngineOverEmptyPad alone, why a write onto rekordbox is planned). Tests assert this; the page
    // and the CLI show reasonText.
    enum class Reason {
        None,
        // A pad holds different cues, or is empty on one side.
        PadsDiffer,
        // Both sides have the pad, more than the tolerance apart but less
        // than a second: the case a tight tolerance exists to show.
        SamePadApart,
        // Same pad, a loop on one side and a plain cue on the other.
        LoopVsCue,
        // The same loop on both sides, starting at the same place, ending
        // more than the tolerance apart: its length was changed on one
        // side. A pad's loop, or a memory loop.
        LoopEndsDiffer,
        // An Engine pad sits at one of the other side's memory cues, on a
        // pad Engine DJ's import would not have given that memory cue.
        EngineMemoryOrHotCue,
        // Both sides have something the other lacks, and only a clock
        // could say which edit came last.
        BothChanged,
        // The two sides do not agree on a tempo (or have none), so half a
        // beat could not be used, and the fallback decided something.
        TempoUnsure,
        // Two catalogs propose different cues for a third
        // (domain::CrossSourceSyncConflict, never set by SyncPlanner).
        SourcesDisagree,
        // Not a choice: the one reason a plan with a direction carries.
        // rekordbox's export put a cue at 0:00 on a pad where Engine holds
        // a real one (domain::startCuesOverEngine), and the plan writes
        // Engine's cues onto rekordbox over it, checked. reasonText is
        // describeStartCuesOverEngine's.
        StartCueOverEngine,
        // Not a choice either: the other side holds nothing of a kind on a
        // pad where Engine holds one, and nothing there Engine lacks
        // (domain::engineCuesOverEmptyPads). Engine's goes onto it,
        // checked. reasonText is describeEngineCuesOverEmptyPads's.
        EngineOverEmptyPad,
        // Engine's loop N and the other side's loop M (M != N) may be one
        // loop that changed place, or two loops (#516): the other side's
        // pad N holds a hot cue, so Engine's loop would have gone onto
        // another pad, and the other side's loop M is the one Engine has
        // no loop for. Nothing says which: replace the loop on pad M with
        // Engine's (cuesIfAWins or cuesIfBWins, whichever writes the other
        // side), replace Engine's loop N with the loop on pad M (the one
        // that writes Engine), or keep both (cuesIfKeepBoth, onto Engine).
        LoopOnOtherPad,
        // Not a choice either: nothing is offered, nothing written (#516).
        // The last check (domain::applyLastCheck) found that every write
        // the plan had would lose a loop or a cue, or say nothing of it; or
        // a side holds the same loop on two pads (domain::sameLoopHoldOut,
        // round 5). reasonText says which, and what the DJ can do.
        LoopsHeldOut,
    };

    Kind kind = Kind::NoCues;
    SyncMatch match;
    Direction direction = Direction::None;
    std::vector<CuePoint> cuesToApply;  // the source side's cues, when direction != None
    // cuesToApply once the DJ picked this plan's source over another one's
    // (CrossSourceConflictDetector): the same cues, and the source's names
    // and colours go over the target's (#549). Empty with nothing to apply.
    std::vector<CuePoint> cuesIfPicked;

    // A choice for the DJ. direction is None and cuesToApply empty: a
    // caller that cannot ask writes nothing. The two lists are what each
    // choice would write, memory cue rules included.
    bool needsChoice = false;
    std::vector<CuePoint> cuesIfAWins;  // written onto B
    std::vector<CuePoint> cuesIfBWins;  // written onto A
    Reason reason = Reason::None;
    // One line for a DJ, set with reason: "Pad 3: rekordbox 1:07.751,
    // Engine 0:30.251". No dashes (the UI's rule), positions as m:ss.mmm.
    std::string reasonText;

    // The position tolerance this pair was compared with (half a beat, or
    // the fallback), for anything counting the plan's cues afterwards.
    double positionToleranceMs = CueFallbackToleranceMs;

    // Memory cues and loops of the non-Engine side that no Engine pad was
    // free for (domain::translateCuesForEngine). Never written onto
    // Engine, never counted as missing there. Set whenever one side is
    // Engine, whatever the direction, so the page and the CLI can say so
    // (describeCuesLeftOut).
    std::vector<CuePoint> cuesLeftOut;

    // Engine's loops no pad of the other side was free for (#516): the
    // other side's pad N holds a hot cue, so Engine's loop N goes onto the
    // first pad free in every library (domain::firstFreePad), and there was
    // none. Never written onto the other side, never taken off Engine:
    // every write onto Engine keeps them. padNote says what to clear.
    std::vector<CuePoint> engineLoopsLeftOut;
    // What happens to Engine's loops on the other side's pads, one line
    // per track for the Sync page's row (#516): "Pad 1 loop goes onto pad
    // 3 in rekordbox: pad 1 holds a hot cue there.", or why one was not
    // copied and what to clear. Empty for none.
    std::string padNote;
    // Pads of the non-Engine side that hold a hot cue and a loop at once
    // (#516), which a player shows only one of. Sync writes nothing for
    // them; the page counts the tracks in one line per run.
    int padPairs = 0;

    // Reason::LoopOnOtherPad: the third way out, keeping both loops. What
    // it writes onto Engine (direction keepBothDirection): Engine's own
    // cues and the other side's loop on its own pad M. The next Sync puts
    // Engine's loop N on the other side's first free pad.
    std::vector<CuePoint> cuesIfKeepBoth;
    Direction keepBothDirection = Direction::None;
    // The buttons of a LoopOnOtherPad choice: choosing A, choosing B,
    // keeping both. Empty for every other choice ("Use These Cues").
    std::string choiceLabelA;
    std::string choiceLabelB;
    std::string keepBothLabel;

    // A choice's answers that may be picked: the last check takes away an
    // answer that would lose a loop or a cue (domain::applyLastCheck), and
    // its list is then empty. Both false for Reason::LoopsHeldOut.
    bool offersA = true;
    bool offersB = true;
    // Which of the last check's rules a write broke, for a log and the
    // tests; never shown. Empty when every write passed.
    std::string lastCheck;
};

// cuesToApply without the target's own cues in the first second, which
// only stay (domain::withStartCuesOf): what a row, a summary and the log
// say is copied.
std::vector<CuePoint> copiedCuesOf(const SyncPlan &plan);

// "rekordbox's export put a cue at 0:00 on pad 3 over the cue Engine has
// at 1:07.751; Engine's goes back", or empty for none. Both cue planners
// say the case in these words.
std::string describeStartCuesOverEngine(const std::vector<StartCueOverEngine> &over);

// "rekordbox has nothing on pad 1; Engine's cue at 0:30.251 goes back",
// "rekordbox has no cue on pad 1; Engine's cue at 0:30.251 goes back",
// pads joined by "; ", or empty for none. Both cue planners say the case
// in these words; `label` names the other side ("OneLibrary" on Sync Cue
// Points, catalogDisplayName).
std::string describeEngineCuesOverEmptyPads(const std::vector<EngineCuesOverEmptyPad> &over,
                                            const std::string &label = "rekordbox");

// "2 cues stay off Engine: its eight pads are full (1:02.000, 3:10.500)",
// or empty for none.
std::string describeCuesLeftOut(const std::vector<CuePoint> &cuesLeftOut, const std::string &said = {});

// The same cues the way the planner compares them: the same pads, each a
// cue or a loop alike, the same memory cues and loops, positions and loop
// ends within `toleranceMs` (domain::sameCuePlace).
bool sameCuesForSync(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b, double toleranceMs);

// #516: Engine holds a hot cue and a loop on one pad (a player of the
// other formats shows one per pad, so Sync reads such a loop under the
// pad it has, or gets, on the other side).
bool engineHoldsLoopBesideHotCue(const Track &engine);

// sameCuesForSync between a track of rekordbox or OneLibrary and Engine's,
// with Engine's loops beside its own hot cues read as Sync reads them: a
// loop Sync put onto another pad is the same cues. Every other track is
// plain sameCuesForSync at half a beat of their tempo.
bool sameCuesForSyncWithEngine(const Track &other, const Track &engine);

// How two sets of hot cues differ pad by pad, in the words a Sync choice
// uses ("Pad 3: rekordbox 1:07.751, Engine 0:30.251", "Pad 2 is 300 ms
// apart (more than half a beat at 120 BPM): ..."), A named first. Empty
// when they do not differ. Memory cues in either list are ignored.
std::string describePadDifference(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b,
                                  const std::string &labelA, const std::string &labelB,
                                  const CueTolerance &tolerance);

// A cue position the way reasons spell it: m:ss.mmm.
std::string formatCuePosition(double positionMs);

// Whether a catalog still holds the cues a plan read from it: the same
// cues, each its kind, pad and shape, at positions (and loop ends)
// within `withinMs`; colours and labels aside. With `positions` false only
// the cues themselves are compared, for a row whose positions were read
// at a rate the catalog does not record (Track::cueRateUnverified). A
// write that finds otherwise writes nothing: something has written the
// row since it was read, and what it would put back is out of date.
bool sameCuesAsRead(const std::vector<CuePoint> &asRead, const std::vector<CuePoint> &now, double withinMs,
                    bool positions = true);

// "rekordbox", "Engine DJ", "OneLibrary": a Track::format the way reasons
// name it.
std::string catalogDisplayName(const std::string &format);

// Matches tracks across two catalog scans. See domain::matchTracks() for
// the actual signal priority (exact file path first -- the same physical
// file on the same stick, format-agnostic and by far the most reliable
// signal available -- falling back to title+artist/filename + duration
// tolerance only when a file path is missing on one side, e.g. a broken
// row).
class TrackMatcher
{
public:
    // `files`: see StickFiles (track_matching.hpp).
    static std::vector<SyncMatch> match(const std::vector<Track> &tracksA, const std::vector<Track> &tracksB,
                                        const StickFiles *files = nullptr);
};

// Decides what should happen to one matched pair's cues. mtimeA/mtimeB
// are the last-modified times of each side's underlying data file. They
// decide nothing (see SyncPlan): the callers still pass them, and a page
// may show them, but no plan's direction depends on a clock.
//
// Positions are compared within half a beat of the tempo both sides agree
// on (domain/cue_tolerance.hpp), else within the fallback, and then any
// pair that half a beat might have matched is a choice
// (SyncPlan::Reason::TempoUnsure).
//
// With an Engine side, the other side is compared with Engine the way
// Engine DJ's own rekordbox import maps cues (domain/engine_cue_translation.hpp):
// memory cues are hot cues on free pads there, memory loops saved loops,
// and an Engine hot cue at a memory cue's position is that memory cue.
//
// Two kinds of cue never make a pair inconsistent. A cue the preference
// "Ignore cues at 0:00" ignores (domain::isJunkCue) is left out of every
// comparison and never copied, and stays where it is when the other
// side's cues are written onto its track. Only where that write has a real
// cue for its pad is it compared after all, and the DJ asked. And a memory cue no
// Engine pad is free for, or that Engine cannot hold as its main cue
// (domain::engineCanHoldMemoryCue), is never something Engine lacks.
// Either way a sync comes back clean after one save; before this, a
// stray memory cue at 0:00 was offered to Engine again on every sync,
// the write having stored nothing.
//
// One cue at 0:00 is more than left out: rekordbox's hot cue on a pad
// where Engine holds a real cue (domain::startCuesOverEngine). That pad is
// read as holding Engine's cue on rekordbox's side too, so it is never a
// difference and never a choice, and when nothing else differs the plan
// writes Engine's cues onto rekordbox over the 0:00 cue
// (Reason::StartCueOverEngine). With the preference off it is a cue like
// any other.
//
// And an empty pad on the other side never beats an Engine cue
// (domain::engineCuesOverEmptyPads, 2026-10-10): where that side holds
// nothing of a kind on a pad Engine holds one on, and nothing there
// Engine lacks, the pad is read as holding Engine's there too. It is not
// a choice ("Pad 3: rekordbox empty, Engine 1:07.751" was one); when
// nothing else differs the plan writes Engine's cues onto that side
// (Reason::EngineOverEmptyPad). A plan that already writes Engine's cues
// there keeps its own reason; a real difference elsewhere stays a choice,
// both of whose writes keep Engine's cue on the pad. A loop on one side
// and a cue on the other, each alone on the pad, is still a choice.
class SyncPlanner
{
public:
    static SyncPlan plan(const SyncMatch &match, std::chrono::system_clock::time_point mtimeA,
                          std::chrono::system_clock::time_point mtimeB);
};

// `cues`, to be written onto a track holding `existing`, each that is one
// of those cues a rounding away (same pad, under 2 ms) at the place it is
// stored at: Engine's samples against rekordbox's whole milliseconds. The
// nearest pair first, each cue taken once. Farther apart the winner's
// place is written, though Sync counts the two as one cue: one side may be
// wrong (MP3 cue offsets), and a memory cue's neighbour may be nearer.
std::vector<CuePoint> keepExistingPlaces(std::vector<CuePoint> cues, const std::vector<CuePoint> &existing,
                                         double toleranceMs = CueFallbackToleranceMs);

// What putting `written` on a track that currently has `current` does to
// its cues, counted the way a DJ reads it. A cue already on the track at
// the same place -- and, for a hot cue, on the same pad -- is kept; one
// that is not is gained; one of the track's own that `written` leaves out
// is dropped. Positions compare within `toleranceMs`: pass the plan's
// positionToleranceMs, so a cue that drifted by a cross-format rounding
// is kept here too.
//
// Exists for the Sync Cue Points page. "Copy 4 hot cues" onto a track that
// already has one of those four reads as four new cues when it is three,
// and a pad that moved reads as nothing lost when one was.
struct CueChange
{
    int gainedHot = 0;
    int keptHot = 0;
    int droppedHot = 0;
    int gainedMemory = 0;
    int keptMemory = 0;
    int droppedMemory = 0;
};

CueChange describeCueChange(const std::vector<CuePoint> &current, const std::vector<CuePoint> &written,
                            double toleranceMs = CueFallbackToleranceMs);

}  // namespace seabass::domain
