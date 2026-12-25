// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// #453: restores put a beat grid under today's cue points only where no cue
// point set on today's grid would end up off its beat
// (reviews/20261224-plan-453.md). The tests were written before the
// product, against the names the plan gives. Every name of the new API the
// tests use is here, and only here: the build adapts them in this one file.
//
// The rule (#430 round 2, 24 Dec): a cue point counts as on today's beat
// up to 20 ms beside it, and objects when the new grid would leave it more
// than 5 ms further from a beat than today.
//
// SEABASS_HAS_RESTORE_OVER_CUES is 1 since the product is in; the checks
// written before it still sit in `#if SEABASS_HAS_RESTORE_OVER_CUES`
// blocks.

#ifndef SEABASS_HAS_RESTORE_OVER_CUES
#define SEABASS_HAS_RESTORE_OVER_CUES 1
#endif

namespace seabass::testing::restore453
{

// The shared rule's two numbers, as the tests put cue points at their edges.
inline constexpr double OnTodaysBeatMs = 20.0;
inline constexpr double FurtherOffMs = 5.0;

}  // namespace seabass::testing::restore453

#if SEABASS_HAS_RESTORE_OVER_CUES

#include <string>
#include <type_traits>
#include <vector>

#include "application/ports/analysis_writer.hpp"
#include "application/ports/beat_grid_writer.hpp"
#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "application/use_cases/restored_grid_over_cues.hpp"
#include "domain/track.hpp"

namespace seabass::testing::restore453
{

// The restores' question to the shared check (plan section 3.1): #430's
// gridOverRowsCues() with the restored grid's beats.
inline application::GridOverCues restoredGridOverCues(application::EngineRowGridAndCues &row, const std::string &id,
                                                      const std::vector<domain::CuePoint> &sourceCues,
                                                      const std::vector<domain::Beat> &restoredBeats)
{
    return application::restoredGridOverCues(row, id, sourceCues, restoredBeats);
}

// The two new outcomes of Restore Engine's Analysis (plan section 3.2).
inline constexpr auto CuesOffBeat = application::EngineAnalysisRestoreResult::Outcome::CuesOffBeat;
inline constexpr auto CuesNotCompared = application::EngineAnalysisRestoreResult::Outcome::CuesNotCompared;

// "Restore the grid anyway" (decision 1): a separate option, not force.
inline void setOverCues(application::EngineAnalysisRestoreOptions &options, bool on)
{
    options.overCues = on;
}

// The cues to measure, given by every caller with no default (integration
// decision, 24 Dec): "these cues", or "not checked, because ...".
using CuesToMeasure = application::CuesToMeasure;
inline CuesToMeasure these(std::vector<domain::CuePoint> cues)
{
    return CuesToMeasure::these(std::move(cues));
}
inline CuesToMeasure rowsNow()
{
    return CuesToMeasure::rowsNow();
}
inline CuesToMeasure notChecked(std::string because)
{
    return CuesToMeasure::notChecked(std::move(because));
}

// Counts of the use case (plan section 3.2): two new buckets in total().
inline int cuesOffBeatOf(const auto &counts)
{
    return counts.cuesOffBeat;
}
inline int cuesNotComparedOf(const auto &counts)
{
    return counts.cuesNotCompared;
}

// The Restore Metadata offer's new fields (plan section 3.3): the finding
// over the track's parts, and how many cue points would end up off the beat.
inline application::GridOverCues gridOverCuesOf(const auto &offer)
{
    using OverCues = std::decay_t<decltype(offer.gridOverCues)>;
    return offer.gridOverCues == OverCues::OffTheBeat   ? application::GridOverCues::OffTheBeat
           : offer.gridOverCues == OverCues::CannotTell ? application::GridOverCues::CannotTell
                                                        : application::GridOverCues::GoesIn;
}
inline int offerCuesOffBeatOf(const auto &offer)
{
    return offer.cuesOffBeat;
}

// What the row and the log say (plan section 2, decision 3): Restore
// Metadata leaves the whole analysis ("Analysis left as it is: the
// backup's beat grid would move the beat under N cue points set on today's
// grid."); Restore Engine's Analysis says the same of the player's grid.
inline constexpr const char *AnalysisLeft = "Analysis left as it is";
inline constexpr const char *MovesBeatUnder = "would move the beat under ";
inline constexpr const char *NotCompared = "could not be compared with the cue points on the track";

}  // namespace seabass::testing::restore453

#endif
