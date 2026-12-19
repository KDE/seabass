// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Matching's kick filter and groove order (domain/mix_fit.hpp) on
// measures made up for the purpose: what is kept, in which order, and
// what each row says.

#include <cmath>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "domain/mix_fit.hpp"

using namespace seabass::domain;
using musicanalyze::experimental::MixMeasures;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

MixMeasures kick(double lagMs, bool steady = true)
{
    MixMeasures m;
    m.kickLagMs = lagMs;
    m.kickSpreadMs = 2.0;
    m.isKickSteady = steady;
    return m;
}

// A picture with the lowest band's rises at `lowSteps` of every beat
// (step 0 a kick's body, others a bass) and the upper two bands' at
// `hatStep` (the top one's at `topStep` where given).
MixMeasures groove(std::vector<int> lowSteps, int hatStep, int topStep = -1)
{
    topStep = topStep < 0 ? hatStep : topStep;
    MixMeasures m;
    m.groove.emplace();
    for (int beat = 0; beat < 4; ++beat) {
        for (const int step : lowSteps) {
            (*m.groove)[0][static_cast<std::size_t>(beat * 24 + step)] = 0.25f / static_cast<float>(lowSteps.size());
        }
        (*m.groove)[3][static_cast<std::size_t>(beat * 24 + hatStep)] = 0.25f;
        (*m.groove)[4][static_cast<std::size_t>(beat * 24 + topStep)] = 0.25f;
    }
    return m;
}

std::vector<std::size_t> order(const MixFit &fit)
{
    std::vector<std::size_t> out;
    for (const MixFitRow &row : fit.rows) {
        out.push_back(row.index);
    }
    return out;
}

void nothingAskedChangesNothing()
{
    const MixMeasures anchor = kick(40.0);
    const MixMeasures nearOne = kick(43.0);
    const std::vector<const MixMeasures *> candidates{&nearOne, nullptr, &nearOne};
    const MixFit fit = fitForMixing(&anchor, candidates, false, MixOrder::KeyAndTempo);
    check(order(fit) == std::vector<std::size_t>({0, 1, 2}), "no filter, today's order: every candidate as given");
    check(!fit.kickFilterApplied && !fit.grooveOrderApplied, "nothing applied");
    check(fit.rows[0].kickDiffMs && std::abs(*fit.rows[0].kickDiffMs - 3.0) < 1e-9, "the difference is told anyway");
}

void kicksAlikeKeepsOnlyThoseWithinTheTolerance()
{
    const MixMeasures anchor = kick(40.0);
    const MixMeasures later = kick(40.0 + KickAlikeToleranceMs);
    const MixMeasures earlier = kick(37.5);
    const MixMeasures tooLate = kick(40.0 + KickAlikeToleranceMs + 0.1);
    const MixMeasures unsteady = kick(40.0, false);
    MixMeasures refused;
    refused.error = musicanalyze::AnalysisError::TooShort;
    MixMeasures steadyNoLag = kick(40.0);
    steadyNoLag.kickLagMs.reset();
    const std::vector<const MixMeasures *> candidates{&tooLate, &later, nullptr, &unsteady, &earlier, &refused, &steadyNoLag};
    const MixFit fit = fitForMixing(&anchor, candidates, true, MixOrder::KeyAndTempo);
    check(fit.kickFilterApplied, "applied");
    check(fit.notListenedLeftOut == 1, "the one not listened to is counted as left out for it");
    check(order(fit) == std::vector<std::size_t>({1, 4}), "only kicks within the tolerance, in the order given");
    check(fit.rows[0].kickDiffMs && std::abs(*fit.rows[0].kickDiffMs - KickAlikeToleranceMs) < 1e-9, "5 ms later");
    check(fit.rows[1].kickDiffMs && std::abs(*fit.rows[1].kickDiffMs + 2.5) < 1e-9, "2.5 ms earlier");
    check(fit.rows[1].kickLagMs && *fit.rows[1].kickLagMs == 37.5, "its own lag");
}

void anAnchorWithoutAKickFiltersNothing()
{
    const MixMeasures unsteady = kick(40.0, false);
    const MixMeasures other = kick(40.0);
    const std::vector<const MixMeasures *> candidates{&other, nullptr};
    for (const MixMeasures *anchor : {static_cast<const MixMeasures *>(nullptr), &unsteady}) {
        const MixFit fit = fitForMixing(anchor, candidates, true, MixOrder::KeyAndTempo);
        check(!fit.kickFilterApplied, "not applied without the anchor's kick");
        check(order(fit) == std::vector<std::size_t>({0, 1}), "every candidate kept");
        check(!fit.rows[0].kickDiffMs && fit.rows[0].kickLagMs, "no difference without the anchor's lag, its own lag");
    }
}

// A candidate with nothing above its kick and bass has no swing to
// compare: no score, after the scored ones, and words that say why.
void noSwingIsNoScore()
{
    const MixMeasures anchor = groove({0, 12}, 12);
    MixMeasures bare = groove({0, 18}, 12);
    for (const std::size_t band : {std::size_t{3}, std::size_t{4}}) {
        (*bare.groove)[band].fill(0.0f);
        // The click's smear around the beat, which is left out of swing.
        for (const std::size_t at : {std::size_t{0}, std::size_t{24}, std::size_t{48}, std::size_t{72}}) {
            (*bare.groove)[band][at] = 0.25f;
        }
    }
    const MixMeasures scored = groove({0, 18}, 12);
    const std::vector<const MixMeasures *> candidates{&bare, &scored};
    const MixFit fit = fitForMixing(&anchor, candidates, false, MixOrder::Groove);
    check(order(fit) == std::vector<std::size_t>({1, 0}), "the scored one first");
    check(!fit.rows[1].groove && fit.rows[1].step == GrooveStep::None, "no score, no mark");
    check(fit.rows[1].grooveWords == "Too little above its kick and bass to compare a groove.",
          "words: " + fit.rows[1].grooveWords);
    check(fit.withoutGrooveAfter == 1, "counted with those put after");
    // A picture whose upper band's share reads as no number (a value of no
    // size on a counted step: inf over inf): the candidate's want, not the
    // picked track's. This pins an invariant no producer can break today:
    // the cache refuses values that are no number or of no size and holds
    // the rest to 0 to 1 (mix_cache.cpp), and the measure gives shares of a
    // positive total only (mix.cpp).
    MixMeasures damaged = groove({0, 18}, 12);
    (*damaged.groove)[3][12] = std::numeric_limits<float>::infinity();
    const MixFit broken = fitForMixing(&anchor, {&damaged}, false, MixOrder::Groove);
    check(!broken.rows[0].groove
              && broken.rows[0].grooveWords == "Too little above its kick and bass to compare a groove.",
          "a damaged candidate's want is its own: " + broken.rows[0].grooveWords);
    const MixFit other = fitForMixing(&bare, {&scored}, false, MixOrder::Groove);
    check(!other.rows[0].groove
              && other.rows[0].grooveWords
                     == "The picked track has too little above its kick and bass to compare a groove.",
          "the anchor's want said as its own: " + other.rows[0].grooveWords);
}

void grooveOrdersByFitThenTheRest()
{
    // The anchor: a kick on the beat, a bass on the off-beat.
    const MixMeasures anchor = groove({0, 12}, 12);
    // A bass on the second sixteenth after, the same hats: the best.
    const MixMeasures between = groove({0, 18}, 12);
    // A kick alone: nothing in the anchor's way, and no bass to speak of.
    const MixMeasures kickOnly = groove({0}, 12);
    // A bass on the anchor's, the same hats.
    const MixMeasures together = groove({0, 12}, 12);
    // A bass apart, the top band's hats elsewhere.
    const MixMeasures otherSwing = groove({0, 18}, 12, 6);
    const std::vector<const MixMeasures *> candidates{&together, nullptr, &otherSwing, &between, &kickOnly};
    const MixFit fit = fitForMixing(&anchor, candidates, false, MixOrder::Groove);
    check(fit.grooveOrderApplied, "applied");
    check(order(fit) == std::vector<std::size_t>({3, 4, 2, 0, 1}), "best fit first, the one without a picture last");
    check(fit.withoutGrooveAfter == 1, "one put after for want of a picture");
    check(fit.rows[0].groove && fit.rows[0].groove->score > fit.rows[1].groove->score, "scores fall");
    check(fit.rows[0].step == GrooveStep::Strong, "a bass apart with the same swing: strong");
    check(fit.rows[0].grooveWords == "Same swing. Bass sits between the picked track's kicks.",
          "words: " + fit.rows[0].grooveWords);
    check(fit.rows[1].grooveWords == "Same swing. Little bass between its kicks.", "words: " + fit.rows[1].grooveWords);
    check(fit.rows[2].step == GrooveStep::Fair, "half the swing, a bass apart: fair");
    check(fit.rows[2].grooveWords == "Similar swing. Bass sits between the picked track's kicks.",
          "words: " + fit.rows[2].grooveWords);
    check(fit.rows[3].step == GrooveStep::Weak, "bass on the anchor's: weak");
    check(fit.rows[3].grooveWords == "Same swing. Bass lines in the same place.", "words: " + fit.rows[3].grooveWords);
    check(fit.rows[4].step == GrooveStep::None && fit.rows[4].grooveWords.empty(), "no picture: no mark, no words");
}

void anAnchorWithoutAGrooveKeepsTodaysOrder()
{
    const MixMeasures between = groove({0, 18}, 12);
    const MixMeasures together = groove({0, 12}, 12);
    const std::vector<const MixMeasures *> candidates{&together, &between};
    const MixFit fit = fitForMixing(nullptr, candidates, false, MixOrder::Groove);
    check(!fit.grooveOrderApplied, "not applied");
    check(order(fit) == std::vector<std::size_t>({0, 1}), "today's order");
}

void bothTogether()
{
    MixMeasures anchor = groove({0, 12}, 12);
    anchor.kickLagMs = 40.0;
    anchor.kickSpreadMs = 1.0;
    anchor.isKickSteady = true;
    MixMeasures alikeTogether = groove({0, 12}, 12);
    alikeTogether.kickLagMs = 41.0;
    alikeTogether.kickSpreadMs = 1.0;
    alikeTogether.isKickSteady = true;
    MixMeasures alikeBetween = alikeTogether;
    alikeBetween.groove = groove({0, 18}, 12).groove;
    MixMeasures apartBetween = alikeBetween;
    apartBetween.kickLagMs = 60.0;
    const std::vector<const MixMeasures *> candidates{&alikeTogether, &apartBetween, &alikeBetween};
    const MixFit fit = fitForMixing(&anchor, candidates, true, MixOrder::Groove);
    check(order(fit) == std::vector<std::size_t>({2, 0}), "the kick filter first, then the groove order");
}

void theStepsAreTheThresholds()
{
    check(grooveStepFor(GrooveFairFrom - 0.01) == GrooveStep::Weak, "under fair: weak");
    check(grooveStepFor(GrooveFairFrom) == GrooveStep::Fair, "at fair: fair");
    check(grooveStepFor(GrooveStrongFrom) == GrooveStep::Fair, "at strong: still fair");
    check(grooveStepFor(GrooveStrongFrom + 0.01) == GrooveStep::Strong, "above: strong");
    for (const double score : {-2.0, 0.0, 0.5, 1.0, 2.0}) {
        for (const bool compared : {true, false}) {
        musicanalyze::experimental::GrooveFit fit;
        fit.score = score;
        fit.swing = score / 2.0;
        fit.lowApart = score - 1.0;
        fit.isLowEndCompared = compared;
        const std::string words = grooveWordsFor(fit);
        check(words.find("--") == std::string::npos && words.find("\xE2\x80\x94") == std::string::npos
                  && words.find("\xE2\x80\x93") == std::string::npos,
              "no dashes in words: " + words);
        }
    }
}

}  // namespace

int main()
{
    nothingAskedChangesNothing();
    kicksAlikeKeepsOnlyThoseWithinTheTolerance();
    anAnchorWithoutAKickFiltersNothing();
    grooveOrdersByFitThenTheRest();
    noSwingIsNoScore();
    anAnchorWithoutAGrooveKeepsTodaysOrder();
    bothTogether();
    theStepsAreTheThresholds();
    if (failures != 0) {
        std::cerr << failures << " failed\n";
        return 1;
    }
    std::cout << "mix fit: all passed\n";
    return 0;
}
