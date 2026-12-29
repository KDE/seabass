// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/cross_source_sync_conflict.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "domain/track_matching.hpp"

namespace seabass::domain
{

namespace
{

struct PlanSides
{
    const Track *target;
    const Track *source;
};

PlanSides sidesOf(const SyncPlan &plan)
{
    bool toB = plan.direction == SyncPlan::Direction::ToB;
    return {toB ? &plan.match.trackB : &plan.match.trackA, toB ? &plan.match.trackA : &plan.match.trackB};
}

bool hasJunkCue(const std::vector<CuePoint> &cues)
{
    for (const auto &cue : cues) {
        if (cue.kind == CuePoint::Kind::Memory && cue.positionMs == 0.0) {
            return true;
        }
    }
    return false;
}

std::string sourcesDisagreeText(const std::string &a, const std::string &b, const std::string &target)
{
    return catalogDisplayName(a) + " and " + catalogDisplayName(b) + " would write different cues onto " + catalogDisplayName(target);
}

}  // namespace

CrossSourceConflictSplit CrossSourceConflictDetector::detect(const std::vector<SyncPlan> &actionablePlans)
{
    CrossSourceConflictSplit result;

    std::map<std::tuple<std::string, bool, std::string>, std::vector<const SyncPlan *>> byTarget;
    for (const auto &plan : actionablePlans) {
        const Track *target = sidesOf(plan).target;
        // A target with no file (or a streaming one) shares its empty path
        // with every other such row, so the path cannot say which track it
        // is: grouped by it, two unrelated plans would read as one conflict
        // and resolving it would write one track's cues onto the other. Its
        // own row id can -- and it must still group, because both pairs can
        // match the same fileless Engine row by title and artist, and two
        // plans onto one row are exactly the conflict this is here to find.
        const bool byRow = target->filePath.empty() || !target->streamingSource.empty();
        byTarget[{target->format, byRow, byRow ? target->sourceId : target->filePath}].push_back(&plan);
    }

    for (const auto &[key, plans] : byTarget) {
        if (plans.size() != 2) {
            // Either untouched by any other pair (the common case) or,
            // in principle, more sources than this codebase's current
            // three-catalog ceiling allows for one target -- see this
            // detector's own class comment. Neither case is a conflict
            // this detector can resolve, so every one of these plans
            // passes through unchanged.
            for (const auto *plan : plans) {
                result.nonConflicting.push_back(*plan);
            }
            continue;
        }

        const SyncPlan &planA = *plans[0];
        const SyncPlan &planB = *plans[1];
        // Compared the way the planners compared: loops apart from cues,
        // within the tighter of the two pairs' tolerances.
        const double tolerance = std::min(planA.positionToleranceMs, planB.positionToleranceMs);
        if (sameCuesForSync(planA.cuesToApply, planB.cuesToApply, tolerance)) {
            result.nonConflicting.push_back(planA);
            continue;
        }

        PlanSides a = sidesOf(planA);
        PlanSides b = sidesOf(planB);
        CrossSourceSyncConflict conflict;
        conflict.target = *a.target;
        // Its own one stays in both sets (withStartCuesOf): no source's.
        const bool targetHasJunkCue = hasJunkCue(conflict.target.cues);
        conflict.sourceA = *a.source;
        // A plan the planner did not make has no second list.
        const auto picked = [](const SyncPlan &plan) {
            return plan.cuesIfPicked.empty() ? plan.cuesToApply : plan.cuesIfPicked;
        };
        conflict.cuesFromA = picked(planA);
        conflict.sourceAHasJunkCue = hasJunkCue(conflict.cuesFromA) && !targetHasJunkCue;
        conflict.sourceB = *b.source;
        conflict.cuesFromB = picked(planB);
        conflict.sourceBHasJunkCue = hasJunkCue(conflict.cuesFromB) && !targetHasJunkCue;
        conflict.reason = SyncPlan::Reason::SourcesDisagree;
        conflict.reasonText = sourcesDisagreeText(conflict.sourceA.format, conflict.sourceB.format,
                                                  conflict.target.format);
        conflict.positionToleranceMs = tolerance;
        result.conflicts.push_back(std::move(conflict));
    }

    return result;
}

std::vector<CrossSourceSyncConflict> CrossSourceConflictDetector::takeHotCueChoices(std::vector<SyncPlan> &plans,
                                                                                    const FileKey &fileKey)
{
    const auto involves = [](const SyncPlan &plan, const std::string &format) {
        return plan.match.trackA.format == format || plan.match.trackB.format == format;
    };
    // Both sides, not just trackA: see the header for why one side's path
    // is not "the file". A streaming track has no file of its own, and its
    // path can come out as the Engine Library folder itself, which every
    // streaming track would share -- keyed, two unrelated tracks would merge
    // into one card and hold each other's plans back.
    const auto keysOf = [&fileKey](const SyncPlan &plan) {
        std::vector<std::string> keys;
        for (const Track *track : {&plan.match.trackA, &plan.match.trackB}) {
            if (track->filePath.empty() || !track->streamingSource.empty()) {
                continue;
            }
            std::string key = fileKey(track->filePath);
            if (!key.empty()) {
                keys.push_back(std::move(key));
            }
        }
        return keys;
    };

    // Keys joined by a choice form one group: a choice between rekordbox's
    // path and a title-matched Engine path makes both of them the same track.
    std::map<std::string, std::string> parent;
    const auto root = [&parent](std::string key) {
        while (parent.at(key) != key) {
            key = parent.at(key);
        }
        return key;
    };

    std::vector<std::pair<const SyncPlan *, std::string>> choicePlans;
    std::vector<const SyncPlan *> choicesWithoutFile;
    for (const auto &plan : plans) {
        if (!plan.needsChoice) {
            continue;
        }
        const std::vector<std::string> keys = keysOf(plan);
        if (keys.empty()) {
            choicesWithoutFile.push_back(&plan);
            continue;
        }
        for (const std::string &key : keys) {
            parent.emplace(key, key);
            const std::string joined = root(keys.front());
            const std::string other = root(key);
            if (joined != other) {
                parent[other] = joined;
            }
        }
        choicePlans.emplace_back(&plan, keys.front());
    }

    // One choice per group: prefer the pair with rekordbox in it.
    std::map<std::string, const SyncPlan *> choiceByGroup;
    for (const auto &[plan, key] : choicePlans) {
        auto [it, inserted] = choiceByGroup.emplace(root(key), plan);
        if (!inserted && involves(*plan, "rekordbox") && !involves(*it->second, "rekordbox")) {
            it->second = plan;
        }
    }

    const auto toConflict = [](const SyncPlan &plan) {
        CrossSourceSyncConflict choice;
        choice.samePair = true;
        choice.target = plan.match.trackA;
        choice.sourceA = plan.match.trackA;
        choice.cuesFromA = plan.cuesIfAWins;
        choice.sourceAHasJunkCue = hasJunkCue(plan.match.trackA.cues);
        choice.sourceB = plan.match.trackB;
        choice.cuesFromB = plan.cuesIfBWins;
        choice.sourceBHasJunkCue = hasJunkCue(plan.match.trackB.cues);
        choice.cuesLeftOut = plan.cuesLeftOut;
        choice.reason = plan.reason;
        choice.reasonText = plan.reasonText;
        choice.positionToleranceMs = plan.positionToleranceMs;
        choice.cuesKeepBoth = plan.cuesIfKeepBoth;
        choice.keepBothDirection = plan.keepBothDirection;
        choice.labelA = plan.choiceLabelA;
        choice.labelB = plan.choiceLabelB;
        choice.keepBothLabel = plan.keepBothLabel;
        choice.offersA = plan.offersA;
        choice.offersB = plan.offersB;
        return choice;
    };

    // What a held-out track keeps waiting (#539), by its group: every other
    // plan of the file with something to write or to ask. Another one held
    // out over the same loops is nothing more to tell.
    std::map<std::string, std::vector<const SyncPlan *>> waitingBehind;
    for (const auto &plan : plans) {
        if (plan.reason == SyncPlan::Reason::LoopsHeldOut
            || (!plan.needsChoice && plan.direction == SyncPlan::Direction::None)) {
            continue;
        }
        std::set<std::string> groups;
        for (const std::string &key : keysOf(plan)) {
            if (parent.count(key) != 0) {
                groups.insert(root(key));
            }
        }
        for (const std::string &group : groups) {
            waitingBehind[group].push_back(&plan);
        }
    }

    std::vector<CrossSourceSyncConflict> choices;
    for (const auto &[group, plan] : choiceByGroup) {
        choices.push_back(toConflict(*plan));
        const auto waiting = waitingBehind.find(group);
        if (plan->reason != SyncPlan::Reason::LoopsHeldOut || waiting == waitingBehind.end()) {
            continue;
        }
        std::string other;
        for (const SyncPlan *behind : waiting->second) {
            for (const Track *track : {&behind->match.trackA, &behind->match.trackB}) {
                if (!involves(*plan, track->format)) {
                    other = catalogDisplayName(track->format);
                }
            }
        }
        std::string &text = choices.back().reasonText;
        text += (text.empty() ? "" : text.back() == '.' || text.back() == '?' ? " " : ". ")
            + std::string("Meanwhile the whole track waits: its ")
            + (other.empty() ? "other cues are" : "cues in " + other + " are") + " not synced either.";
    }
    for (const auto *plan : choicesWithoutFile) {
        choices.push_back(toConflict(*plan));
    }

    // Everything else with either side on a file with an open choice waits
    // for it.
    std::vector<SyncPlan> rest;
    rest.reserve(plans.size());
    for (auto &plan : plans) {
        if (plan.needsChoice) {
            continue;
        }
        const std::vector<std::string> keys = keysOf(plan);
        const bool waits = std::any_of(keys.begin(), keys.end(),
                                       [&parent](const std::string &key) { return parent.count(key) != 0; });
        if (waits) {
            continue;
        }
        rest.push_back(std::move(plan));
    }
    plans = std::move(rest);
    return choices;
}

std::vector<CrossSourceSyncConflict> CrossSourceConflictDetector::takeSourceConflicts(std::vector<SyncPlan> &plans)
{
    // detect() groups by target, which reorders; what it passes through is
    // put back where the pairs planned it. A pair names each plan: one
    // plan per pair of rows.
    const auto identity = [](const SyncPlan &plan) {
        return plan.match.trackA.format + '\n' + plan.match.trackA.sourceId + '\n' + plan.match.trackB.format + '\n'
            + plan.match.trackB.sourceId;
    };
    std::map<std::string, std::size_t> order;
    std::vector<SyncPlan> actionable;
    std::vector<SyncPlan> kept;
    for (auto &plan : plans) {
        order.emplace(identity(plan), order.size());
        (plan.direction != SyncPlan::Direction::None ? actionable : kept).push_back(std::move(plan));
    }
    CrossSourceConflictSplit split = detect(actionable);
    for (auto &plan : split.nonConflicting) {
        kept.push_back(std::move(plan));
    }
    std::stable_sort(kept.begin(), kept.end(), [&](const SyncPlan &a, const SyncPlan &b) {
        return order.at(identity(a)) < order.at(identity(b));
    });
    plans = std::move(kept);
    return std::move(split.conflicts);
}

}  // namespace seabass::domain
