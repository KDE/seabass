// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "domain/cue_tolerance.hpp"
#include "domain/track.hpp"

namespace seabass::domain
{

// One rule for deciding whose copy of an authored field survives, used
// in both directions: reading a stick into the metadata store, and
// putting the store back on a stick.
//
// It replaces the pair of radio buttons those two pages used to ask
// ("take the stick's version" / "keep what is stored"), and the reason
// is that the question was unanswerable. A run covers 1500 tracks; the
// stick is newer for some of them and the store is newer for others,
// and one answer applied to all of them is wrong for half. Worse, the
// only honest way to choose was to know which copy held more work,
// which is exactly what the machine can see and the person cannot.
//
// Three steps, in order:
//
//   1. Content beats emptiness. A field one side does not have is not a
//      conflict, it is a blank, and a blank is always filled. Nothing
//      here ever replaces a value with nothing.
//   2. More cues beats fewer. A cue set is a body of work rather than a
//      single value: trading four cues for one is a loss however recent
//      the one is. Only decides when the two sets actually differ.
//   3. Otherwise the later modification time wins.
//
// Modification times are seconds since the epoch, 0 meaning "unknown".
// Where they do not tell which side is later (orderKnown()), nothing here
// takes the incoming value: a coin toss that rewrites data on every run is
// worse than one that leaves it alone. weigh() says that it is one, for the
// person to decide (#658). A play count is the exception: it only goes up,
// so the higher one is the later one.

// Whether two times tell which of two copies was changed later. Not when one
// is unknown (a player without a clock wrote it), nor when they can be of one
// file nobody touched: the XDJ-RX2 saves a cue to the analysis files alone, and
// the date of the library stays.
bool orderKnown(std::int64_t a, std::int64_t b);

struct Weighed
{
    bool takes = false;   // the incoming value goes in, once it is agreed to where unsure
    bool unsure = false;  // only the order would decide, and it is not known
};

// `takes(incomingModifiedAt, existingModifiedAt)`: one of the rules below.
template<typename Rule>
Weighed weigh(std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt, const Rule &takes)
{
    if (orderKnown(incomingModifiedAt, existingModifiedAt)) {
        return {takes(incomingModifiedAt, existingModifiedAt), false};
    }
    // As if it were the later one, and the earlier one.
    constexpr std::int64_t Earlier = 1'000'000;
    constexpr std::int64_t Later = 2'000'000;
    const bool ifLater = takes(Later, Earlier);
    return {ifLater, ifLater && !takes(incomingModifiedAt, existingModifiedAt)};
}

// True when `incoming` should replace `existing` for a field that is
// either present or absent: a rating, a comment, a play count.
//
// `valuesDiffer` is the caller's own comparison, because what counts as
// a difference is field-specific and this must not guess: a rating is an
// int, a comment is text, and neither wants the other's rule.
bool takeIncomingField(bool incomingHasContent, bool existingHasContent, bool valuesDiffer,
                        std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt);

// The same three steps for a cue set, with step 2 in play. Returns false
// when the two sets are equal: there is nothing to write and rewriting
// them would only churn the file.
//
// Equal is domain::cueSetsEqual within `toleranceMs`: pass
// cueToleranceMsFor() of the two copies' tempos. A loop is never equal to
// a cue, nor to a loop with another out point, so a loop on one side is a
// difference to weigh rather than a match that keeps the other side's cue.
bool takeIncomingCues(const std::vector<CuePoint> &incoming, const std::vector<CuePoint> &existing,
                       std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt,
                       double toleranceMs = CueFallbackToleranceMs);

// Whether each of `cues` has one of its own in `in`: kind, pad and place.
bool everyCueIn(const std::vector<CuePoint> &cues, const std::vector<CuePoint> &in, double toleranceMs);

// The cues of `before` that have no copy in `after`. Closer than the merge rule
// looks, which takes a cue moved by less than half a beat for the same one:
// that is right for whether to write, but here the old place is gone.
std::vector<CuePoint> cuesGoneFrom(const std::vector<CuePoint> &before, const std::vector<CuePoint> &after, double toleranceMs);
// And those that have one, but not with the name they had: a name is typed by
// the DJ. Not one Engine gave, nor a colour.
std::vector<CuePoint> cuesLosingTheirName(const std::vector<CuePoint> &before, const std::vector<CuePoint> &after, double toleranceMs);

// A file's cues, strays left out, as a backup keeps them: `cues` go to every
// library, `engine` to Engine alone.
struct CueSplit
{
    std::vector<CuePoint> cues;
    std::vector<CuePoint> engine;
};

// What rekordbox or the backup's `storedCues` have is in `cues`, and so is
// every cue nothing is known about: unsure never costs rekordbox a pad. For
// Engine alone are those `storedEngine` has already, and, where rekordbox's
// cues could be read, a memory cue (Engine's main cue, which Sync does not
// take to rekordbox either) and a new pad at one of rekordbox's memory cues
// (Engine's copy of it). So is an Engine pad that rekordbox has elsewhere
// (#282), which the file's own list (Track::cues) does not show.
CueSplit splitCues(const Track &track, const std::vector<CuePoint> &storedCues, const std::vector<CuePoint> &storedEngine);

// Whether a backup takes `incoming`, the stick's cues for Engine alone.
bool backupTakesEngineCues(const Track &track, const std::vector<CuePoint> &incoming, const std::vector<CuePoint> &stored,
                           std::int64_t incomingModifiedAt, std::int64_t storedModifiedAt, double toleranceMs);

// A loop and a plain cue at its start, on one pad: one cue, of which the
// loop is the whole (Create Engine Library once wrote loops as plain pads).
bool loopAndItsStart(const CuePoint &a, const CuePoint &b, double toleranceMs);

// What Engine gets of a backup: `cues`, with `engineCues` on the pads they
// leave free, and its own main cue, where known, for the memory cues.
std::vector<CuePoint> withEngineCues(std::vector<CuePoint> cues, const std::vector<CuePoint> &engineCues);

// takeIncomingCues() for a backup of a stick track, `incoming` its cues.
// Where one of its libraries has cues that could not be read (#263) they
// may be a part of them: then they are taken only when they have every cue
// of `stored` and more. As the first ones only where rekordbox's libraries
// could be read: Engine holds no more than a part of those. This and
// backupTakesEngineCues() never take a list with a cue placed at a guessed
// sample rate (#433): the store could not say that it is one.
bool backupTakesCues(const Track &track, const std::vector<CuePoint> &incoming, const std::vector<CuePoint> &stored,
                     std::int64_t incomingModifiedAt, std::int64_t storedModifiedAt, double toleranceMs);

// Whether the cues in a track's analysis files (Track::analysisFile) may have
// been set after its library was last written.
using CuesMayBeLater = std::function<bool(const std::string &analysisFile)>;

// The date to weigh `incoming`, a stick track's cues, with: the library's, or
// 0, not known, where rekordbox's analysis files may be later. A player like
// the XDJ-RX2 saves a cue to those alone, and the library's date then says that
// the backup is newer (#658). Never that the stick is: a player may write them
// when it only loads the track. They are asked for only where that date alone
// would keep the cues out.
std::int64_t cuesChangedAt(const Track &track, const std::vector<CuePoint> &incoming, const std::vector<CuePoint> &stored,
                           std::int64_t libraryModifiedAt, std::int64_t storedModifiedAt, double toleranceMs,
                           const CuesMayBeLater &mayBeLater);

// Convenience wrappers so call sites read as the rule rather than as
// three bools in the right order.
bool takeIncomingRating(const std::optional<int> &incoming, const std::optional<int> &existing,
                         std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt);
bool takeIncomingComment(const std::string &incoming, const std::string &existing,
                          std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt);
bool takeIncomingPlayCount(const std::optional<int> &incoming, const std::optional<int> &existing,
                            std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt);

// When two genres are one (#368 Q2): application::sameGenre, which the
// domain is handed rather than including. Unset means exact spelling.
using GenreSame = std::function<bool(std::string_view, std::string_view)>;

// The rule for a genre, with `same` deciding what differs: a stick that
// reads none never erases a stored genre, and two spellings of one genre
// are no difference, so the stored spelling stays.
bool takeIncomingGenre(const std::string &incoming, const std::string &existing, std::int64_t incomingModifiedAt,
                       std::int64_t existingModifiedAt, const GenreSame &same);

// The genre a backup of `stick` keeps (#368): Engine's own where its row has
// one, else the folded one, "" for none. Nothing where a genre could not be
// read: unknown is never taken for none.
std::optional<std::string> genreForBackup(const Track &stick);

// The rule as a sentence, for the help popups on both pages. Kept next
// to the code that implements it so the two cannot drift: a help text
// describing a policy the program no longer follows is worse than none.
std::string mergeRuleExplanation();

}  // namespace seabass::domain
