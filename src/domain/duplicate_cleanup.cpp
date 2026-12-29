// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/duplicate_cleanup.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "domain/duplicate_cue_shift.hpp"
#include "domain/junk_cue.hpp"
#include "domain/local_restore.hpp"
#include "domain/matching_policy.hpp"

namespace seabass::domain
{

namespace
{

// Matches sync_planning's/track_matching's own duration-tolerance
// convention: two lengths this close are "the same track", not a
// meaningfully different edit. Preferences sets the number;
// 2 s is the default it starts at.
bool durationsAgree(double a, double b)
{
    return std::abs(a - b) <= MatchingPolicy::exactMatchSeconds();
}

// Playlists, not memberships: a reader may list a track twice in one
// playlist, and that is not a reason to keep it.
size_t distinctPlaylistCount(const Track &t)
{
    std::vector<std::string> names;
    for (const auto &membership : t.playlists) {
        if (std::find(names.begin(), names.end(), membership.name) == names.end()) {
            names.push_back(membership.name);
        }
    }
    return names.size();
}

// The first rule on which `a` and `b` differ, and whether `a` is the
// better of the two by it. {Unbroken, false} when nothing tells them
// apart. Bitrate comes first when any copy in the group knows it; length
// is always compared within the matching tolerance, never exactly, so a
// length worked out to a different millisecond is not a longer copy.
//
// After the audio come rules for copies that are the same recording
// byte for byte, which is what a re-export leaves behind. Each is one
// the page can show: the copy in more playlists, then the shorter path
// (a re-export's "d01-1.mp3" next to the original "d01.mp3"), then the
// path that sorts first. None of them depends on the catalog's order.
std::pair<SurvivorRule, bool> compareCopies(const Track &a, const Track &b, bool bitrateFirst)
{
    if (bitrateFirst && a.bitrate != b.bitrate) {
        return {SurvivorRule::Bitrate, a.bitrate > b.bitrate};
    }
    if (!durationsAgree(a.durationSeconds, b.durationSeconds)) {
        return {SurvivorRule::Duration, a.durationSeconds > b.durationSeconds};
    }
    if (a.fileSizeBytes != b.fileSizeBytes) {
        return {SurvivorRule::FileSize, a.fileSizeBytes > b.fileSizeBytes};
    }
    const size_t playlistsA = distinctPlaylistCount(a);
    const size_t playlistsB = distinctPlaylistCount(b);
    if (playlistsA != playlistsB) {
        return {SurvivorRule::MorePlaylists, playlistsA > playlistsB};
    }
    if (a.filePath.size() != b.filePath.size()) {
        return {SurvivorRule::ShorterPath, a.filePath.size() < b.filePath.size()};
    }
    if (a.filePath != b.filePath) {
        return {SurvivorRule::PathOrder, a.filePath < b.filePath};
    }
    return {SurvivorRule::Unbroken, false};
}

// Index (into `tracks`) of the best track among `candidates` by
// compareCopies(), the first one listed when nothing tells two apart.
//
// One pass, so with three or more copies the winner is not always
// better than every other copy: lengths within the tolerance of their
// neighbours need not be within it of each other. The plan therefore
// asks compareCopies() about each removed copy separately (removedBy)
// rather than trusting this to have compared them.
size_t bestOf(const std::vector<Track> &tracks, const std::vector<size_t> &candidates, bool bitrateFirst)
{
    size_t best = candidates.front();
    for (size_t c = 1; c < candidates.size(); ++c) {
        size_t i = candidates[c];
        if (compareCopies(tracks[i], tracks[best], bitrateFirst).second) {
            best = i;
        }
    }
    return best;
}

// The longest copy, exactly: a larger file breaks a tie in length, then
// the first one listed. What `differs` compares the survivor against, so
// it must not fold lengths within the tolerance together -- a copy just
// inside it of a neighbour could then hide one well outside it.
size_t longestOf(const std::vector<Track> &tracks)
{
    size_t best = 0;
    for (size_t i = 1; i < tracks.size(); ++i) {
        const Track &t = tracks[i];
        const Track &b = tracks[best];
        if (t.durationSeconds > b.durationSeconds ||
            (t.durationSeconds == b.durationSeconds && t.fileSizeBytes > b.fileSizeBytes)) {
            best = i;
        }
    }
    return best;
}

// True if some track about to be removed carries a value `get` doesn't
// find on the survivor -- checked against the survivor specifically,
// NOT "are there 2+ distinct values anywhere in the group": a group
// where only ONE doomed copy (not the survivor) has a value, and every
// other copy including the survivor has none, has exactly one distinct
// value in the whole group, but removing that doomed copy still
// silently discards the only copy of it. That's a real loss and must be
// flagged, even though nothing in the group technically "disagrees".
// The extension of a path, upper case and without the dot: "FLAC" for
// "x/Song.flac". Empty when there is none.
std::string upperExtension(const std::string &path)
{
    const auto slash = path.find_last_of("/\\");
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash) || dot + 1 >= path.size()) {
        return {};
    }
    std::string extension = path.substr(dot + 1);
    for (char &c : extension) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return extension;
}

template<typename Get>
bool losesDataFromRemoval(const Track &survivor, const std::vector<Track> &toRemove, Get get)
{
    auto survivorValue = get(survivor);
    for (const auto &doomed : toRemove) {
        auto doomedValue = get(doomed);
        if (doomedValue.has_value() && doomedValue != survivorValue) {
            return true;
        }
    }
    return false;
}

}  // namespace

DuplicateCleanupPlan DuplicateCleanupPlanner::plan(const DuplicateGroup &group)
{
    return plan(group, {});
}

DuplicateCleanupPlan DuplicateCleanupPlanner::plan(const DuplicateGroup &group, const std::vector<size_t> &fileMissing)
{
    DuplicateCleanupPlan result;
    result.group = group;

    if (group.tracks.empty()) {
        return result;
    }
    if (group.tracks.size() == 1) {
        result.survivor = group.tracks[0];
        result.mergedCuesForSurvivor = group.tracks[0].cues;
        return result;
    }

    bool anyBitrateKnown = std::any_of(group.tracks.begin(), group.tracks.end(),
                                        [](const Track &t) { return t.bitrate > 0; });

    std::vector<size_t> everyCopy(group.tracks.size());
    for (size_t i = 0; i < group.tracks.size(); ++i) {
        everyCopy[i] = i;
    }

    // An unreferenced file may be the survivor only when every copy in
    // the group is unreferenced.
    //
    // Both halves matter. Keeping a stray file over a catalogued copy
    // would leave the catalog pointing at the file we then delete -- to
    // do that safely the row would have to be repointed at the survivor,
    // which is a different and much larger feature. But a group of only
    // stray files is a real case (several copies of a track that fell
    // out of every catalog), and collapsing those to the best one is
    // exactly the right answer; what is left is then a candidate for
    // re-import, not for deletion.
    std::vector<size_t> catalogued;
    for (size_t i = 0; i < group.tracks.size(); ++i) {
        if (!group.tracks[i].isUnreferenced) {
            catalogued.push_back(i);
        }
    }
    const auto missing = [&](size_t i) {
        return std::find(fileMissing.begin(), fileMissing.end(), i) != fileMissing.end();
    };
    std::vector<size_t> eligible;
    for (size_t i : catalogued.empty() ? everyCopy : catalogued) {
        if (!missing(i)) {
            eligible.push_back(i);
        }
    }
    // Nothing that may be kept: every candidate's file is missing, or only
    // stray files are left beside a listed copy.
    if (eligible.empty()) {
        result.survivor = group.tracks[0];
        return result;
    }

    size_t byDuration = longestOf(group.tracks);
    size_t survivorIndex = bestOf(group.tracks, eligible, anyBitrateKnown);
    // "Differs" means picking by quality and picking by length actually
    // disagree, not merely that bitrates/sizes vary slightly (real
    // duplicate encodes of the same rip commonly do) -- only a
    // meaningfully different *duration* is a signal this might be a
    // deliberately different edit rather than just a different
    // encoding of the same audio.
    result.differs =
        anyBitrateKnown && survivorIndex != byDuration &&
        !durationsAgree(group.tracks[survivorIndex].durationSeconds, group.tracks[byDuration].durationSeconds);

    result.survivor = group.tracks[survivorIndex];
    for (size_t i = 0; i < group.tracks.size(); ++i) {
        if (i != survivorIndex) {
            result.toRemove.push_back(group.tracks[i]);
        }
    }

    // Why each copy goes, asked of the same rules that chose the
    // survivor, against that copy itself -- not against a runner-up,
    // which with three copies can be true of one and false of another.
    for (size_t i = 0; i < group.tracks.size(); ++i) {
        if (i != survivorIndex && missing(i)) {
            result.missingFiles.push_back(group.tracks[i].filePath);
        }
    }
    for (const auto &doomed : result.toRemove) {
        if (std::find(result.missingFiles.begin(), result.missingFiles.end(), doomed.filePath)
            != result.missingFiles.end()) {
            result.removedBy.push_back(SurvivorRule::FileMissing);
            continue;
        }
        if (doomed.isUnreferenced && !result.survivor.isUnreferenced) {
            result.removedBy.push_back(SurvivorRule::OnlyCatalogued);
            continue;
        }
        const auto [rule, survivorWins] = compareCopies(result.survivor, doomed, anyBitrateKnown);
        result.removedBy.push_back(survivorWins || rule == SurvivorRule::Unbroken ? rule : SurvivorRule::NotDirectly);
    }
    result.survivorChosenBy = result.removedBy.front();
    for (SurvivorRule rule : result.removedBy) {
        if (rule != result.survivorChosenBy) {
            result.survivorChosenBy = SurvivorRule::Mixed;
            break;
        }
    }

    // Each removed copy's cues onto the survivor's timeline before they
    // are merged: the copies of one song are often not sample-aligned,
    // and a cue merged at its old position lands that far from its
    // sound. The survivor's own cues are where they belong already and
    // go in first, so its cue wins on a pad both have.
    std::vector<CuePoint> merged = result.survivor.cues;
    std::vector<CuePoint> leftOut;
    for (size_t i = 0; i < group.tracks.size(); ++i) {
        if (i == survivorIndex) {
            continue;
        }
        const std::optional<double> shift = cueShiftBetween(group, i, survivorIndex);
        result.removedShiftMs.push_back(shift);
        const Track &doomed = group.tracks[i];
        // A copy whose file is missing cannot have been lined up; whether
        // it would add cues is asked as below and, per library, once the
        // plan is whole (unalignedCopyLosesCues()), and said on its own.
        if (missing(i) && LocalRestorePlanner::mergeCues(result.survivor.cues, withoutJunkCues(doomed.cues)).size()
                              > result.survivor.cues.size()) {
            result.cuesOnMissingCopy = true;
            if (result.cuesOnMissingCopyFile.empty()) {
                result.cuesOnMissingCopyFile = doomed.filePath;
                // Unfolded, the copy's row is in one library; folded, these
                // are the cues of every library together.
                if (result.survivor.catalogRows.empty()) {
                    result.cuesOnMissingCopyLibrary = doomed.format;
                }
            }
        }
        if (!shift) {
            // Unsure means not merged. Whether that loses anything is
            // asked of the survivor's own cues, as they stand, and only
            // of the copy's cues worth keeping: a stray memory cue at
            // 0:00 (junk_cue.hpp) is no loss.
            if (LocalRestorePlanner::mergeCues(result.survivor.cues, withoutJunkCues(doomed.cues)).size()
                > result.survivor.cues.size()) {
                result.hasCuesOnUnalignedCopy = true;
            }
            continue;
        }
        const MovedCues moved = movedCues(doomed.cues, *shift, result.survivor.durationSeconds);
        // A stray cue (junk_cue.hpp) left out is no loss. Judged where the
        // cue sits on its own copy: once moved, a real cue at 1 s can sit
        // at -0.2 s, which would read as junk.
        const MovedCues worthKeeping =
            movedCues(withoutJunkCues(doomed.cues), *shift, result.survivor.durationSeconds);
        leftOut.insert(leftOut.end(), worthKeeping.leftOutCues.begin(), worthKeeping.leftOutCues.end());
        merged = LocalRestorePlanner::mergeCues(merged, moved.cues);
    }
    // A cue left out is a loss only if the merge would have added it: one
    // whose pad the survivor already fills, or that another copy brought
    // anyway, costs nothing. Counted once everything else is merged.
    // One at a time, so a cue two removed copies both leave out counts
    // once.
    std::vector<CuePoint> withLeftOut = merged;
    for (const CuePoint &cue : leftOut) {
        withLeftOut = LocalRestorePlanner::mergeCues(withLeftOut, {cue});
    }
    result.cuesLeftOut = static_cast<int>(withLeftOut.size() - merged.size());
    result.mergedCuesForSurvivor = std::move(merged);

    // Formats by extension, case folded: a group of FLAC and MP3 copies
    // may be kept that way on purpose. See mixedFormats.
    for (const auto &track : group.tracks) {
        const std::string extension = upperExtension(track.filePath);
        if (!extension.empty()
            && std::find(result.fileFormats.begin(), result.fileFormats.end(), extension) == result.fileFormats.end()) {
            result.fileFormats.push_back(extension);
        }
    }
    std::sort(result.fileFormats.begin(), result.fileFormats.end());
    result.mixedFormats = result.fileFormats.size() > 1;

    // Fill-a-gap propagation: only when the survivor itself lacks the
    // field, and only the first donor found (deterministic group order)
    // -- there's exactly one bpm/key/artwork to end up with, not several
    // to reconcile, unlike cues above.
    if (result.survivor.bpm <= 0.0) {
        for (size_t i = 0; i < group.tracks.size(); ++i) {
            if (i != survivorIndex && group.tracks[i].bpm > 0.0) {
                result.bpmForSurvivor = group.tracks[i].bpm;
                result.bpmDonorSourceId = group.tracks[i].sourceId;
                break;
            }
        }
    }
    // A key that reads empty because export.pdb could not read it is no gap:
    // the save fills only a row with none (copyTrackFieldsIfMissing, #506).
    // An unread artist or album says nothing about the key.
    if (result.survivor.key.empty() && !result.survivor.keyUnread) {
        for (size_t i = 0; i < group.tracks.size(); ++i) {
            if (i != survivorIndex && !group.tracks[i].key.empty()) {
                result.keyForSurvivor = group.tracks[i].key;
                result.keyDonorSourceId = group.tracks[i].sourceId;
                break;
            }
        }
    }
    if (result.survivor.keyUnread) {
        for (size_t i = 0; i < group.tracks.size(); ++i) {
            if (i != survivorIndex && !group.tracks[i].key.empty()) {
                result.keyUnreadOnSurvivor = true;
                break;
            }
        }
    }
    // Not for an Engine survivor: nothing writes an Engine cover onto it
    // yet, and a propagation planned there would be counted as done. Nor
    // for a cover export.pdb could not read (#508): the row names one, so
    // the save fills nothing there either.
    if (result.survivor.artworkPath.empty() && !result.survivor.artworkUnread
        && result.survivor.format != "engine") {
        for (size_t i = 0; i < group.tracks.size(); ++i) {
            if (i != survivorIndex && !group.tracks[i].artworkPath.empty()) {
                result.artworkPathForSurvivor = group.tracks[i].artworkPath;
                result.artworkDonorSourceId = group.tracks[i].sourceId;
                break;
            }
        }
    }

    // Play history is merged, not filled: see playCountForSurvivor.
    {
        int otherPlays = 0;
        bool anotherCopyWasPlayed = false;
        std::optional<std::chrono::system_clock::time_point> latestOther;
        for (size_t i = 0; i < group.tracks.size(); ++i) {
            if (i == survivorIndex) {
                continue;
            }
            const Track &other = group.tracks[i];
            if (other.playCount && *other.playCount > 0) {
                otherPlays += *other.playCount;
                anotherCopyWasPlayed = true;
            }
            if (other.lastPlayedAt && (!latestOther || *other.lastPlayedAt > *latestOther)) {
                latestOther = other.lastPlayedAt;
            }
        }
        if (anotherCopyWasPlayed) {
            result.playCountForSurvivor = result.survivor.playCount.value_or(0) + otherPlays;
        }
        if (latestOther && (!result.survivor.lastPlayedAt || *latestOther > *result.survivor.lastPlayedAt)) {
            result.lastPlayedAtForSurvivor = latestOther;
        }
    }

    // Real, currently-unpreservable per-copy data: rating and comment are
    // never propagated by this planner or any writer, unlike bpm/key/
    // artwork and play history above -- so a genuine disagreement here
    // means removing the other copies really would discard one of these
    // values with no way to keep it.
    bool ratingLoses = losesDataFromRemoval(result.survivor, result.toRemove,
                                             [](const Track &t) -> std::optional<int> { return t.rating; });
    bool commentLoses =
        losesDataFromRemoval(result.survivor, result.toRemove, [](const Track &t) -> std::optional<std::string> {
            return t.comment.empty() ? std::nullopt : std::optional<std::string>(t.comment);
        });
    // A copy whose comment could not be read reads as having none (#508):
    // its comment is not known, so removing it may lose one.
    commentLoses = commentLoses
        || std::any_of(result.toRemove.begin(), result.toRemove.end(),
                       [](const Track &t) { return t.commentUnread; });
    // playCount and lastPlayedAt are deliberately NOT part of this.
    //
    // They used to be, and it made the flag fire almost everywhere:
    // measured on a real 3-catalog stick, including them held back 57
    // audio files across 36 groups, against 2 files across 2 groups
    // without them. Nearly every one of those was a rekordbox row
    // carrying a play count meeting an Engine row carrying only a
    // last-played timestamp -- the two applications simply count
    // different things, so "they disagree" was being read off a
    // comparison that never had meaning.
    //
    // Nor is anything lost by a difference in them: the survivor gets the
    // copies' play counts added up and the latest last-played time (see
    // playCountForSurvivor), so it is merged rather than discarded.
    //
    // rating and comment stay: both are the DJ's own deliberate input,
    // both mean the same thing in every format, and losing one silently
    // is a real loss.
    result.hasUnpreservableDataAtRisk = ratingLoses || commentLoses;

    // Every format a doomed copy is written in must also carry the
    // survivor, or removing that copy's row strands the format -- see
    // the header. Checked over catalogRows, which only a caller that has
    // collapsed rows into files sets; a caller working in one format at
    // a time leaves it empty and this never fires.
    for (const auto &doomed : result.toRemove) {
        for (const auto &row : doomed.catalogRows) {
            bool survivorListedThere =
                std::any_of(result.survivor.catalogRows.begin(), result.survivor.catalogRows.end(),
                             [&row](const CatalogRowRef &s) { return s.format == row.format; });
            if (!survivorListedThere) {
                result.wouldStrandAFormat = true;
            }
        }
    }

    // Which stray files this plan would actually delete. Deliberately
    // computed *after* hasUnpreservableDataAtRisk and deliberately not
    // consulting it: see the header for why a flag about two catalog
    // rows disagreeing says nothing about a file that has no row.
    //
    // The two things that do hold a file back are both about the group's
    // identity rather than its data. `differs` says quality and length
    // disagree on which copy is best, which is how a deliberately
    // different edit shows up -- these may not be copies of one track at
    // all. An estimated duration says the same thing more quietly: the
    // group was formed on a length that was guessed from a bitrate, so
    // any file in it might not belong. That is why one estimate holds
    // back every stray in the group and not just the estimated file --
    // the doubt is about the grouping, and the file the guess dragged in
    // could as easily make the *others* look redundant.
    bool anyDurationEstimated = std::any_of(group.tracks.begin(), group.tracks.end(),
                                             [](const Track &t) { return t.durationIsEstimated; });
    for (const auto &doomed : result.toRemove) {
        if (!doomed.isUnreferenced) {
            continue;  // a catalog row is dropped, not a file deleted
        }
        if (result.differs || anyDurationEstimated) {
            result.unreferencedFilesHeldBack.push_back(doomed);
        } else {
            result.unreferencedFilesToDelete.push_back(doomed);
        }
    }

    // The unions above cannot see a cue one library's row of a copy that
    // was not lined up has and the kept copy's row of that library lacks
    // (#438 M1, #620): asked per library, as the save writes them.
    for (size_t k = 0; k < result.toRemove.size(); ++k) {
        const std::optional<std::string> library = libraryLosingCuesOf(result, k);
        if (!library) {
            continue;
        }
        const std::string &file = result.toRemove[k].filePath;
        const bool fileMissing =
            std::find(result.missingFiles.begin(), result.missingFiles.end(), file) != result.missingFiles.end();
        (fileMissing ? result.cuesOnMissingCopy : result.hasCuesOnUnalignedCopy) = true;
        // Named by library where the unions above named the copy only, or
        // nothing yet.
        if (fileMissing
            && (result.cuesOnMissingCopyFile.empty()
                || (result.cuesOnMissingCopyFile == file && result.cuesOnMissingCopyLibrary.empty()))) {
            result.cuesOnMissingCopyFile = file;
            result.cuesOnMissingCopyLibrary = *library;
        }
    }

    return result;
}

bool unalignedCopyLosesCues(const DuplicateCleanupPlan &plan, std::size_t removed)
{
    return libraryLosingCuesOf(plan, removed).has_value();
}

std::optional<std::string> libraryLosingCuesOf(const DuplicateCleanupPlan &plan, std::size_t removed)
{
    if (removed >= plan.toRemove.size() || removed >= plan.removedShiftMs.size() || plan.removedShiftMs[removed]) {
        return std::nullopt;
    }
    // Lined up at no shift, which is only a guess: what each library's write
    // would then take from this copy is what it loses by not being lined up.
    DuplicateCleanupPlan linedUp = plan;
    linedUp.removedShiftMs[removed] = 0.0;
    Track &copy = linedUp.toRemove[removed];
    copy.cues = withoutJunkCues(copy.cues);
    for (auto &row : copy.catalogRows) {
        row.cues = withoutJunkCues(row.cues);
    }
    if (plan.survivor.catalogRows.empty()) {
        if (LocalRestorePlanner::mergeCues(plan.survivor.cues, copy.cues).size() > plan.survivor.cues.size()) {
            return plan.toRemove[removed].format;
        }
        return std::nullopt;
    }
    for (const std::string &format : catalogsWrittenBy(linedUp)) {
        if (mergedCuesFor(linedUp, format).size() > mergedCuesFor(plan, format).size()) {
            return format;
        }
    }
    return std::nullopt;
}

std::string rowIdIn(const Track &track, const std::string &format)
{
    for (const auto &row : track.catalogRows) {
        if (row.format == format) {
            return row.sourceId;
        }
    }
    // An uncollapsed track carries no catalogRows but is still a row in
    // its own catalog. Checked after catalogRows rather than before, so
    // a collapsed file's explicit per-format id always wins over the
    // format its representative row happened to be read from.
    if (track.format == format) {
        return track.sourceId;
    }
    return {};
}

// What this catalog's survivor row should end up holding: its own cues,
// plus the cues carried by the copies being removed FROM THIS CATALOG.
//
// Per catalog, payload and all. Two catalogs can hold genuinely
// different cues for one file -- a DJ whose rekordbox hot cue 1 is at
// 5 s and whose Engine hot cue 1 is at 30 s put them there -- and
// writeHotCues() is a full replace, so handing every catalog the
// cross-catalog union moves cues that nobody asked to move. That is
// divergence for Sync to settle. Clean Up's job is narrower: keep what
// the copies being removed are carrying, in the catalog they are
// leaving.
//
// mergeCues() does the folding, because it is what built
// mergedCuesForSurvivor and its notion of sameness is the one that has
// to hold: a hot cue is its slot number, a memory cue is a position
// within PositionToleranceMs. Engine's positions come back from a
// sample offset divided by a sample rate that falls back to 44.1 kHz,
// so comparing them exactly reports a difference on nearly every row.
std::vector<CuePoint> mergedCuesFor(const DuplicateCleanupPlan &plan, const std::string &format)
{
    // Uncollapsed: no per-catalog rows exist, Track::cues IS this
    // catalog's own set, and mergedCuesForSurvivor was computed from
    // exactly those. Same answer as before any of this.
    if (plan.survivor.catalogRows.empty()) {
        return plan.mergedCuesForSurvivor;
    }

    const CatalogRowRef *survivorRow = nullptr;
    for (const auto &row : plan.survivor.catalogRows) {
        if (row.format == format) {
            survivorRow = &row;
            break;
        }
    }
    // A catalog the survivor has no row in has nothing to write onto.
    // (Not the union comparison that used to live here: for a collapsed
    // survivor, Track::cues is the union across its OTHER catalogs,
    // which says nothing about this one.)
    if (survivorRow == nullptr) {
        return {};
    }

    // One cue source when the kept copy's export.pdb and OneLibrary rows
    // name one analysis file (#466): writing either library's list writes
    // that file whole, so both get the same list, whichever goes last.
    // Folded in this order, the first cue on a pad staying (mergeCues()
    // never replaces one): the kept copy's export.pdb row, its OneLibrary
    // row, the removed copies' export.pdb rows in toRemove order, then
    // their OneLibrary rows in that order. So a removed copy's OneLibrary
    // cue loses its pad to any removed copy's export.pdb cue on it, its own
    // included (oneLibraryCuesLostToOwnPdb() names those for the log).
    // Not told (pioneerRowsShareAnalysisFile unset): each library its own.
    std::vector<std::string> sources{format};
    if (sharesOneCueSource(plan.survivor) && (format == "rekordbox" || format == "onelibrary")) {
        sources = {"rekordbox", "onelibrary"};
    }
    // The first row's own list as it is, as before #466.
    std::vector<CuePoint> wanted;
    bool first = true;
    for (const std::string &source : sources) {
        const auto row = std::find_if(plan.survivor.catalogRows.begin(), plan.survivor.catalogRows.end(),
                                      [&](const CatalogRowRef &r) { return r.format == source; });
        // A kept copy said to share a file it has one row for (a plan made
        // by hand): the row it has.
        if (row == plan.survivor.catalogRows.end()) {
            continue;
        }
        wanted = first ? row->cues : LocalRestorePlanner::mergeCues(wanted, row->cues);
        first = false;
    }

    // A copy without a OneLibrary row gives OneLibrary its export.pdb
    // row's cues (#464), on files the two libraries do not share or of
    // which that could not be told; on a shared one they are in the one
    // list already, through the export.pdb pass.
    const bool shared = sources.size() > 1;
    const auto fromPdbToo = [&](const Track &doomed) { return !shared && givesOneLibrary(doomed); };

    // Each removed copy's cues moved onto the survivor's timeline first,
    // as mergedCuesForSurvivor's are; a copy that could not be lined up
    // gives nothing (see hasCuesOnUnalignedCopy).
    for (const std::string &source : sources) {
        for (size_t k = 0; k < plan.toRemove.size(); ++k) {
            const Track &doomed = plan.toRemove[k];
            const std::optional<double> shift = k < plan.removedShiftMs.size() ? plan.removedShiftMs[k] : 0.0;
            if (!shift) {
                continue;
            }
            auto onSurvivor = [&](const std::vector<CuePoint> &cues) {
                return movedCues(cues, *shift, plan.survivor.durationSeconds).cues;
            };
            if (doomed.catalogRows.empty()) {
                // An uncollapsed copy is still a row in its own catalog --
                // the same fallback rowIdIn() and catalogsWrittenBy() make.
                if (doomed.format == source || (fromPdbToo(doomed) && source == "onelibrary")) {
                    wanted = LocalRestorePlanner::mergeCues(wanted, onSurvivor(doomed.cues));
                }
                continue;
            }
            for (const auto &row : doomed.catalogRows) {
                if (row.format == source
                    || (row.format == "rekordbox" && source == "onelibrary" && fromPdbToo(doomed))) {
                    wanted = LocalRestorePlanner::mergeCues(wanted, onSurvivor(row.cues));
                }
            }
        }
    }
    return wanted;
}

bool sharesOneCueSource(const Track &survivor)
{
    return survivor.pioneerRowsShareAnalysisFile.value_or(false);
}

std::vector<std::pair<std::size_t, CuePoint>> oneLibraryCuesLostToOwnPdb(const DuplicateCleanupPlan &plan)
{
    std::vector<std::pair<std::size_t, CuePoint>> lost;
    if (!sharesOneCueSource(plan.survivor)) {
        return lost;
    }
    const auto rowOf = [](const Track &track, const char *format) -> const CatalogRowRef * {
        for (const auto &row : track.catalogRows) {
            if (row.format == format) {
                return &row;
            }
        }
        return nullptr;
    };
    for (std::size_t k = 0; k < plan.toRemove.size(); ++k) {
        const CatalogRowRef *pdb = rowOf(plan.toRemove[k], "rekordbox");
        const CatalogRowRef *plus = rowOf(plan.toRemove[k], "onelibrary");
        if (pdb == nullptr || plus == nullptr) {
            continue;
        }
        for (const CuePoint &cue : plus->cues) {
            const bool taken = cue.kind == CuePoint::Kind::Hot
                && std::any_of(pdb->cues.begin(), pdb->cues.end(), [&](const CuePoint &own) {
                       return own.kind == CuePoint::Kind::Hot && own.hotCueNumber == cue.hotCueNumber
                           && std::abs(own.positionMs - cue.positionMs) > 1.0;
                   });
            if (taken) {
                lost.emplace_back(k, cue);
            }
        }
    }
    return lost;
}

bool cueSourceUntold(const Track &survivor)
{
    const auto has = [&](const char *format) {
        return std::any_of(survivor.catalogRows.begin(), survivor.catalogRows.end(),
                           [&](const CatalogRowRef &r) { return r.format == format; });
    };
    return has("rekordbox") && has("onelibrary") && !survivor.pioneerRowsShareAnalysisFile.has_value();
}

// A copy that leaves with an export.pdb row and no OneLibrary row (#464):
// the two are one Pioneer library, so the kept copy's OneLibrary row takes
// from its export.pdb row what export.pdb's takes. A copy listed only in
// Engine gives OneLibrary nothing, by design: Engine is another library,
// and settling it with OneLibrary is Sync's.
bool givesOneLibrary(const Track &removed)
{
    return !removed.isUnreferenced && rowIdIn(removed, "onelibrary").empty() && !rowIdIn(removed, "rekordbox").empty();
}

std::optional<OneLibraryGifts> oneLibraryGiftsFor(const DuplicateCleanupPlan &plan, bool pdbTakesDonors)
{
    // Whichever libraries the removed copies are listed in: export.pdb's
    // kept row ends up with these fields either way.
    if (rowIdIn(plan.survivor, "onelibrary").empty()) {
        return std::nullopt;
    }
    // A track's export.pdb row: its own fields when uncollapsed and read
    // from export.pdb, nothing when it has none.
    const auto pdbRow = [](const Track &track) -> std::optional<CatalogRowRef> {
        for (const auto &row : track.catalogRows) {
            if (row.format == "rekordbox") {
                return row;
            }
        }
        if (track.catalogRows.empty() && track.format == "rekordbox") {
            CatalogRowRef row;
            row.bpm = track.bpm;
            row.key = track.key;
            row.artworkPath = track.artworkPath;
            return row;
        }
        return std::nullopt;
    };
    OneLibraryGifts gifts;
    const std::optional<CatalogRowRef> kept = pdbRow(plan.survivor);
    if (!kept) {
        return gifts;
    }
    gifts = {kept->bpm, kept->key, kept->artworkPath};
    // What export.pdb's copyTrackFieldsIfMissing() takes: the donor's own
    // export.pdb field, where the kept row has none.
    const auto donor = [&](const std::string &donorId) -> std::optional<CatalogRowRef> {
        if (!pdbTakesDonors || donorId.empty()) {
            return std::nullopt;
        }
        for (const Track &track : plan.group.tracks) {
            if (track.sourceId == donorId) {
                return pdbRow(track);
            }
        }
        return std::nullopt;
    };
    if (gifts.bpm <= 0.0 && plan.bpmForSurvivor) {
        if (const auto row = donor(plan.bpmDonorSourceId)) {
            gifts.bpm = row->bpm;
        }
    }
    if (gifts.key.empty() && plan.keyForSurvivor) {
        if (const auto row = donor(plan.keyDonorSourceId)) {
            gifts.key = row->key;
        }
    }
    if (gifts.artworkPath.empty() && plan.artworkPathForSurvivor) {
        if (const auto row = donor(plan.artworkDonorSourceId)) {
            gifts.artworkPath = row->artworkPath;
        }
    }
    return gifts;
}

bool removedCopyGivesCues(const DuplicateCleanupPlan &plan, std::size_t removed, const std::string &format)
{
    const auto merged = [&](bool withIt) {
        DuplicateCleanupPlan as = plan;
        // Uncollapsed copies as rows of `format`, so that one fold serves
        // both kinds of plan.
        const auto asRow = [&](Track &track) {
            if (plan.survivor.catalogRows.empty()) {
                track.catalogRows = {CatalogRowRef{format, track.sourceId, track.cues}};
            }
        };
        asRow(as.survivor);
        for (Track &track : as.toRemove) {
            asRow(track);
        }
        if (!withIt) {
            as.toRemove[removed].cues.clear();
            for (CatalogRowRef &row : as.toRemove[removed].catalogRows) {
                row.cues.clear();
            }
        }
        return mergedCuesFor(as, format);
    };
    const std::vector<CuePoint> with = merged(true);
    const std::vector<CuePoint> without = merged(false);
    return !std::equal(with.begin(), with.end(), without.begin(), without.end(),
                       [](const CuePoint &a, const CuePoint &b) {
                           return a.kind == b.kind && a.hotCueNumber == b.hotCueNumber && a.positionMs == b.positionMs
                               && a.isLoop == b.isLoop && a.loopEndMs == b.loopEndMs && a.color == b.color
                               && a.comment == b.comment;
                       });
}

int cuesPreservedBy(const DuplicateCleanupPlan &plan)
{
    if (plan.survivor.catalogRows.empty()) {
        const std::size_t before = plan.survivor.cues.size();
        const std::size_t after = plan.mergedCuesForSurvivor.size();
        return after > before ? static_cast<int>(after - before) : 0;
    }
    // Each catalog's gain, folded into one set rather than summed. The
    // sum counted a write, not a cue: one cue coming back into a track
    // that has a rekordbox row and an Engine row is written twice and
    // was reported as two cues preserved, on a line that reads "2 cue(s)
    // preserved". A person reading it is deciding about their music, and
    // a track does not gain two cues there. Folding with the same rule
    // that did the merging keeps the case the sum was written for: two
    // catalogs each missing a DIFFERENT cue still count two.
    //
    // The per-catalog count is still the right one for "how many writes
    // are coming", and that is asked separately, through
    // catalogNeedsMergedCues().
    std::vector<CuePoint> distinct;
    for (const auto &row : plan.survivor.catalogRows) {
        // Folded onto the row's own list first: a list shared with the
        // other Pioneer library (#466) starts with export.pdb's cues, not
        // this row's. mergeCues() only ever appends, so everything past
        // this row's own cue count is what the row gains.
        const std::vector<CuePoint> after = LocalRestorePlanner::mergeCues(row.cues, mergedCuesFor(plan, row.format));
        if (after.size() <= row.cues.size()) {
            continue;
        }
        const std::vector<CuePoint> gained(after.begin() + static_cast<std::ptrdiff_t>(row.cues.size()), after.end());
        distinct = LocalRestorePlanner::mergeCues(distinct, gained);
    }
    return static_cast<int>(distinct.size());
}

// True when the write above would add something. mergeCues() only ever
// appends, so a longer result is a changed one.
bool catalogNeedsMergedCues(const DuplicateCleanupPlan &plan, const std::string &format)
{
    if (plan.survivor.catalogRows.empty()) {
        return plan.mergedCuesForSurvivor.size() > plan.survivor.cues.size();
    }
    for (const auto &row : plan.survivor.catalogRows) {
        if (row.format == format) {
            return mergedCuesFor(plan, format).size() > row.cues.size();
        }
    }
    return false;
}

std::vector<std::string> rowIdsIn(const Track &track, const std::string &format)
{
    std::vector<std::string> ids;
    for (const auto &row : track.catalogRows) {
        if (row.format == format) {
            ids.push_back(row.sourceId);
        }
    }
    if (ids.empty() && track.format == format) {
        ids.push_back(track.sourceId);
    }
    return ids;
}

CatalogWriteTargets writeTargetsFor(const DuplicateCleanupPlan &plan, const std::string &format)
{
    CatalogWriteTargets targets;
    targets.survivorSourceId = rowIdIn(plan.survivor, format);
    for (const auto &doomed : plan.toRemove) {
        // A stray has no catalog row anywhere -- its sourceId is a file
        // path, which no writer would recognise. It is routed to the
        // pending-deletion manifest instead, never to a catalog writer.
        if (doomed.isUnreferenced) {
            continue;
        }
        for (std::string &id : rowIdsIn(doomed, format)) {
            targets.doomedSourceIds.push_back(std::move(id));
        }
    }
    return targets;
}

bool canWriteWholeCatalog(const CatalogWriteTargets &targets)
{
    return targets.doomedSourceIds.empty() || !targets.survivorSourceId.empty();
}

bool hasNoWork(const CatalogWriteTargets &targets)
{
    return targets.survivorSourceId.empty() && targets.doomedSourceIds.empty();
}

std::vector<std::string> catalogsWrittenBy(const DuplicateCleanupPlan &plan)
{
    std::vector<std::string> catalogs;
    auto add = [&catalogs](const std::string &format) {
        if (format.empty()) {
            return;
        }
        if (std::find(catalogs.begin(), catalogs.end(), format) == catalogs.end()) {
            catalogs.push_back(format);
        }
    };
    for (const auto &doomed : plan.toRemove) {
        if (doomed.isUnreferenced) {
            continue;
        }
        // The track's own format counts even when catalogRows is empty:
        // an uncollapsed row is still a row in a catalog.
        add(doomed.format);
        for (const auto &row : doomed.catalogRows) {
            add(row.format);
        }
    }
    // The kept copy's OneLibrary row, when a copy leaving without one gives
    // it anything (#464): decided by that row, not by export.pdb's needs.
    // The page's format is not the plan's: the fields counted as if
    // export.pdb took the donors', so OneLibrary is written whenever the
    // save may give it something; the save fills only what it does give.
    // A plan that takes copies out of OneLibrary writes it already; this
    // is for one that would not, a copy leaving with export.pdb rows only.
    const auto gifts = std::any_of(plan.toRemove.begin(), plan.toRemove.end(), givesOneLibrary)
        ? oneLibraryGiftsFor(plan, /*pdbTakesDonors=*/true)
        : std::nullopt;
    if (gifts) {
        CatalogRowRef plus;
        for (const auto &row : plan.survivor.catalogRows) {
            plus = row.format == "onelibrary" ? row : plus;
        }
        if (catalogNeedsMergedCues(plan, "onelibrary") || (gifts->bpm > 0.0 && plus.bpm <= 0.0)
            || (!gifts->key.empty() && plus.key.empty()) || (!gifts->artworkPath.empty() && plus.artworkPath.empty())
            || plan.playCountForSurvivor) {
            add("onelibrary");
        }
    }
    return catalogs;
}

}  // namespace seabass::domain
