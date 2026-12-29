// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/metadata_backup_plan.hpp"

#include "domain/junk_cue.hpp"

#include <map>
#include <set>

#include "domain/track_matching.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

#include "domain/metadata_merge.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

namespace
{

// The store's own rule for "is there anything to recognise this row by
// later", mirrored so a track the write would skip is not offered as a
// decision here. See MetadataStore::store(): a streaming link names no
// file on any stick, and a row with neither title+artist nor a filename
// has no key anything could match it with afterwards.
bool hasStorableIdentity(const Track &track)
{
    if (!track.streamingSource.empty()) {
        return false;
    }
    return titleArtistKey(track).has_value() || !normalizeFilename(track.filename).empty();
}

// Membership as a set of names. Order is not meaningful -- two catalogs
// list the same playlists in whatever order they walk them -- so this
// sorts before comparing rather than treating a reshuffle as a change
// and putting the whole library on the list.
bool playlistNamesEqual(const Track &a, const Track &b)
{
    std::vector<std::string> left;
    std::vector<std::string> right;
    left.reserve(a.playlists.size());
    right.reserve(b.playlists.size());
    for (const auto &member : a.playlists) {
        left.push_back(member.name);
    }
    for (const auto &member : b.playlists) {
        right.push_back(member.name);
    }
    std::sort(left.begin(), left.end());
    std::sort(right.begin(), right.end());
    return left == right;
}

// Would storing this track change any of the fields store() refreshes
// from the freshest reading?
//
// Each one only counts when the incoming value is non-empty, because
// that is exactly the condition store()'s own UPDATE applies: it writes
// `CASE WHEN ? <> '' THEN ? ELSE <column> END`, so a catalog that failed
// to read a title cannot blank the stored one and must not be reported
// as though it would.
bool identityWouldChange(const Track &stick, const Track &stored)
{
    const auto textChanges = [](const std::string &incoming, const std::string &existing) {
        return !incoming.empty() && incoming != existing;
    };
    if (textChanges(stick.title, stored.title) || textChanges(stick.artist, stored.artist)
        || textChanges(stick.filename, stored.filename) || textChanges(stick.key, stored.key)) {
        return true;
    }
    // Numbers use the same "only a real reading counts" rule, with a
    // tolerance so a rounding in one catalog's reading of a length or a
    // tempo does not list every track on the stick.
    const auto numberChanges = [](double incoming, double existing, double tolerance) {
        return incoming > 0.0 && std::abs(incoming - existing) > tolerance;
    };
    return numberChanges(stick.durationSeconds, stored.durationSeconds, 2.0)
        || numberChanges(stick.bpm, stored.bpm, 0.05);
}

// One cue, or its name, as ReplacedValues::each has it.
std::string spelled(const char *what, const CuePoint &cue)
{
    return what + std::string(cue.kind == CuePoint::Kind::Hot ? " hot " : " memory ") + std::to_string(cue.hotCueNumber) + " "
        + std::to_string(cue.positionMs) + (cue.isLoop ? " to " + std::to_string(cue.loopEndMs) : std::string());
}

}  // namespace

ReplacedValues replacedByBackup(const Track &stick, const CueSplit &split, const Track &stored, const BackupTakes &takes,
                                const KnownOrigins &origins, const GenreSame &sameGenre)
{
    ReplacedValues gone;
    const ValueOrigins from = origins.of(stored.sourceId);
    const double toleranceMs = cueToleranceMsFor(stick.bpm, stored.bpm);
    const std::vector<CuePoint> storedCues = withoutJunkCues(stored.cues);
    const auto lose = [&](const std::vector<CuePoint> &before, const std::vector<CuePoint> &after, const std::string &whose) {
        const std::vector<CuePoint> cues = cuesGoneFrom(before, after, toleranceMs);
        const std::vector<CuePoint> names = cuesLosingTheirName(before, after, toleranceMs);
        for (const CuePoint &cue : cues) {
            gone.each.insert(spelled("cue", cue));
        }
        for (const CuePoint &cue : names) {
            gone.each.insert(spelled("name", cue) + " " + cue.comment);
        }
        gone.cueNames += static_cast<int>(names.size());
        gone.conflict = gone.conflict || (cues.size() + names.size() > 0 && !origins.isThisStick(whose));
        return static_cast<int>(cues.size());
    };
    if (takes.cues) {
        gone.cues = lose(storedCues, split.cues, from.cues);
    }
    if (takes.engineCues) {
        // One that rekordbox has now as well moves to the shared cues.
        std::vector<CuePoint> after = split.engine;
        const std::vector<CuePoint> &shared = takes.cues ? split.cues : storedCues;
        after.insert(after.end(), shared.begin(), shared.end());
        gone.engineCues = lose(withoutJunkCues(stored.engineCues), after, from.engineCues);
    }
    if (takes.rating && stick.rating && stored.rating && *stick.rating != *stored.rating) {
        gone.rating = stored.rating;
        gone.each.insert("rating " + std::to_string(*stored.rating));
        gone.conflict = gone.conflict || !origins.isThisStick(from.rating);
    }
    if (takes.comment && !stick.comment.empty() && !stored.comment.empty() && stick.comment != stored.comment) {
        gone.comment = stored.comment;
        gone.each.insert("comment " + stored.comment);
        gone.conflict = gone.conflict || !origins.isThisStick(from.comment);
    }
    // A genre goes only for another, never for none (#368).
    const std::string genre = genreForBackup(stick).value_or(std::string());
    if (takes.genre && !genre.empty() && !stored.genre.empty()
        && !(sameGenre ? sameGenre(genre, stored.genre) : genre == stored.genre)) {
        gone.genre = stored.genre;
        gone.each.insert("genre " + stored.genre);
        gone.conflict = gone.conflict || !origins.isThisStick(from.genre);
    }
    // A count only goes up with playing, so a lower one is another stick's,
    // and the higher one is lost.
    if (takes.playCount && stick.playCount && stored.playCount && *stored.playCount > *stick.playCount) {
        gone.playCount = stored.playCount;
    }
    gone.orderUnknown = takes.unsure
        && (gone.cues + gone.engineCues + gone.cueNames > 0 || gone.rating || !gone.comment.empty() || !gone.genre.empty());
    gone.conflict = gone.conflict || gone.orderUnknown;
    return gone;
}

void leaveWhatTheBackupHas(Track &stick, const Track &stored, bool rekordboxUnread)
{
    const double toleranceMs = cueToleranceMsFor(stick.bpm, stored.bpm);
    // Strays an older build stored are no cues to keep.
    const std::vector<CuePoint> keep = withoutJunkCues(stored.cues);
    const std::vector<CuePoint> cues = splitCues(stick, stored.cues, stored.engineCues).cues;
    const bool hasSome = !keep.empty() || !withoutJunkCues(stored.engineCues).empty();
    // everyCueIn() takes a cue moved by less than half a beat for the same
    // one, but its old place would be gone.
    if ((rekordboxUnread && hasSome) || !everyCueIn(keep, cues, toleranceMs) || !cuesGoneFrom(keep, cues, toleranceMs).empty()
        || !cuesLosingTheirName(keep, cues, toleranceMs).empty()) {
        stick.cues.clear();
    }
    if (stored.rating) {
        stick.rating.reset();
    }
    if (!stored.comment.empty()) {
        stick.comment.clear();
    }
    if (stored.playCount) {
        stick.playCount.reset();
    }
    if (!stored.genreUnread && !stored.genre.empty()) {
        stick.genreUnread = true;
    }
}

int MetadataBackupProposal::cuesAdded() const
{
    if (!cuesOffered) {
        return 0;
    }
    // Only the cues a backup would take: the strays are not stored, so
    // counting them here would promise the store something it will not
    // be given.
    const int after = static_cast<int>(withoutJunkCues(stickTrack.cues).size()) - (isNew ? 0 : engineCueCount);
    // A new track is measured against nothing, so every cue on it is
    // added. An existing one is measured against what the store already
    // holds. Never negative: when the stick's set is the smaller one the
    // word is "replaces", and the page says that separately.
    const int before = isNew ? 0 : storedCueCount;
    return after > before ? after - before : 0;
}

MetadataBackupPlan planMetadataBackup(const std::vector<Track> &stickTracks,
                                       const std::vector<Track> &storedTracks,
                                       std::int64_t stickModifiedAt, const KnownOrigins &origins,
                                       const std::vector<std::string> &storeRows, const GenreSame &sameGenre,
                                       const CuesMayBeLater &cuesMayBeLater,
                                       bool playlistsUnread)
{
    MetadataBackupPlan plan;

    // Walked in stick order below rather than in match order, so the
    // list a page shows is the stick's own running order with the new
    // tracks sitting where they actually are, instead of every new track
    // bunched at one end by an accident of how matching returns pairs.
    std::unordered_map<const Track *, const Track *> storedFor;
    // Stored rows some stick copy already matches exactly (see the end).
    std::set<std::string> currentStoredIds;
    const auto matched = matchTracks(stickTracks, storedTracks);
    storedFor.reserve(matched.size());
    for (const auto &[stick, stored] : matched) {
        storedFor.emplace(stick, stored);
    }
    if (!storeRows.empty()) {
        std::unordered_map<std::string, const Track *> rowById;
        for (const Track &stored : storedTracks) {
            rowById.emplace(stored.sourceId, &stored);
        }
        for (std::size_t i = 0; i < stickTracks.size() && i < storeRows.size(); ++i) {
            if (storeRows[i].empty()) {
                storedFor.erase(&stickTracks[i]);  // store() makes a row for it
            } else if (const auto row = rowById.find(storeRows[i]); row != rowById.end()) {
                storedFor[&stickTracks[i]] = row->second;
            }
        }
    }

    std::unordered_map<const Track *, std::vector<const Track *>> copiesOf;
    for (const auto &[copy, stored] : storedFor) {
        copiesOf[stored].push_back(copy);
    }

    for (const Track &stick : stickTracks) {
        plan.tracksSeen++;
        if (!hasStorableIdentity(stick)) {
            plan.withoutIdentity++;
            continue;
        }

        MetadataBackupProposal proposal;
        proposal.stickTrack = stick;

        const auto found = storedFor.find(&stick);
        if (found == storedFor.end()) {
            // Nothing to merge against: every field it carries is the
            // only copy there is. Offered as a whole rather than field
            // by field, because "the store has never seen this track" is
            // one fact and not three.
            proposal.isNew = true;
            proposal.cuesOffered = backupTakesCues(stick, withoutJunkCues(stick.cues), {}, 0, 0, 0.0);
            if (stick.cuesDamaged && !proposal.cuesOffered) {
                plan.cuesNotStored.push_back(stick);
            }
            proposal.cuesFillAGap = proposal.cuesOffered;
            proposal.ratingOffered = stick.rating.has_value();
            proposal.commentOffered = !stick.comment.empty();
            proposal.genreOffered = !genreForBackup(stick).value_or(std::string()).empty();
            proposal.playCountOffered = stick.playCount.has_value();
            proposal.playlistsOffered = !playlistsUnread && !stick.playlists.empty();
            proposal.artworkOffered = !stick.artworkPath.empty();
            plan.proposals.push_back(std::move(proposal));
            continue;
        }

        const Track *stored = found->second;
        proposal.storedId = stored->sourceId;
        // Filtered like the stick side it is subtracted from: a store
        // row written before strays were kept out still carries them, and
        // counting them on one side only under-reports what a backup adds.
        proposal.storedCueCount = static_cast<int>(withoutJunkCues(stored->cues).size());

        // The stick is the incoming side here and the store the existing
        // one -- the mirror image of planMetadataRestore, which runs the
        // same three functions the other way round. One rule, applied
        // from both ends.
        const StoredDates storedAt = stored->datesOfFields();

        // ---- cues ----
        //
        // Stray cues take no part, the same as on the way back out: what
        // the store would take of this track is what decides whether
        // there is anything to offer, and the store does not take those.
        const std::vector<CuePoint> storedCues = withoutJunkCues(stored->cues);
        const CueSplit split = splitCues(stick, storedCues, stored->engineCues);
        const std::vector<CuePoint> &stickCues = split.cues;
        proposal.engineCueCount = static_cast<int>(withoutJunkCues(stick.cues).size() - stickCues.size());
        // Half a beat when both copies know the tempo, else the fallback;
        // a loop only ever equals a loop (domain::sameCuePlace).
        const double toleranceMs = cueToleranceMsFor(stick.bpm, stored->bpm);
        proposal.cuesFillAGap = storedCues.empty() && !stickCues.empty();
        proposal.cuesConflict =
            !storedCues.empty() && !stickCues.empty() && !cueSetsEqual(storedCues, stickCues, toleranceMs);
        bool unsure = false;
        AmongCopies amongCopies;
        // Two copies on one stick that differ are no question of which is
        // newer (#658): where `isStored` finds the backup's value on another
        // one, it stays, or every backup would ask again.
        const auto offersAsOf = [&](std::int64_t stickAt, std::int64_t storedFieldAt, bool &among, const auto &rule, const auto &isStored) {
            const Weighed weighed = weigh(stickAt, storedFieldAt, rule);
            const std::vector<const Track *> &copies = copiesOf[stored];
            if (weighed.unsure && std::any_of(copies.begin(), copies.end(), [&](const Track *other) {
                    return other != &stick && isStored(*other);
                })) {
                among = true;
                return false;
            }
            unsure = unsure || weighed.unsure;
            return weighed.takes;
        };
        const auto offers = [&](std::int64_t storedFieldAt, bool &among, const auto &rule, const auto &isStored) {
            return offersAsOf(stickModifiedAt, storedFieldAt, among, rule, isStored);
        };
        const std::int64_t stickCuesAt =
            cuesChangedAt(stick, stickCues, storedCues, stickModifiedAt, storedAt.cues, toleranceMs, cuesMayBeLater);
        proposal.cuesOffered = offersAsOf(stickCuesAt, storedAt.cues, amongCopies.cues, [&](std::int64_t now, std::int64_t then) {
            return backupTakesCues(stick, stickCues, storedCues, now, then, toleranceMs);
        }, [&](const Track &other) {
            return cueSetsEqual(storedCues, splitCues(other, storedCues, stored->engineCues).cues, toleranceMs);
        });
        proposal.engineCuesOffered = offers(storedAt.engineCues, amongCopies.engineCues, [&](std::int64_t now, std::int64_t then) {
            return backupTakesEngineCues(stick, split.engine, stored->engineCues, now, then, toleranceMs);
        }, [&](const Track &other) {
            return cueSetsEqual(stored->engineCues, splitCues(other, storedCues, stored->engineCues).engine, toleranceMs);
        });
        if (stick.cuesDamaged && !proposal.cuesOffered) {
            (storedCues.empty() ? plan.cuesNotStored : plan.cuesKept).push_back(stick);
        }
        // The store's own decision on correcting the cue timing: it leaves
        // strays out of both sides for this comparison too. (Its merge
        // rule above, takeIncomingCues and the conflict, still compares
        // its stored list as it is, strays and all.)
        proposal.cueTimingCorrected = !proposal.cuesOffered
            && cuesWithMisreadTimingCorrected(stick, stickCues, storedCues, stored->storedEngineCueShiftMs, toleranceMs)
                   .has_value();

        // ---- rating ----
        proposal.ratingConflict = stick.rating && stored->rating && *stick.rating != *stored->rating;
        proposal.ratingOffered = offers(storedAt.rating, amongCopies.rating, [&](std::int64_t now, std::int64_t then) {
            return takeIncomingRating(stick.rating, stored->rating, now, then);
        }, [&](const Track &other) { return other.rating == stored->rating; });

        // ---- comment ----
        proposal.commentConflict =
            !stick.comment.empty() && !stored->comment.empty() && stick.comment != stored->comment;
        proposal.commentOffered = offers(storedAt.comment, amongCopies.comment, [&](std::int64_t now, std::int64_t then) {
            return takeIncomingComment(stick.comment, stored->comment, now, then);
        }, [&](const Track &other) { return other.comment == stored->comment; });

        // ---- genre ----
        // None backed up and one backed up as none are both a blank to fill.
        if (const std::optional<std::string> genre = genreForBackup(stick)) {
            const std::string storedGenre = stored->genreUnread ? std::string() : stored->genre;
            proposal.genreConflict = !genre->empty() && !storedGenre.empty()
                && !(sameGenre ? sameGenre(*genre, storedGenre) : *genre == storedGenre);
            proposal.genreOffered = offers(storedAt.genre, amongCopies.genre, [&](std::int64_t now, std::int64_t then) {
                return takeIncomingGenre(*genre, storedGenre, now, then, sameGenre);
            }, [&](const Track &other) {
                const std::string its = genreForBackup(other).value_or(std::string());
                return sameGenre ? sameGenre(its, storedGenre) : its == storedGenre;
            });
        }

        // ---- play count ----
        proposal.playCountOffered =
            takeIncomingPlayCount(stick.playCount, stored->playCount, stickModifiedAt, storedAt.playCount);

        // ---- what goes for it, and whose it is ----
        proposal.replaced = replacedByBackup(stick, split, *stored,
                                             {.cues = proposal.cuesOffered,
                                              .engineCues = proposal.engineCuesOffered,
                                              .rating = proposal.ratingOffered,
                                              .comment = proposal.commentOffered,
                                              .playCount = proposal.playCountOffered,
                                              .genre = proposal.genreOffered,
                                              .unsure = unsure},
                                             origins, sameGenre);
        proposal.replaced.amongCopies = amongCopies;

        // ---- playlist membership ----
        // Compared as a set of names, which is what store() writes and
        // all the store shows. Position within a playlist rides along
        // and is not worth listing a track for on its own.
        proposal.playlistsOffered = !playlistsUnread && !stick.playlists.empty() && !playlistNamesEqual(stick, *stored);
        proposal.replaced.playlists = proposal.playlistsOffered && !origins.lastFromThisStick.contains(stored->sourceId)
            && std::any_of(stored->playlists.begin(), stored->playlists.end(), [&](const PlaylistMembership &old) {
                   return std::none_of(stick.playlists.begin(), stick.playlists.end(),
                                       [&](const PlaylistMembership &now) { return now.name == old.name; });  // path-ok: the backup keeps names only
               });

        // ---- cover art ----
        // Only into a gap, mirroring store(), which does not re-hash an
        // image it already has.
        proposal.artworkOffered = stored->artworkPath.empty() && !stick.artworkPath.empty();

        // ---- the fields the software wrote ----
        proposal.identityRefresh = identityWouldChange(stick, *stored);

        if (proposal.offersAnything()) {
            plan.proposals.push_back(std::move(proposal));
        } else {
            plan.alreadyCurrent++;
            currentStoredIds.insert(stored->sourceId);
        }
    }

    // The store keeps one row per recording. Two files on the stick that
    // are one recording -- matched to the same stored row, or both new
    // under the same artist, title and length -- used to be offered one
    // each; storing both left the row holding whichever went last, so the
    // next plan offered the other again, on every run. One is offered: the
    // one with the most cues, as the richest copy. When a copy is already
    // current, another is offered only if it adds cues beyond what the
    // store holds -- cues set on that copy since are real work to keep, and
    // once stored that copy is the current one, so the list still settles --
    // or has something to ask: no copy has what is stored then, and what is
    // taken is that copy's, so it settles too.
    const auto recordingOf = [](const MetadataBackupProposal &p) -> std::string {
        if (!p.storedId.empty()) {
            return "stored:" + p.storedId;
        }
        const auto key = titleArtistKey(p.stickTrack);
        if (!key || p.stickTrack.durationSeconds <= 0.0) {
            return {};  // nothing that safely names one recording
        }
        return "new:" + *key + "|" + std::to_string(std::lround(p.stickTrack.durationSeconds));
    };
    // A copy whose length cannot be read slips past both rules above:
    // matchTracks never pairs it while its key names another track on the
    // stick, so it arrives as new, and recordingOf() has no length to name
    // it by. Nothing tells whether it is another copy of a stored recording
    // or a recording of its own (the radio edit beside the extended mix),
    // and store() gives it a row of its own. So it is offered until the
    // store holds what it carries -- a row under its key with its cues, its
    // rating and its comment -- and counted as another copy after that.
    // Without cues only a row stored without a length qualifies: any row
    // "holds" no cues, and folding into that one kept a real recording out
    // of the store for good. Offering it once and folding it afterwards is
    // what makes the list settle.
    std::map<std::string, int> stickCountByKey;
    std::map<std::string, std::vector<const Track *>> storedByKey;
    for (const Track &stick : stickTracks) {
        if (const auto key = titleArtistKey(stick)) {
            stickCountByKey[*key]++;
        }
    }
    for (const Track &stored : storedTracks) {
        if (const auto key = titleArtistKey(stored)) {
            storedByKey[*key].push_back(&stored);
        }
    }
    const auto anotherCopyWithoutLength = [&](const MetadataBackupProposal &p) {
        if (!p.isNew || p.stickTrack.durationSeconds > 0.0) {
            return false;
        }
        const auto key = titleArtistKey(p.stickTrack);
        if (!key || stickCountByKey[*key] < 2) {
            return false;
        }
        const auto rows = storedByKey.find(*key);
        if (rows == storedByKey.end()) {
            return false;
        }
        const Track &copy = p.stickTrack;
        return std::any_of(rows->second.begin(), rows->second.end(), [&](const Track *row) {
            const bool holdsIt =
                cueSetsEqual(row->cues, splitCues(copy, row->cues, row->engineCues).cues, cueToleranceMsFor(row->bpm, copy.bpm)) && row->rating == copy.rating && row->comment == copy.comment;
            return holdsIt && (!copy.cues.empty() || row->durationSeconds <= 0.0);
        });
    };

    std::vector<MetadataBackupProposal> kept;
    std::map<std::string, std::size_t> keptAt;
    for (auto &proposal : plan.proposals) {
        if (anotherCopyWithoutLength(proposal)) {
            plan.otherCopies++;
            continue;
        }
        const std::string recording = recordingOf(proposal);
        if (!recording.empty()) {
            const bool addsCues =
                proposal.cuesOffered && static_cast<int>(proposal.stickTrack.cues.size()) - proposal.engineCueCount > proposal.storedCueCount;
            if (!proposal.storedId.empty() && currentStoredIds.contains(proposal.storedId) && !addsCues
                && !proposal.replaced.orderUnknown) {
                plan.otherCopies++;
                continue;
            }
            const auto it = keptAt.find(recording);
            if (it != keptAt.end()) {
                if (proposal.stickTrack.cues.size() > kept[it->second].stickTrack.cues.size()) {
                    kept[it->second] = std::move(proposal);
                }
                plan.otherCopies++;
                continue;
            }
            keptAt.emplace(recording, kept.size());
        }
        kept.push_back(std::move(proposal));
    }
    plan.proposals = std::move(kept);

    return plan;
}

}  // namespace seabass::domain
