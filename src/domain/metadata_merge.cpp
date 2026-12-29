// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/clock_shift.hpp"
#include "domain/metadata_merge.hpp"

#include <algorithm>

#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"

#include "domain/track_matching.hpp"
#include "domain/unread_cues.hpp"

namespace seabass::domain
{

namespace
{

// Step 3, shared by both entry points.
bool incomingIsLater(std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt)
{
    return orderKnown(incomingModifiedAt, existingModifiedAt) && incomingModifiedAt > existingModifiedAt;
}

}  // namespace

bool orderKnown(std::int64_t a, std::int64_t b)
{
    return a > 0 && b > 0 && !canBeClockShift(a - b);
}

bool takeIncomingField(bool incomingHasContent, bool existingHasContent, bool valuesDiffer,
                        std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt)
{
    // Never replace a value with nothing. This is the one step that is
    // not a preference but a guarantee: a catalog that failed to read a
    // comment reports an empty one, and a rule without this line would
    // let a failed read erase the comment it failed to read.
    if (!incomingHasContent) {
        return false;
    }
    if (!existingHasContent) {
        return true;
    }
    if (!valuesDiffer) {
        return false;
    }
    return incomingIsLater(incomingModifiedAt, existingModifiedAt);
}

bool takeIncomingCues(const std::vector<CuePoint> &incoming, const std::vector<CuePoint> &existing,
                       std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt, double toleranceMs)
{
    if (incoming.empty()) {
        return false;
    }
    if (existing.empty()) {
        return true;
    }
    // cueSetsEqual, not operator==: it ignores ordering and allows the
    // drift a cross-format conversion introduces, so two
    // spellings of one cue set do not read as a conflict and get
    // rewritten on every single run. Loop-aware: a loop that read as the
    // cue at its start made this return false, and the loop never reached
    // the store (or, restored, the stick).
    if (cueSetsEqual(incoming, existing, toleranceMs)) {
        return false;
    }
    if (incoming.size() != existing.size()) {
        return incoming.size() > existing.size();
    }
    return incomingIsLater(incomingModifiedAt, existingModifiedAt);
}

bool everyCueIn(const std::vector<CuePoint> &cues, const std::vector<CuePoint> &in, double toleranceMs)
{
    std::vector<bool> used(in.size(), false);
    return std::all_of(cues.begin(), cues.end(), [&](const CuePoint &cue) {
        for (std::size_t i = 0; i < in.size(); ++i) {
            const CuePoint &other = in[i];
            if (!used[i] && other.kind == cue.kind
                && (cue.kind != CuePoint::Kind::Hot || other.hotCueNumber == cue.hotCueNumber)
                && sameCuePlace(other, cue, toleranceMs)) {
                used[i] = true;
                return true;
            }
        }
        return false;
    });
}

std::vector<CuePoint> cuesGoneFrom(const std::vector<CuePoint> &before, const std::vector<CuePoint> &after, double toleranceMs)
{
    const double closeMs = std::min(toleranceMs, CueFallbackToleranceMs);
    std::vector<CuePoint> gone = before;
    std::erase_if(gone, [&](const CuePoint &cue) { return everyCueIn({cue}, after, closeMs); });
    return gone;
}

std::vector<CuePoint> cuesLosingTheirName(const std::vector<CuePoint> &before, const std::vector<CuePoint> &after, double toleranceMs)
{
    const double closeMs = std::min(toleranceMs, CueFallbackToleranceMs);
    std::vector<CuePoint> losing = before;
    std::erase_if(losing, [&](const CuePoint &cue) {
        const std::string name = withoutTrailingNuls(cue.comment);
        if (name.empty() || isEngineDefaultCueName(cue)) {
            return true;
        }
        bool there = false;
        for (const CuePoint &other : after) {
            if (everyCueIn({cue}, {other}, closeMs)) {
                there = true;
                if (withoutTrailingNuls(other.comment) == name) {
                    return true;
                }
            }
        }
        return !there;  // gone itself
    });
    return losing;
}

namespace
{

bool anyRowHas(const std::vector<CatalogRowRef> &rows, bool engine, const CuePoint &cue, CuePoint::Kind kind, double toleranceMs)
{
    return std::any_of(rows.begin(), rows.end(), [&](const CatalogRowRef &row) {
        return (row.format == "engine") == engine
            && std::any_of(row.cues.begin(), row.cues.end(), [&](const CuePoint &other) {
                   return other.kind == kind && sameCuePlace(other, cue, toleranceMs);
               });
    });
}

}  // namespace

CueSplit splitCues(const Track &track, const std::vector<CuePoint> &storedCues, const std::vector<CuePoint> &storedEngine)
{
    const auto &rows = track.catalogRows;
    const double toleranceMs = cueToleranceMsFor(track.bpm, track.bpm);
    // A library that shows no cues at all may have lost them.
    bool rekordboxRead = false;
    bool unreadable = false;
    for (const CatalogRowRef &row : rows) {
        if (row.format != "engine") {
            rekordboxRead = rekordboxRead || !row.cues.empty();
            unreadable = unreadable || row.cuesDamaged;
        }
    }
    const auto enginesAlone = [&](const CuePoint &cue) {
        if (anyRowHas(rows, false, cue, cue.kind, toleranceMs) || everyCueIn({cue}, storedCues, toleranceMs)
            || !anyRowHas(rows, true, cue, cue.kind, toleranceMs)) {
            return false;
        }
        if (everyCueIn({cue}, storedEngine, toleranceMs)) {
            return true;
        }
        if (!rekordboxRead || unreadable) {
            return false;
        }
        // A pad the backup has elsewhere, or here under another number, may
        // be rekordbox's, moved since. A copy is at its memory cue; a pad
        // half a beat off is a player's.
        return cue.kind != CuePoint::Kind::Hot
            || (std::none_of(storedCues.begin(), storedCues.end(),
                             [&](const CuePoint &other) {
                                 return other.kind == cue.kind
                                     && (other.hotCueNumber == cue.hotCueNumber || sameCuePlace(other, cue, toleranceMs));
                             })
                && anyRowHas(rows, false, cue, CuePoint::Kind::Memory, std::min(toleranceMs, CueFallbackToleranceMs)));
    };
    CueSplit split;
    for (const CuePoint &cue : withoutJunkCues(track.cues)) {
        (enginesAlone(cue) ? split.engine : split.cues).push_back(cue);
    }
    for (const CatalogRowRef &row : rows) {
        if (row.format != "engine") {
            continue;
        }
        for (const CuePoint &cue : withoutJunkCues(row.cues)) {
            const bool padTaken = cue.kind == CuePoint::Kind::Hot
                && std::any_of(split.cues.begin(), split.cues.end(), [&](const CuePoint &other) {
                       return other.kind == cue.kind && other.hotCueNumber == cue.hotCueNumber;
                   });
            if (padTaken && !everyCueIn({cue}, split.cues, toleranceMs) && !everyCueIn({cue}, split.engine, toleranceMs)) {
                split.engine.push_back(cue);
            }
        }
    }
    return split;
}

bool backupTakesEngineCues(const Track &track, const std::vector<CuePoint> &incoming, const std::vector<CuePoint> &stored,
                           std::int64_t incomingModifiedAt, std::int64_t storedModifiedAt, double toleranceMs)
{
    return !track.cuesDamaged
        && !anyCueAtAGuess(incoming)
        && std::none_of(track.catalogRows.begin(), track.catalogRows.end(), [](const CatalogRowRef &row) { return row.cuesDamaged; })
        && takeIncomingCues(incoming, stored, incomingModifiedAt, storedModifiedAt, toleranceMs);
}

bool loopAndItsStart(const CuePoint &a, const CuePoint &b, double toleranceMs)
{
    CuePoint start = a;
    start.isLoop = b.isLoop;
    start.loopEndMs = b.loopEndMs;
    return a.isLoop != b.isLoop && a.kind == CuePoint::Kind::Hot && b.kind == a.kind && a.hotCueNumber == b.hotCueNumber
        && sameCuePlace(start, b, toleranceMs);
}

std::vector<CuePoint> withEngineCues(std::vector<CuePoint> cues, const std::vector<CuePoint> &engineCues)
{
    if (std::any_of(engineCues.begin(), engineCues.end(), [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Memory; })) {
        std::erase_if(cues, [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Memory; });
    }
    const std::size_t shared = cues.size();
    for (const CuePoint &cue : engineCues) {
        const auto asLoop = std::find_if(cues.begin(), cues.begin() + static_cast<std::ptrdiff_t>(shared),
                                         [&](const CuePoint &other) { return loopAndItsStart(cue, other, CueFallbackToleranceMs); });
        if (asLoop != cues.begin() + static_cast<std::ptrdiff_t>(shared)) {
            if (cue.isLoop && std::none_of(cues.begin(), cues.end(), [&](const CuePoint &other) {
                    return other.isLoop && other.kind == cue.kind && other.hotCueNumber == cue.hotCueNumber;
                })) {
                *asLoop = cue;
            }
            continue;
        }
        // Engine keeps a cue and a loop of one number apart.
        if (cue.kind == CuePoint::Kind::Memory
            || std::none_of(cues.begin(), cues.begin() + static_cast<std::ptrdiff_t>(shared), [&](const CuePoint &other) {
                   return other.kind == cue.kind && other.hotCueNumber == cue.hotCueNumber && other.isLoop == cue.isLoop;
               })) {
            cues.push_back(cue);
        }
    }
    return cues;
}

bool backupTakesCues(const Track &track, const std::vector<CuePoint> &incoming, const std::vector<CuePoint> &stored,
                     std::int64_t incomingModifiedAt, std::int64_t storedModifiedAt, double toleranceMs)
{
    if (anyCueAtAGuess(incoming) || !takeIncomingCues(incoming, stored, incomingModifiedAt, storedModifiedAt, toleranceMs)) {
        return false;
    }
    if (!track.cuesDamaged) {
        return true;
    }
    // Strays an older build stored are no cues to keep.
    const std::vector<CuePoint> keep = withoutJunkCues(stored);
    if (keep.empty()) {
        return !rekordboxCuesUnread(track);
    }
    return everyCueIn(keep, incoming, toleranceMs);
}

std::int64_t cuesChangedAt(const Track &track, const std::vector<CuePoint> &incoming, const std::vector<CuePoint> &stored,
                           std::int64_t libraryModifiedAt, std::int64_t storedModifiedAt, double toleranceMs,
                           const CuesMayBeLater &mayBeLater)
{
    if (!mayBeLater || !orderKnown(libraryModifiedAt, storedModifiedAt) || libraryModifiedAt > storedModifiedAt) {
        return libraryModifiedAt;
    }
    // The same cues, or more on one side: the order decides nothing.
    if (!weigh(0, storedModifiedAt, [&](std::int64_t now, std::int64_t then) {
             return backupTakesCues(track, incoming, stored, now, then, toleranceMs);
         }).unsure) {
        return libraryModifiedAt;
    }
    if (track.catalogRows.empty()) {
        const bool later = track.format == "rekordbox" && !track.analysisFile.empty() && mayBeLater(track.analysisFile);
        return later ? 0 : libraryModifiedAt;
    }
    // Not where rekordbox has what the backup has: then the other cues are
    // another library's.
    const bool later = std::any_of(track.catalogRows.begin(), track.catalogRows.end(), [&](const CatalogRowRef &row) {
        return row.format == "rekordbox" && !row.analysisFile.empty()
            && !cueSetsEqual(withoutJunkCues(row.cues), withoutJunkCues(stored), toleranceMs) && mayBeLater(row.analysisFile);
    });
    return later ? 0 : libraryModifiedAt;
}

bool takeIncomingRating(const std::optional<int> &incoming, const std::optional<int> &existing,
                         std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt)
{
    // has_value(), not a non-zero test: a track rated zero stars is
    // rated, and the store keeps that apart from unrated on purpose.
    return takeIncomingField(incoming.has_value(), existing.has_value(),
                              incoming.has_value() && existing.has_value() && *incoming != *existing,
                              incomingModifiedAt, existingModifiedAt);
}

bool takeIncomingComment(const std::string &incoming, const std::string &existing,
                          std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt)
{
    return takeIncomingField(!incoming.empty(), !existing.empty(), incoming != existing, incomingModifiedAt,
                              existingModifiedAt);
}

bool takeIncomingPlayCount(const std::optional<int> &incoming, const std::optional<int> &existing,
                            std::int64_t incomingModifiedAt, std::int64_t existingModifiedAt)
{
    if (incoming && existing && !orderKnown(incomingModifiedAt, existingModifiedAt)) {
        return *incoming > *existing;
    }
    return takeIncomingField(incoming.has_value(), existing.has_value(),
                              incoming.has_value() && existing.has_value() && *incoming != *existing,
                              incomingModifiedAt, existingModifiedAt);
}

bool takeIncomingGenre(const std::string &incoming, const std::string &existing, std::int64_t incomingModifiedAt,
                       std::int64_t existingModifiedAt, const GenreSame &same)
{
    const bool differ = same ? !same(incoming, existing) : incoming != existing;
    return takeIncomingField(!incoming.empty(), !existing.empty(), differ, incomingModifiedAt, existingModifiedAt);
}

std::optional<std::string> genreForBackup(const Track &stick)
{
    if (stick.genreUnread) {
        return std::nullopt;
    }
    for (const CatalogRowRef &row : stick.catalogRows) {
        if (row.format == "engine" && !row.genre.empty()) {
            return row.genre;
        }
    }
    return stick.genre;
}

std::string mergeRuleExplanation()
{
    return "## When both copies have something\n\n"
           "Seabass does not ask you to choose a side for a whole run, because the answer differs "
           "track by track. It applies one rule, in this order:\n\n"
           "- **A blank is always filled.** A field only one copy has is not a disagreement. Nothing "
           "here ever replaces a value with an empty one, so a catalog that failed to read a comment "
           "cannot erase it.\n"
           "- **More cues wins.** When two cue sets genuinely differ, the larger one is kept. A cue set "
           "is a body of work, and trading four cues for one is a loss however recent the one is.\n"
           "- **Otherwise the more recent edit wins**, comparing when the stick's catalogs were last "
           "written against when this entry was last stored.\n\n"
           "Some players have no clock, or save a cue without a new date on the library. Where the dates "
           "do not tell which copy is newer, the track says so and Select All leaves it: you decide by "
           "ticking it.";
}

}  // namespace seabass::domain
