// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/mix_fit.hpp"

#include <algorithm>
#include <cmath>

namespace seabass::domain
{

namespace
{

bool measured(const musicanalyze::experimental::MixMeasures *m)
{
    return m != nullptr && m->isValid();
}

}  // namespace

GrooveStep grooveStepFor(double score)
{
    if (score > GrooveStrongFrom) {
        return GrooveStep::Strong;
    }
    if (score >= GrooveFairFrom) {
        return GrooveStep::Fair;
    }
    return GrooveStep::Weak;
}

std::string grooveWordsFor(const musicanalyze::experimental::GrooveFit &fit)
{
    std::string words = fit.swing >= SameSwingFrom      ? "Same swing."
                        : fit.swing >= SimilarSwingFrom ? "Similar swing."
                                                        : "Another swing.";
    // lowApart is the lowest band's correlation negated: from 0 up the
    // candidate's bass rises where the anchor's does not.
    if (!fit.lowCompared && fit.bassB < musicanalyze::experimental::MixNoBassBelow) {
        words += " Little bass between its kicks.";
    } else if (!fit.lowCompared) {
        words += " The picked track has little bass to compare with.";
    } else if (fit.lowApart >= 0.0) {
        words += " Bass sits between the picked track's kicks.";
    } else if (fit.lowApart <= BassTogetherBelow) {
        words += " Bass lines in the same place.";
    } else {
        words += " Bass partly in the same place.";
    }
    return words;
}

MixFit fitForMixing(const musicanalyze::experimental::MixMeasures *anchor,
                    const std::vector<const musicanalyze::experimental::MixMeasures *> &candidates, bool kicksAlike,
                    MixOrder order)
{
    MixFit fit;
    const bool anchorMeasured = measured(anchor);
    const bool anchorKick = anchorMeasured && anchor->kickSteady;
    const bool anchorGroove = anchorMeasured && anchor->hasGroove;
    fit.kickFilterApplied = kicksAlike && anchorKick;
    fit.grooveOrderApplied = order == MixOrder::Groove && anchorGroove;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const musicanalyze::experimental::MixMeasures *m = candidates[i];
        if (fit.kickFilterApplied
            && !(measured(m) && musicanalyze::experimental::kicksAlike(*anchor, *m, KickAlikeToleranceMs))) {
            if (m == nullptr) {
                ++fit.notListenedLeftOut;
            }
            continue;
        }
        MixFitRow row;
        row.index = i;
        if (measured(m) && m->kickSteady && m->kickLagMs) {
            row.kickLagMs = m->kickLagMs;
            if (anchorKick && anchor->kickLagMs) {
                row.kickDiffMs = *m->kickLagMs - *anchor->kickLagMs;
            }
        }
        if (anchorGroove && measured(m) && m->hasGroove) {
            const musicanalyze::experimental::GrooveFit groove = musicanalyze::experimental::grooveFit(*anchor, *m);
            // Too little in the upper bands of either to compare a swing:
            // no score, put after the scored ones, and the words say why.
            if (groove.compared && !groove.swingCompared) {
                // A share that is no number is not enough, and is the
                // candidate's own (no producer makes one: the cache and the
                // measure give finite shares of 0 to 1).
                row.grooveWords = !(groove.upperB >= musicanalyze::experimental::MixNoSwingBelow)
                                      ? "Too little above its kick and bass to compare a groove."
                                      : "The picked track has too little above its kick and bass to compare a groove.";
            }
            // A picture read back damaged gives no number: no score
            // rather than one that cannot be ordered.
            else if (groove.compared && std::isfinite(groove.score)) {
                row.groove = groove;
                row.step = grooveStepFor(groove.score);
                row.grooveWords = grooveWordsFor(groove);
            }
        }
        if (fit.grooveOrderApplied && !row.groove) {
            ++fit.withoutGrooveAfter;
        }
        fit.rows.push_back(std::move(row));
    }
    if (fit.grooveOrderApplied) {
        std::stable_sort(fit.rows.begin(), fit.rows.end(), [](const MixFitRow &a, const MixFitRow &b) {
            if (a.groove.has_value() != b.groove.has_value()) {
                return a.groove.has_value();
            }
            return a.groove && a.groove->score > b.groove->score;
        });
    }
    return fit;
}

}  // namespace seabass::domain
