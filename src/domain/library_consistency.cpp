// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/library_consistency.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <set>
#include <string>

#include "domain/duplicate_cue_consolidation.hpp"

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

// The healthy rows by file: two rows of one file are one copy.
std::vector<std::vector<Track>> copiesOf(const std::vector<Track> &healthy)
{
    std::vector<std::vector<Track>> copies;
    for (const auto &row : healthy) {
        const auto same = std::find_if(copies.begin(), copies.end(), [&row](const std::vector<Track> &copy) {
            return !row.filePath.empty() && copy.front().filePath == row.filePath;
        });
        if (same == copies.end()) {
            copies.push_back({row});
        } else {
            same->push_back(row);
        }
    }
    return copies;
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

std::vector<LibraryConsistencyIssue> LibraryConsistencyChecker::check(const std::vector<Track> &healthyTracks,
                                                                        const std::vector<Track> &brokenTracks,
                                                                        const std::vector<Track> &unsureTracks,
                                                                        std::vector<Track> *held)
{
    std::set<std::string> brokenIds;
    for (const auto &t : brokenTracks) {
        brokenIds.insert(t.sourceId);
    }

    std::set<std::string> unsureIds;
    for (const auto &t : unsureTracks) {
        unsureIds.insert(t.sourceId);
    }

    std::vector<Track> all = healthyTracks;
    all.insert(all.end(), unsureTracks.begin(), unsureTracks.end());
    all.insert(all.end(), brokenTracks.begin(), brokenTracks.end());
    std::vector<DuplicateGroup> groups = DuplicateTrackFinder::find(all);

    std::vector<LibraryConsistencyIssue> issues;
    std::set<std::string> handledBrokenIds;

    for (auto &group : groups) {
        std::vector<Track> brokenInGroup;
        std::vector<Track> healthyInGroup;  // the unsure ones too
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

        // Several files it could be: the one with the missing file's
        // name, or none, and the row is left to the person (#449).
        const std::vector<std::vector<Track>> copies = copiesOf(healthyInGroup);
        const std::optional<std::size_t> chosen =
            copies.size() == 1 ? std::optional<std::size_t>(0) : namedCopy(brokenInGroup, copies);
        if (!chosen) {
            LibraryConsistencyIssue issue;
            issue.kind = LibraryConsistencyIssue::Kind::Conflict;
            issue.brokenGroup = std::move(brokenInGroup);
            issue.severalCopies = static_cast<int>(copies.size());
            issues.push_back(std::move(issue));
            continue;
        }
        if (std::any_of(copies[*chosen].begin(), copies[*chosen].end(),
                        [&](const Track &row) { return unsureIds.count(row.sourceId) != 0; })) {
            if (held != nullptr) {
                held->insert(held->end(), brokenInGroup.begin(), brokenInGroup.end());
            }
            continue;
        }
        const Track survivor = copies[*chosen].front();

        // Only what this repair touches: a copy not chosen keeps its own cues.
        DuplicateGroup touched;
        touched.tracks = copies[*chosen];
        touched.tracks.insert(touched.tracks.end(), brokenInGroup.begin(), brokenInGroup.end());
        ConsolidationPlan cuePlan = DuplicateCueConsolidator::plan(touched);
        LibraryConsistencyIssue issue;
        issue.brokenGroup = std::move(brokenInGroup);
        issue.survivor = survivor;
        if (cuePlan.kind == ConsolidationPlan::Kind::Conflict) {
            issue.kind = LibraryConsistencyIssue::Kind::Conflict;
        } else {
            issue.kind = LibraryConsistencyIssue::Kind::Repairable;
            // Only a real write if the authoritative cue set turned out
            // to live on a broken sibling rather than the survivor
            // itself. When the survivor is already the (or an
            // equally-)cued copy, there's nothing to merge onto it.
            if (cuePlan.kind == ConsolidationPlan::Kind::Unambiguous && cuePlan.source &&
                cuePlan.source->sourceId != survivor.sourceId) {
                issue.survivorCues = cuePlan.source->cues;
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
