// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/library_consistency.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <set>

#include "domain/duplicate_cue_consolidation.hpp"
#include "domain/cue_tolerance.hpp"
#include "domain/junk_cue.hpp"
#include "domain/track_matching.hpp"

namespace seabass::domain
{

namespace
{

bool sameFileName(const std::string &a, const std::string &b)
{
    return !a.empty() && std::equal(a.begin(), a.end(), b.begin(), b.end(), [](unsigned char x, unsigned char y) {
        return std::tolower(x) == std::tolower(y);
    });
}

// The size the library records. Device Library Plus holds it in
// fileSizeBytes; for a file that is gone nothing else can have filled that.
std::uint64_t recordedSize(const Track &t)
{
    return t.catalogFileBytes != 0 ? t.catalogFileBytes : t.fileSizeBytes;
}

// The one copy every missing row points at by file name, and by size where
// the library records it. A guess is not made: none, or two, is nullopt.
std::optional<std::size_t> namedCopy(const std::vector<Track> &broken, const std::vector<std::vector<Track>> &copies)
{
    std::optional<std::size_t> chosen;
    for (const auto &gone : broken) {
        std::optional<std::size_t> found;
        for (std::size_t i = 0; i < copies.size(); ++i) {
            const bool matches = std::any_of(copies[i].begin(), copies[i].end(), [&gone](const Track &row) {
                return sameFileName(gone.filename, row.filename)
                    && (recordedSize(gone) == 0 || recordedSize(gone) == recordedSize(row));
            });
            if (!matches) {
                continue;
            }
            if (found) {
                return std::nullopt;
            }
            found = i;
        }
        if (!found || (chosen && chosen != found)) {
            return std::nullopt;
        }
        chosen = found;
    }
    return chosen;
}

}  // namespace

void LibraryConsistencyChecker::chooseCopy(LibraryConsistencyIssue &issue, std::size_t copy)
{
    const std::vector<Track> &rows = issue.copies.at(copy);
    const Track &survivor = rows.front();

    // Only what this repair touches: a copy not chosen keeps its own cues.
    DuplicateGroup group;
    group.tracks = rows;
    group.tracks.insert(group.tracks.end(), issue.brokenGroup.begin(), issue.brokenGroup.end());

    const ConsolidationPlan cuePlan = DuplicateCueConsolidator::plan(group);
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
    for (const auto &t : issue.brokenGroup) {
        const std::vector<CuePoint> cues = withoutJunkCues(t.cues);
        brokenAddsCues = brokenAddsCues
            || (!cues.empty() && !cueSetsEqual(survivorCues, cues, cueToleranceMsFor(survivor.bpm, t.bpm)));
    }
    const bool cuesWouldCross = cuePlan.kind == ConsolidationPlan::Kind::Unaligned && brokenAddsCues;
    // Cues that could not be read may be ones the survivor lacks.
    const bool cuesUnknown = std::any_of(group.tracks.begin(), group.tracks.end(),
                                         [](const Track &t) { return t.cuesDamaged; });

    issue.survivor = survivor;
    issue.survivorCues.clear();
    issue.survivorCuesFrom.clear();
    issue.cuesCannotBeLinedUp = false;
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
    issue.heldBack.clear();
    if (issue.kind == LibraryConsistencyIssue::Kind::Repairable && copy < issue.copiesHeldBack.size()
        && !issue.copiesHeldBack[copy].empty()) {
        issue.kind = LibraryConsistencyIssue::Kind::Held;
        issue.heldBack = issue.copiesHeldBack[copy];
    }
    if (copy < issue.copiesUnsure.size() && !issue.copiesUnsure[copy].empty()) {
        issue.kind = LibraryConsistencyIssue::Kind::Held;
        issue.heldBack = issue.copiesUnsure[copy];
    }
}

std::vector<std::vector<std::size_t>>
LibraryConsistencyChecker::otherLibraryRows(const std::vector<LibraryConsistencyIssue> &issues,
                                            const std::function<std::string(const std::string &)> &pathKey)
{
    // The rows of each missing file: rekordbox's, then OneLibrary's.
    std::map<std::string, std::array<std::vector<std::size_t>, 2>> listed;
    for (std::size_t i = 0; i < issues.size(); ++i) {
        for (const auto &row : issues[i].brokenGroup) {
            const int library = row.format == "rekordbox" ? 0 : row.format == "onelibrary" ? 1 : -1;
            if (library >= 0 && !row.filePath.empty()) {
                listed[pathKey ? pathKey(row.filePath) : row.filePath][static_cast<std::size_t>(library)].push_back(i);
            }
        }
    }
    std::vector<std::set<std::size_t>> tied(issues.size());
    for (const auto &[file, rows] : listed) {
        for (const std::size_t a : rows[0]) {
            for (const std::size_t b : rows[1]) {
                tied[a].insert(b);
                tied[b].insert(a);
            }
        }
    }
    // Through each row found: one library may split over two rows what the
    // other lists as one.
    std::vector<std::vector<std::size_t>> out(issues.size());
    for (std::size_t i = 0; i < issues.size(); ++i) {
        std::set<std::size_t> seen{i};
        std::vector<std::size_t> found{i};
        for (std::size_t at = 0; at < found.size(); ++at) {
            for (const std::size_t other : tied[found[at]]) {
                if (seen.insert(other).second) {
                    found.push_back(other);
                }
            }
        }
        out[i].assign(found.begin() + 1, found.end());
    }
    return out;
}

std::vector<LibraryConsistencyIssue>
LibraryConsistencyChecker::check(const std::vector<Track> &healthyTracks, const std::vector<Track> &brokenTracks,
                                 const std::function<std::string(const std::string &)> &pathKey,
                                 const std::vector<UnsureTrack> &unsureTracks)
{
    std::set<std::string> brokenIds;
    for (const auto &t : brokenTracks) {
        brokenIds.insert(t.sourceId);
    }

    std::vector<Track> all = healthyTracks;
    all.insert(all.end(), brokenTracks.begin(), brokenTracks.end());
    std::map<std::string, std::string> unsure;  // by row id, why
    for (const auto &u : unsureTracks) {
        unsure.emplace(u.track.sourceId, u.why);
        all.push_back(u.track);
    }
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

        LibraryConsistencyIssue issue;
        issue.brokenGroup = std::move(brokenInGroup);
        std::map<std::string, std::size_t> copyOfFile;
        for (const auto &row : healthyInGroup) {
            const std::string file = pathKey ? pathKey(row.filePath) : row.filePath;
            const auto [at, added] = copyOfFile.try_emplace(file, issue.copies.size());
            if (added) {
                issue.copies.emplace_back();
                issue.copiesUnsure.emplace_back();
            }
            issue.copies[at->second].push_back(row);
            if (const auto why = unsure.find(row.sourceId); why != unsure.end()) {
                issue.copiesUnsure[at->second] = why->second;
            }
        }
        if (issue.copies.size() == 1) {
            chooseCopy(issue, 0);
        } else if (const auto named = namedCopy(issue.brokenGroup, issue.copies)) {
            chooseCopy(issue, *named);
        } else {
            issue.kind = LibraryConsistencyIssue::Kind::ChooseCopy;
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
