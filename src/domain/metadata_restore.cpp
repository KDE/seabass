// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/metadata_restore.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <iterator>
#include <map>
#include <set>
#include <tuple>

#include "domain/junk_cue.hpp"

#include "domain/metadata_merge.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

namespace
{

bool rekordboxHasReadableCues(const Track &track)
{
    return std::any_of(track.catalogRows.begin(), track.catalogRows.end(), [](const CatalogRowRef &row) {
        return row.format != "engine" && !row.cuesDamaged && !row.cues.empty();
    });
}

}  // namespace

std::vector<CuePoint> withNamesAndColoursNow(std::vector<CuePoint> cues, const std::vector<CuePoint> &now, double toleranceMs)
{
    // The nearest pairs first: two memory cues can be within the tolerance.
    std::vector<std::tuple<double, std::size_t, std::size_t>> pairs;
    for (std::size_t i = 0; i < cues.size(); ++i) {
        for (std::size_t j = 0; j < now.size(); ++j) {
            if (now[j].kind == cues[i].kind
                && (cues[i].kind != CuePoint::Kind::Hot || now[j].hotCueNumber == cues[i].hotCueNumber)
                && sameCuePlace(now[j], cues[i], toleranceMs)) {
                pairs.emplace_back(std::abs(now[j].positionMs - cues[i].positionMs), i, j);
            }
        }
    }
    std::sort(pairs.begin(), pairs.end());
    std::vector<bool> done(cues.size(), false);
    std::vector<bool> used(now.size(), false);
    for (const auto &[apart, i, j] : pairs) {
        if (done[i] || used[j]) {
            continue;
        }
        done[i] = used[j] = true;
        const bool lost = now[j].bareSeabassEntry;
        if (!lost || !withoutTrailingNuls(now[j].comment).empty()) {
            cues[i].comment = now[j].comment;
        }
        if (!lost || !now[j].color.empty()) {
            cues[i].color = now[j].color;
        }
    }
    return cues;
}

bool RestoreAnalysisOffer::bringsCueFile(const std::string &analyzePath) const
{
    return offered() && std::any_of(parts.begin(), parts.end(), [&](const Part &part) {
               return part.cueFile && part.analyzePath == analyzePath;
           });
}

bool MetadataRestoreProposal::writesRow(const CatalogRowRef &row) const
{
    return row.format != "onelibrary"
           || std::none_of(stickTrack.catalogRows.begin(), stickTrack.catalogRows.end(),
                           [](const CatalogRowRef &other) { return other.format == "rekordbox"; });
}

bool MetadataRestoreProposal::cuesGoTo(const CatalogRowRef &row, bool withAnalysis) const
{
    if (!cuesOffered || !writesRow(row) || (!cuesOnlyTo.empty() && !cuesOnlyTo.count(rowKey(row)))) {
        return false;
    }
    // An analysis is not restored over files whose cues could not be read.
    return !cueFileGone.count(rowKey(row))
        || (withAnalysis && !row.cuesDamaged && analysis.bringsCueFile(row.analysisFile));
}

bool MetadataRestoreProposal::metadataGoes(bool withAnalysis) const
{
    if (ratingOffered || commentOffered) {
        return true;
    }
    const auto &rows = stickTrack.catalogRows;
    return cuesOffered && (rows.empty() || std::any_of(rows.begin(), rows.end(), [&](const CatalogRowRef &row) {
               return cuesGoTo(row, withAnalysis);
           }));
}

void MetadataRestoreProposal::offerCuesWhereLost()
{
    if (cuesOffered || cuesConflict || cues.empty()) {
        return;
    }
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (writesRow(row) && cueFileGone.count(rowKey(row)) && analysis.bringsCueFile(row.analysisFile)) {
            cuesOnlyTo.insert(rowKey(row));
        }
    }
    cuesOffered = cuesOfferedWithAnalysis = !cuesOnlyTo.empty();
}

void MetadataRestoreProposal::keepNewerCuesElsewhere()
{
    if (!cuesOffered || !cuesOnlyTo.empty()
        || everyCueIn(withoutJunkCues(stickTrack.cues), cues, cuesToleranceMs)) {
        return;
    }
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (writesRow(row) && cueFileGone.count(rowKey(row))) {
            cuesOnlyTo.insert(rowKey(row));
        }
    }
    // Not while rekordbox's other library has cues in a file of its own: a
    // write to the one goes into the other.
    if (!cuesOnlyTo.empty() && rekordboxHasReadableCues(stickTrack)) {
        cuesOnlyTo.clear();
        cues.clear();
        cuesOffered = false;
    }
}

bool MetadataRestoreProposal::replacesUnreadCues(bool withAnalysis) const
{
    return std::any_of(stickTrack.catalogRows.begin(), stickTrack.catalogRows.end(), [&](const CatalogRowRef &row) {
        return row.cuesDamaged && row.format != "engine" && cuesGoTo(row, withAnalysis);
    });
}

int MetadataRestoreProposal::cuesAdded() const
{
    if (!cuesOffered) {
        return 0;
    }
    const int after = static_cast<int>(cues.size());
    if (!cuesOnlyTo.empty()) {
        return after;  // those libraries have none now
    }
    // Against the cues that count: a stick whose three cues are all
    // strays gains every cue this writes, and saying "adds 1" because it
    // had three of something the write drops is the wrong number.
    const int before = static_cast<int>(withoutJunkCues(stickTrack.cues).size());
    return after > before ? after - before : 0;
}

std::vector<CuePoint> MetadataRestoreProposal::cuesNowOn(const std::string &format, const std::string &sourceId) const
{
    if (stickTrack.catalogRows.empty()) {
        return stickTrack.cues;
    }
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (row.format == format && row.sourceId == sourceId) {
            return row.cues;
        }
    }
    return {};
}

int MetadataRestoreProposal::startCuesReplaced() const
{
    int most = 0;
    if (!cuesOffered) {
        return most;
    }
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (!cuesOnlyTo.empty() && !cuesOnlyTo.count(rowKey(row))) {
            continue;
        }
        int replaced = 0;
        writtenOverStartCues(row.cues, cues, row.format == "engine", &replaced);
        most = std::max(most, replaced);
    }
    return most;
}

std::vector<MetadataRestoreProposal> planMetadataRestore(const std::vector<Track> &stickTracks,
                                                          const std::vector<Track> &storedTracks,
                                                          std::int64_t stickModifiedAt, bool everyMatch)
{
    std::vector<MetadataRestoreProposal> proposals;

    // An Engine streaming link is no file on this stick and has no
    // catalog row a restore could write (collapseCatalogRows), and the
    // store never takes one in. Left out before matching, so a stored
    // track still finds the local copy of the same recording.
    std::vector<Track> restorable;
    restorable.reserve(stickTracks.size());
    std::copy_if(stickTracks.begin(), stickTracks.end(), std::back_inserter(restorable),
                 [](const Track &track) { return track.streamingSource.empty(); });

    for (const auto &[stick, stored] : matchTracks(restorable, storedTracks)) {
        MetadataRestoreProposal proposal;
        proposal.stickTrack = *stick;
        proposal.storedId = stored->sourceId;
        proposal.artworkPath = stored->artworkPath;
        for (const auto &member : stored->playlists) {
            if (std::find(proposal.storedPlaylists.begin(), proposal.storedPlaylists.end(), member.name)
                == proposal.storedPlaylists.end()) {
                proposal.storedPlaylists.push_back(member.name);
            }
        }

        // The store is the incoming side here and the stick the existing
        // one, the mirror image of what MetadataStore::store() does with
        // the same three functions. One rule, applied from both ends.
        const std::int64_t storedAt = stored->metadataModifiedAt;

        // ---- cues ----
        //
        // Neither side's stray cues take part. A memory cue at 0:00 is a
        // fault (domain/junk_cue.hpp), so the store must not offer one
        // back -- older backups were taken before this was filtered on
        // the way in and still hold them -- and a stick carrying nothing
        // but strays is a stick with no cues, which is a gap to fill
        // rather than a conflict to weigh. What the restore writes is a
        // whole cue list, so a single stray left in it would be written
        // back with the rest.
        const std::vector<CuePoint> storedCues = withoutJunkCues(stored->cues);
        const std::vector<CuePoint> stickCues = withoutJunkCues(stick->cues);
        // Half a beat when both copies know the tempo, else the fallback;
        // a loop only ever equals a loop (domain::sameCuePlace).
        const double toleranceMs = cueToleranceMsFor(stick->bpm, stored->bpm);
        proposal.cuesToleranceMs = toleranceMs;
        proposal.cuesFillAGap = stickCues.empty() && !storedCues.empty();
        proposal.cuesConflict =
            !stickCues.empty() && !storedCues.empty() && !cueSetsEqual(stickCues, storedCues, toleranceMs);
        // With a library whose cues could not be read (#263), what the others
        // have may be newer than the backup however few they are: only that
        // library gets the backup's.
        const bool unread = stick->cuesDamaged
            || std::any_of(stick->catalogRows.begin(), stick->catalogRows.end(),
                           [](const CatalogRowRef &row) { return row.cuesDamaged; });
        if (!unread && takeIncomingCues(storedCues, stickCues, storedAt, stickModifiedAt, toleranceMs)) {
            proposal.cuesOffered = true;
            proposal.cues = storedCues;
            proposal.cuesEngineShiftMs = stored->storedEngineCueShiftMs;
        } else if (everyMatch && !proposal.cuesConflict) {
            proposal.cues = storedCues;
            proposal.cuesEngineShiftMs = stored->storedEngineCueShiftMs;
        }

        // Not Engine: nothing writes to a row with a damaged blob. And not
        // while rekordbox's other library has cues that can be read, in a
        // file of its own: a write to the one goes into the other.
        if (unread && !storedCues.empty() && !rekordboxHasReadableCues(*stick)) {
            for (const CatalogRowRef &row : stick->catalogRows) {
                if (row.cuesDamaged && row.format != "engine" && proposal.writesRow(row)) {
                    proposal.cuesOnlyTo.insert(MetadataRestoreProposal::rowKey(row));
                }
            }
            if (!proposal.cuesOnlyTo.empty()) {
                proposal.cuesOffered = true;
                proposal.cues = storedCues;
                proposal.cuesEngineShiftMs = stored->storedEngineCueShiftMs;
            }
        }

        // ---- rating ----
        proposal.ratingConflict = stick->rating && stored->rating && *stick->rating != *stored->rating;
        if (takeIncomingRating(stored->rating, stick->rating, storedAt, stickModifiedAt)) {
            proposal.ratingOffered = true;
            proposal.rating = stored->rating;
        }

        // ---- comment ----
        proposal.commentConflict =
            !stick->comment.empty() && !stored->comment.empty() && stick->comment != stored->comment;
        if (takeIncomingComment(stored->comment, stick->comment, storedAt, stickModifiedAt)) {
            proposal.commentOffered = true;
            proposal.comment = stored->comment;
        }

        if (everyMatch || proposal.offersAnything()) {
            proposals.push_back(std::move(proposal));
        }
    }
    return proposals;
}

std::string restoreSourceKey(const MetadataRestoreProposal &proposal)
{
    if (!proposal.resolvedLibraryId.empty()) {
        return "id:" + proposal.resolvedLibraryId;
    }
    if (!proposal.storedFromLibraryId.empty()) {
        return "id:" + proposal.storedFromLibraryId;
    }
    if (!proposal.storedFrom.empty()) {
        return "label:" + proposal.storedFrom;
    }
    // Not empty: that is MetadataRestoreScope's "every stick".
    return "unknown";
}

void resolveRestoreSources(std::vector<MetadataRestoreProposal> &proposals,
                           const RecordedIdsByLabel &recordedIdsByLabel)
{
    for (auto &proposal : proposals) {
        proposal.resolvedLibraryId.clear();
        proposal.sourceIdNotRecorded = false;
        if (!proposal.storedFromLibraryId.empty() || proposal.storedFrom.empty()) {
            continue;
        }
        const auto found = recordedIdsByLabel.find(proposal.storedFrom);
        if (found == recordedIdsByLabel.end() || found->second.empty()) {
            continue;
        }
        if (found->second.size() == 1) {
            proposal.resolvedLibraryId = *found->second.begin();
        } else {
            proposal.sourceIdNotRecorded = true;
        }
    }
}

std::vector<std::string> restorePlaylistsOf(const MetadataRestoreProposal &proposal)
{
    std::vector<std::string> names = proposal.storedPlaylists;
    for (const auto &member : proposal.stickTrack.playlists) {
        if (std::find(names.begin(), names.end(), member.name) == names.end()) {
            names.push_back(member.name);
        }
    }
    return names;
}

bool proposalInRestoreScope(const MetadataRestoreProposal &proposal, const MetadataRestoreScope &scope)
{
    if (!scope.sourceKey.empty() && restoreSourceKey(proposal) != scope.sourceKey) {
        return false;
    }
    if (!scope.playlist.empty()) {
        const auto names = restorePlaylistsOf(proposal);
        if (std::find(names.begin(), names.end(), scope.playlist) == names.end()) {
            return false;
        }
    }
    return true;
}

std::vector<MetadataRestoreSource> restoreSources(const std::vector<MetadataRestoreProposal> &proposals)
{
    std::vector<MetadataRestoreSource> sources;
    std::map<std::string, std::size_t> indexByKey;
    for (const auto &proposal : proposals) {
        const std::string key = restoreSourceKey(proposal);
        auto found = indexByKey.find(key);
        if (found == indexByKey.end()) {
            MetadataRestoreSource source{key, proposal.storedFrom, 0};
            found = indexByKey.emplace(key, sources.size()).first;
            sources.push_back(std::move(source));
        }
        sources[found->second].proposalCount++;
        // As resolveRestoreSources() decided it, never recounted here:
        // after a save the rows left say nothing about the sticks whose
        // rows landed.
        sources[found->second].idNotRecorded =
            sources[found->second].idNotRecorded || proposal.sourceIdNotRecorded;
    }
    std::sort(sources.begin(), sources.end(), [](const MetadataRestoreSource &a, const MetadataRestoreSource &b) {
        return std::tie(a.label, a.key) < std::tie(b.label, b.key);
    });
    return sources;
}

std::map<std::string, int> restorePlaylistCounts(const std::vector<MetadataRestoreProposal> &proposals,
                                                 const std::string &sourceKey)
{
    std::map<std::string, int> counts;
    const MetadataRestoreScope scope{sourceKey, {}};
    for (const auto &proposal : proposals) {
        if (!proposalInRestoreScope(proposal, scope)) {
            continue;
        }
        for (const auto &name : restorePlaylistsOf(proposal)) {
            counts[name]++;
        }
    }
    return counts;
}

}  // namespace seabass::domain
