// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/library_consistency.hpp"

#include <algorithm>
#include <set>

#include "domain/duplicate_cue_consolidation.hpp"
#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

std::vector<LibraryConsistencyIssue> LibraryConsistencyChecker::check(const std::vector<Track> &healthyTracks,
                                                                        const std::vector<Track> &brokenTracks)
{
    std::set<std::string> brokenIds;
    for (const auto &t : brokenTracks) {
        brokenIds.insert(t.sourceId);
    }

    std::vector<Track> all = healthyTracks;
    all.insert(all.end(), brokenTracks.begin(), brokenTracks.end());
    std::vector<DuplicateGroup> groups = DuplicateTrackFinder::find(all);

    std::vector<LibraryConsistencyIssue> issues;
    std::set<std::string> handledBrokenIds;

    for (auto &group : groups) {
        std::vector<Track> brokenInGroup;
        std::vector<Track> healthyInGroup;
        for (const auto &t : group.tracks) {
            (brokenIds.count(t.sourceId) ? brokenInGroup : healthyInGroup).push_back(t);
        }
        if (brokenInGroup.empty()) {
            continue;  // no broken tracks here, irrelevant to this checker
        }
        for (const auto &t : brokenInGroup) {
            handledBrokenIds.insert(t.sourceId);
        }

        if (healthyInGroup.empty()) {
            // Every copy in this group is broken, nothing to survive
            // onto, even though DuplicateTrackFinder still recognized
            // them as copies of the same song.
            LibraryConsistencyIssue issue;
            issue.kind = LibraryConsistencyIssue::Kind::Missing;
            issue.brokenGroup = std::move(brokenInGroup);
            issues.push_back(std::move(issue));
            continue;
        }

        // More than one healthy row matching the same broken row(s)
        // would itself be a duplicate Clean Up should have already
        // consolidated. Picking the first is a reasonable, clearly-
        // logged simplification rather than fabricating a merge across
        // multiple healthy candidates.
        Track survivor = healthyInGroup.front();

        ConsolidationPlan cuePlan = DuplicateCueConsolidator::plan(group);
        LibraryConsistencyIssue issue;
        // The broken rows' files are gone, so their audio can never be
        // lined up with the survivor's, and the survivor is always another
        // file: a cue of theirs has no known place on it (DuplicateGroup::
        // cueShiftsMeasured). When a broken row carries cues worth keeping
        // that the survivor does not already hold as they stand, the row
        // goes to a person like a conflict, rather than having them copied
        // over unmoved or thrown away with the row. A row whose cues the
        // survivor holds already (a file moved, its old row left behind)
        // crosses nothing and is repaired as before.
        const std::vector<CuePoint> survivorCues = withoutJunkCues(survivor.cues);
        bool brokenAddsCues = false;
        for (const auto &t : brokenInGroup) {
            const std::vector<CuePoint> cues = withoutJunkCues(t.cues);
            brokenAddsCues = brokenAddsCues
                || (!cues.empty() && !cueSetsEqual(survivorCues, cues, cueToleranceMsFor(survivor.bpm, t.bpm)));
        }
        const bool cuesWouldCross = cuePlan.kind == ConsolidationPlan::Kind::Unaligned && brokenAddsCues;
        issue.brokenGroup = std::move(brokenInGroup);
        issue.survivor = survivor;
        // Cues that could not be read may be ones the survivor lacks.
        const bool cuesUnknown = std::any_of(group.tracks.begin(), group.tracks.end(),
                                             [](const Track &t) { return t.cuesDamaged; });
        if (cuePlan.kind == ConsolidationPlan::Kind::Conflict || cuesWouldCross || cuesUnknown) {
            issue.kind = LibraryConsistencyIssue::Kind::Conflict;
            issue.cuesCannotBeLinedUp = cuesWouldCross;
        } else {
            issue.kind = LibraryConsistencyIssue::Kind::Repairable;
            // Only a real write if the authoritative cue set turned out
            // to live on a broken sibling rather than the survivor
            // itself. When the survivor is already the (or an
            // equally-)cued copy, there's nothing to merge onto it.
            if (cuePlan.kind == ConsolidationPlan::Kind::Unambiguous && cuePlan.source &&
                cuePlan.source->sourceId != survivor.sourceId) {
                issue.survivorCues = cuePlan.source->cues;
                issue.survivorCuesFrom = cuePlan.source->sourceId;
            }
        }
        issues.push_back(std::move(issue));
    }

    // Any broken track DuplicateTrackFinder didn't group with anything
    // at all (no filename or title+artist+duration match, healthy or
    // broken), a lone broken row, no candidate anywhere in this
    // catalog.
    for (const auto &t : brokenTracks) {
        if (!handledBrokenIds.count(t.sourceId)) {
            LibraryConsistencyIssue issue;
            issue.kind = LibraryConsistencyIssue::Kind::Missing;
            issue.brokenGroup = {t};
            issues.push_back(std::move(issue));
        }
    }

    return issues;
}

}  // namespace seabass::domain
