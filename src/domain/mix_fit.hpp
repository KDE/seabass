// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "musicanalyze/experimental/mix.hpp"

namespace seabass::domain
{

// Matching's two experimental helpers for finding a track that mixes
// well with the picked one (the anchor), from each track's mix measures
// (musicanalyze/experimental/mix.hpp): a filter on kicks alike, and an order by
// groove fit. Both were shown to be measurable on 751 tracks; neither
// has been tested by listening, so every number below is a first guess
// (docs/experimental-features.md).

// Two kicks are alike when their bodies trail their attacks by at most
// this much apart. On those 751 tracks the steady lags lay between 20
// and 76 ms.
inline constexpr double KickAlikeToleranceMs = 5.0;

// The groove fit's steps at the thirds of its spread between random
// pairs of those tracks within 6 % of each other's tempo (4,489 pairs;
// swing without the kick's click, the offset taken from the kicks (rev
// 4; no pair without swing of its own to compare); the lowest band
// compared away from each track's own kick, the low term left out for
// the 328 pairs where either has no bass there; the best of four turns):
// 5 % -0.01, 25 % 0.41, 33 % 0.51, 50 % 0.66, 67 % 0.78, 75 % 0.85,
// 95 % 1.11. A third of such pairs are weak, a third fair, a third
// strong; whether strong sounds better is untested by ear.
inline constexpr double GrooveFairFrom = 0.51;
inline constexpr double GrooveStrongFrom = 0.78;

// What the words say (first guesses): a swing this alike is "the same";
// low ends this correlated are "in the same place". Whether either track
// has bass away from its kicks at all is the library's to say
// (musicanalyze::experimental::GrooveFit::isLowEndCompared).
inline constexpr double SameSwingFrom = 0.75;
inline constexpr double SimilarSwingFrom = 0.4;
inline constexpr double BassTogetherBelow = -0.5;

enum class GrooveStep { None = 0, Weak = 1, Fair = 2, Strong = 3 };
enum class MixOrder { KeyAndTempo, Groove };

GrooveStep grooveStepFor(double score);
// In words, for a tooltip: "Same swing. Bass sits between the picked
// track's kicks." No dashes (they are UI text). The fit is the anchor's
// (a) with the candidate (b).
std::string grooveWordsFor(const musicanalyze::experimental::GrooveFit &fit);

struct MixFitRow
{
    // Index into the candidates as given.
    std::size_t index = 0;
    // The candidate's kick lag where it is steady.
    std::optional<double> kickLagMs;
    // That less the anchor's, where both are steady: later is positive.
    std::optional<double> kickDiffMs;
    std::optional<musicanalyze::experimental::GrooveFit> groove;
    GrooveStep step = GrooveStep::None;
    std::string grooveWords;
};

struct MixFit
{
    std::vector<MixFitRow> rows;
    // Whether the kick filter could be applied: only where the anchor
    // has a steady kick. Otherwise every candidate is kept.
    bool kickFilterApplied = false;
    // Whether the groove order could be applied: only where the anchor
    // has a groove picture. Otherwise today's order is kept.
    bool grooveOrderApplied = false;
    // Candidates the kick filter left out because they have not been
    // listened to (no measures at all), so the panel can say so.
    int notListenedLeftOut = 0;
    // Candidates the groove order put after the others for want of a
    // picture.
    int withoutGrooveAfter = 0;
};

// The candidates, given in today's order (key relation, then tempo) with
// each one's measures (null where it has none, or one with an error),
// filtered and ordered as asked. Kicks alike: only candidates whose kick
// is alike to the anchor's (KickAlikeToleranceMs) are kept. Groove:
// candidates with a picture by their fit to the anchor's, best first,
// those without (or with too little above the kick and bass, theirs or
// the anchor's, to compare a swing: no score, only words saying so)
// after them in today's order. Every candidate with a
// score carries it, its step and its words whatever the order.
MixFit fitForMixing(const musicanalyze::experimental::MixMeasures *anchor,
                    const std::vector<const musicanalyze::experimental::MixMeasures *> &candidates, bool kicksAlike,
                    MixOrder order);

}  // namespace seabass::domain
