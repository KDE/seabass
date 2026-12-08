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

bool isOnPad(const CuePoint &cue, int pad)
{
    return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad;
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
    if (padsOpen() || cuesFor(row.format).empty()) {
        return false;
    }
    // A write goes to both of rekordbox's libraries.
    if (cuesOnlyTo.empty() && row.format != "engine" && !rekordboxTakesCues()) {
        return false;
    }
    // An analysis is not restored over files whose cues could not be read.
    return !cueFileGone.count(rowKey(row))
        || (withAnalysis && !row.cuesDamaged && analysis.bringsCueFile(row.analysisFile));
}

std::vector<CuePoint> MetadataRestoreProposal::cuesFor(const std::string &format) const
{
    std::vector<CuePoint> out = cues;
    std::vector<CuePoint> engines = engineCues;
    if (answer != PadAnswer::Open) {
        for (const PadDifference &pad : padsThatDiffer()) {
            const auto onPad = [&](const CuePoint &cue) { return isOnPad(cue, pad.backup.hotCueNumber); };
            std::erase_if(engines, onPad);
            if (answer == PadAnswer::Engine) {
                std::erase_if(out, onPad);
                out.push_back(pad.engine);
            }
        }
    }
    return format == "engine" ? withEngineCues(std::move(out), engines) : out;
}

std::vector<MetadataRestoreProposal::PadDifference> MetadataRestoreProposal::padsThatDiffer() const
{
    const auto &rows = stickTrack.catalogRows;
    const auto isEngine = [](const CatalogRowRef &row) { return row.format == "engine"; };
    std::vector<PadDifference> differ;
    if (std::none_of(rows.begin(), rows.end(), isEngine)) {
        return differ;
    }
    const bool engineAlone = std::all_of(rows.begin(), rows.end(), isEngine);
    for (int pad = 1; pad <= 8; ++pad) {
        const auto onPad = [&](const CuePoint &cue) { return isOnPad(cue, pad); };
        const auto mine = std::find_if(cues.begin(), cues.end(), onPad);
        std::vector<CuePoint> theirs;
        for (const CatalogRowRef &row : rows) {
            if (isEngine(row)) {
                for (CuePoint cue : row.cues) {
                    if (onPad(cue)) {
                        // `cues` from an Engine library carry that one's shift.
                        const double shiftMs = cuesEngineShiftMs ? *cuesEngineShiftMs - row.cueTimelineShiftMs : 0.0;
                        cue.positionMs += shiftMs;
                        cue.loopEndMs += cue.isLoop ? shiftMs : 0.0;
                        theirs.push_back(std::move(cue));
                    }
                }
            }
        }
        const bool knownApart = std::any_of(engineCues.begin(), engineCues.end(), onPad);
        if (theirs.empty()) {
            std::copy_if(engineCues.begin(), engineCues.end(), std::back_inserter(theirs), onPad);
        }
        // On a stick with Engine alone, another place is an older or newer
        // one of Engine's own, unless the backup knows better.
        if (mine == cues.end() || theirs.empty() || (engineAlone && !knownApart)
            || std::any_of(theirs.begin(), theirs.end(), [&](const CuePoint &cue) { return everyCueIn({cue}, cues, cuesToleranceMs); })) {
            continue;
        }
        const auto rekordboxHas = [&](const CuePoint &cue) {
            return std::any_of(rows.begin(), rows.end(), [&](const CatalogRowRef &row) {
                return !isEngine(row) && everyCueIn({cue}, row.cues, cuesToleranceMs);
            });
        };
        if (!rekordboxHas(theirs.front())) {
            differ.push_back({*mine, theirs.front(), knownApart || rekordboxHas(*mine)});
        }
    }
    return differ;
}

bool MetadataRestoreProposal::padsOpen() const
{
    return cuesOffered && answer == PadAnswer::Open && !padsThatDiffer().empty();
}

bool MetadataRestoreProposal::rekordboxTakesCues() const
{
    const std::vector<PadDifference> differ = padsThatDiffer();
    const auto rest = [&](std::vector<CuePoint> list) {
        std::erase_if(list, [&](const CuePoint &cue) {
            return std::any_of(differ.begin(), differ.end(),
                               [&](const PadDifference &pad) { return isOnPad(cue, pad.backup.hotCueNumber); });
        });
        return list;
    };
    const std::vector<CuePoint> backup = cuesFor("rekordbox");
    bool gains = false;
    for (const CatalogRowRef &row : stickTrack.catalogRows) {
        if (row.format == "engine") {
            continue;
        }
        const std::vector<CuePoint> now = withoutJunkCues(row.cues);
        if (takeIncomingCues(rest(backup), rest(now), storedAt, stickModifiedAt, cuesToleranceMs)) {
            gains = true;
        } else if (!cueSetsEqual(rest(backup), rest(now), cuesToleranceMs)) {
            return false;
        } else {
            gains = gains || !cueSetsEqual(backup, now, cuesToleranceMs);
        }
    }
    return gains;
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
        || everyCueIn(splitCues(stickTrack, cues, engineCues).cues, cues, cuesToleranceMs)) {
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
        cuesConflict = true;
    }
}

bool MetadataRestoreProposal::replacesUnreadCues(bool withAnalysis) const
{
    return std::any_of(stickTrack.catalogRows.begin(), stickTrack.catalogRows.end(), [&](const CatalogRowRef &row) {
        return row.cuesDamaged && row.format != "engine" && cuesGoTo(row, withAnalysis);
    });
}

std::vector<CuePoint> MetadataRestoreProposal::cuesShown() const
{
    const auto &rows = stickTrack.catalogRows;
    std::vector<CuePoint> most = rows.empty() ? cues : std::vector<CuePoint>{};
    for (const CatalogRowRef &row : rows) {
        if (cuesOnlyTo.empty() ? row.format == "engine" || rekordboxTakesCues() : cuesOnlyTo.count(rowKey(row)) != 0) {
            std::vector<CuePoint> gets = cuesFor(row.format);
            if (gets.size() > most.size()) {
                most = std::move(gets);
            }
        }
    }
    return most;
}

int MetadataRestoreProposal::cuesAdded() const
{
    if (!cuesOffered) {
        return 0;
    }
    const int after = static_cast<int>(cues.size());
    if (!cuesOnlyTo.empty()) {
        return cuesWritten();  // those libraries have none now
    }
    // Against the cues that count: a stick whose three cues are all
    // strays gains every cue this writes, and saying "adds 1" because it
    // had three of something the write drops is the wrong number.
    if (withoutJunkCues(stickTrack.cues).empty()) {
        return cuesWritten();
    }
    const int before = static_cast<int>(splitCues(stickTrack, cues, engineCues).cues.size());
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
        if (cuesOnlyTo.empty() ? row.format != "engine" && !rekordboxTakesCues() : !cuesOnlyTo.count(rowKey(row))) {
            continue;
        }
        int replaced = 0;
        writtenOverStartCues(row.cues, cuesFor(row.format), row.format == "engine", &replaced);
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
        std::vector<CuePoint> storedCues = withoutJunkCues(stored->cues);
        // What the backup knows as Engine's alone and rekordbox has here is
        // not Engine's alone.
        for (const CuePoint &cue : stored->engineCues) {
            const double toleranceMs = cueToleranceMsFor(stick->bpm, stored->bpm);
            if (std::any_of(stick->catalogRows.begin(), stick->catalogRows.end(),
                            [&](const CatalogRowRef &row) {
                                return row.format != "engine" && everyCueIn({cue}, row.cues, toleranceMs);
                            })
                && (cue.kind == CuePoint::Kind::Memory
                    || std::none_of(storedCues.begin(), storedCues.end(),
                                    [&](const CuePoint &other) { return isOnPad(other, cue.hotCueNumber); }))) {
                storedCues.push_back(cue);
            }
        }
        const std::vector<CuePoint> stickCues = splitCues(*stick, storedCues, stored->engineCues).cues;
        proposal.engineCues = stored->engineCues;
        proposal.storedAt = storedAt;
        proposal.stickModifiedAt = stickModifiedAt;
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

        // Engine lost its cues, and the backup knows the ones it alone had.
        if (!unread && !proposal.cuesOffered && !proposal.cuesConflict && !stored->engineCues.empty()) {
            for (const CatalogRowRef &row : stick->catalogRows) {
                if (row.format == "engine" && withoutJunkCues(row.cues).empty()) {
                    proposal.cuesOnlyTo.insert(MetadataRestoreProposal::rowKey(row));
                }
            }
            if (!proposal.cuesOnlyTo.empty()) {
                proposal.cuesOffered = true;
                proposal.cues = storedCues;
                proposal.cuesEngineShiftMs = stored->storedEngineCueShiftMs;
            }
        }
        // Neither of rekordbox's libraries may lose a cue the fold hid.
        const auto &rows = stick->catalogRows;
        if (proposal.cuesOffered && proposal.cuesOnlyTo.empty() && !rows.empty() && !proposal.rekordboxTakesCues()
            && std::none_of(rows.begin(), rows.end(), [](const CatalogRowRef &row) { return row.format == "engine"; })) {
            proposal.cuesOffered = proposal.cuesFillAGap = false;
            proposal.cues.clear();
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
