// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "application/ports/beat_grid_writer.hpp"
#include "domain/track.hpp"

// Analyse again gives a track a new beat grid. Cues and loops the DJ put
// on a beat of the old grid belong to that beat, not to the millisecond,
// so they can follow the grid to that beat, wherever the new grid counts
// it from. Never
// without the person's word: this plans what would move, and the caller
// moves only what the person agreed to.
namespace seabass::application
{

// A cue point this close to a beat follows it to a new grid. It is also how
// much further from a beat another grid may leave one (gridOverCues()).
inline constexpr double CueOnBeatToleranceMs = 5.0;
// How far beside its beat a cue point still counts as on it.
inline constexpr double CueCountsAsOnBeatMs = 20.0;
// A move shorter than this is no move: the cue is left alone.
inline constexpr double CueMoveMinimumMs = 1.0;

// One cue (or loop) that would move, as the review shows it.
struct CueGridMove
{
    // Its place in the cue list the plan was made from.
    std::size_t cueIndex = 0;
    domain::CuePoint::Kind kind = domain::CuePoint::Kind::Memory;
    int hotCueNumber = 0;
    bool isLoop = false;
    std::string color;
    std::string comment;
    double oldMs = 0.0;
    double newMs = 0.0;
    // The beat the cue is on, counted from the old grid's first (0), and
    // the same beat as the new grid counts it, from its own first: not
    // the same number when the grids start on different beats (#247).
    std::size_t beat = 0;
    std::size_t newBeat = 0;
    // A loop's end, before and after; its beat of the old grid whenever
    // the end was on
    // one (and then it follows that beat, even when the start was held at
    // the track's start), none when it moves by the start's amount.
    double oldEndMs = 0.0;
    double newEndMs = 0.0;
    std::optional<std::size_t> endBeat;
    // The start, or the loop's end, is a little off its beat and stays: the
    // new grid has a beat as near to it as its own is now.
    bool startStays = false;
    bool endStays = false;
};

struct CueGridPlan
{
    enum class Verdict {
        // The old grid has fewer than two beats: nothing can be on it.
        NoOldGrid,
        // No cue would move (none on a beat, or none by a millisecond).
        NothingMoves,
        // `moves` would move.
        Moves,
        // A cue on a beat of the old grid has no beat within a quarter of
        // a beat in the new one, the grids' numbering lined up (another
        // tempo, a grid part of a beat out, one drifting from the other, a
        // shorter grid): the beats cannot be told apart between these two
        // grids, so nothing moves.
        GridChangedTooMuch,
    };
    Verdict verdict = Verdict::NoOldGrid;
    std::vector<CueGridMove> moves;
    // Cues not on a beat of the old grid: they stay where they are.
    int offBeat = 0;
    // Cues on a beat whose move would be under CueMoveMinimumMs.
    int alreadyThere = 0;
    // Those cues, as the move they would make: not made, and kept only so
    // that two plans of one track can be compared cue for cue. Near the
    // track's start the hold at 0 can make one library's copy of a cue a
    // move under the minimum and another's a move over it.
    std::vector<CueGridMove> stayed;
};

// What would move, from `cues` and the two grids (beat times in ms, in
// order, all on one timeline: rekordbox's, where every library's cues are
// read). Per cue:
// - on a beat when within CueCountsAsOnBeatMs of one of the old grid;
//   the nearest such beat is its beat;
// - within CueOnBeatToleranceMs of it, it follows that beat; further off,
//   only if staying would leave it further from a new beat than it is from
//   its own today, else it stays. A loop's end likewise by itself, unless
//   both ends sit as far beside their beats as each other (the two offsets
//   within CueOnBeatToleranceMs): then the start decides for both, so that
//   the loop's length does not change. A loop whose ends are on one beat
//   goes where its start goes;
// - its new place is the same beat of the new grid, the cue's offset
//   from its old beat kept. The grids need not start on the same beat:
//   what to add to a beat's number is settled once for the track, by the
//   difference most of the old beats in the stretch both grids cover
//   agree on (each saying which new beat is nearest, within a quarter of
//   a beat): at least half of them, and at least eight (#247);
// - a loop keeps its length in beats: its end follows its own beat when
//   it was on one, else moves by the start's amount;
// - trusted only when that beat is there, within a quarter of the old
//   grid's beat spacing of the old one (and so is a loop end's); one
//   untrusted cue makes the track GridChangedTooMuch and no cue moves;
// - a start that would come out before 0 lands on 0, the track's start,
//   and so does an end. The hold changes the amounts only, never which
//   beat a cue or a loop's end belongs to: a held loop whose end was on a
//   beat ends on that beat of the new grid; one whose end was not keeps
//   its length, its end moving by what the start moved. Every move in the
//   plan, and every amount the review shows and the threshold compares,
//   is the move as it is made.
CueGridPlan planCueGridMoves(const std::vector<domain::CuePoint> &cues, const std::vector<double> &oldBeats,
                             const std::vector<double> &newBeats);

// What another grid means for a track's cues, whether they lie on a beat or
// not (#236: whether that grid may go in while the cues stay). Measured at
// each cue and each loop's end: how far the beats beside it move, the one it
// is on or, on none, the one before and the one after.
enum class GridAtCues {
    // The old grid has fewer than two beats: nothing to compare.
    NoOldGrid,
    // The grids do not line up (beatOffset's rule: another tempo, a grid part
    // of a beat out), or not at one of these places. Without a cue only the
    // grids themselves are compared.
    TooDifferent,
    // No beat beside a cue moves by CueMoveMinimumMs.
    Same,
    // One does.
    Moves,
};
GridAtCues gridAtCues(const std::vector<domain::CuePoint> &cues, const std::vector<double> &oldBeats,
                      const std::vector<double> &newBeats);

// Whether rekordbox's grid may go over Engine's while Engine's cue points
// stay where they are (#414, #430).
enum class GridOverCues {
    // No cue point of Engine's grid is taken off its beat.
    GoesIn,
    // One would be off the beat.
    OffTheBeat,
    // Engine's beats are not known: unsure is left alone.
    CannotTell,
};
// Each cue point, and each loop's end, for itself. cuesGridBeats is the grid
// the cue points were set on, newBeats the grid going in: one on a beat of the
// first (within CueCountsAsOnBeatMs) would be taken off the beat where the
// second leaves it more than CueOnBeatToleranceMs further from a beat than it
// is today. One further than that from the first's beats loses nothing. Positions at or below 0 are no cue point anyone set; the player's untouched main cue is the
// caller's to leave out (withoutMainCueAt()).
GridOverCues gridOverCues(const std::vector<domain::CuePoint> &cues, const std::vector<double> &cuesGridBeats,
                          const std::vector<double> &newBeats);

// Whether copying rekordbox's cue points first would let the grid in: each
// cue point gridOverCues() objects to is a hot cue or loop on a pad where
// rekordbox has one it does not object to.
bool cueSyncLetsGridIn(const std::vector<domain::CuePoint> &cues, const std::vector<domain::CuePoint> &rekordboxCues,
                       const std::vector<double> &engineBeats, const std::vector<double> &rekordboxBeats);

// gridOverCues() for a row as it is now, read through `row`: GoesIn with no
// grid or no cue point there, CannotTell where they cannot be read, the
// reason logged. `earlierMainCueMs`: an untouched main cue seen before, for a
// row that no longer says it. `cueSyncHelps`: set with OffTheBeat.
GridOverCues gridOverRowsCues(EngineRowGridAndCues &row, const std::string &engineTrackId,
                              const std::vector<domain::CuePoint> &rekordboxCues,
                              const std::vector<domain::Beat> &rekordboxBeats,
                              std::optional<double> earlierMainCueMs = std::nullopt, bool *cueSyncHelps = nullptr);

void logGridNotCompared(const std::string &engineTrackId, const std::string &why);

// `cues` without the main cue at `mainCueMs`, one the player set by itself
// and nobody moved: no one set it to a beat.
std::vector<domain::CuePoint> withoutMainCueAt(std::vector<domain::CuePoint> cues, std::optional<double> mainCueMs);

// Where rekordbox has Engine's cues, against where `plan` writes them
// (cuesWrittenWithGrid(), #236). rekordbox's were set against its own
// grid, so they say where a cue belongs. A counterpart is a cue of the same
// pad, however far, or, without one, any cue less than `toleranceMs` away:
// rekordbox's memory cues are on pads in Engine. Within a millisecond as
// rekordbox stores places (domain::storedCueMs), a loop's end too, the two
// agree. Junk (domain::isJunkCue) that stays is no cue to the planners and
// is not looked at.
struct CounterpartsLeft
{
    // Cues at one place in both now, and no longer after the move.
    int level = 0;
    // Cues that are apart, and still would be.
    int apart = 0;
    bool none() const { return level == 0 && apart == 0; }
};
CounterpartsLeft counterpartsLeft(const std::vector<domain::CuePoint> &engineCues, const CueGridPlan &plan,
                                  double writeShiftMs, const std::vector<domain::CuePoint> &rekordboxCues,
                                  double toleranceMs);

// One move from `oldMs` to `newMs` as an amount (earlier and later
// alike), and as it is stored: rekordbox's analysis files keep whole ms,
// each position cut to the whole ms below it (storedCueMs()), so a move of 9.3 ms from
// 1000.0 to 990.7 is stored as 1000 to 990, 10 ms. The larger of the two.
double cueMoveMs(double oldMs, double newMs);

// The largest move of the plan (cueMoveMs()): of every move's start and
// of a loop's end. 0 for a plan that moves nothing.
double largestCueMoveMs(const CueGridPlan &plan);

// Whether the track's cues follow the new grid without the person being
// asked: the plan moves, and its largest move is under `thresholdMs`. One
// answer for the whole track, as its cues move all or none: a track with
// one move at or over the threshold is asked about every move. A
// threshold of 0 asks about every track.
bool cuesFollowOnTheirOwn(const CueGridPlan &plan, double thresholdMs);

// `cues` with the plan's moves made; nothing else of any cue changes. The
// plan must have been made from these cues: an index out of range throws
// std::out_of_range.
std::vector<domain::CuePoint> cuesMovedOntoNewGrid(std::vector<domain::CuePoint> cues, const CueGridPlan &plan);

// Engine's cues as a move with rekordbox's grid writes them: never before
// Engine's 0:00, which is at `writeShiftMs` on rekordbox's timeline. A main
// cue that would be there stays, as Analyse again keeps it, and so does a
// loop that would have no length left.
std::vector<domain::CuePoint> cuesWrittenWithGrid(const std::vector<domain::CuePoint> &engineCues, const CueGridPlan &plan,
                                                  double writeShiftMs);

}  // namespace seabass::application
