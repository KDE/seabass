// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <set>
#include <string>

#include "domain/engine_update_planning.hpp"

namespace seabass::application
{

// What the stick card's badge says about Sync after Rekordbox Export, in
// one word: nothing to do, cues to look at (no record: the player's import
// counter is behind), or a library change Engine has not caught up with. See
// docs/sync-after-rekordbox-export-plan.md, "The page", the badge
// paragraph.
enum class EngineUpdateNeed { None, Cues, Library };

// The role's spelling: "", "cues", "library".
std::string engineUpdateNeedName(EngineUpdateNeed need);

// Whether the plan holds anything for the library: an edit, or a
// conflict with a side to choose, that is not a cue's. Engine's own
// items, the suppressed keys and the refusals (a file not on the stick, a
// path Engine cannot hold twice, rows to Clean Up first) are information:
// the page shows them, and Sync can do nothing about them.
bool engineUpdateTouchesLibrary(const domain::EngineUpdateProposal &proposal);

// Whether some of that waits to be synced: not what is only about tracks
// the DJ deleted (EngineUpdateItemHeader::forDeletedTrack), which is left
// unticked and offered at every Sync. The record must not ask this one: it
// would take a track left alone for one that was decided on.
bool engineUpdateWaitsForLibrary(const domain::EngineUpdateProposal &proposal);

// Whether a question or a refusal about the library stays open, whatever its
// sides; not a cue's, a beat grid's or a waveform's.
bool engineUpdateLeavesOpen(const domain::EngineUpdateProposal &proposal);

// The badge's answer from the page's own plan (EngineUpdatePlanner::plan
// over the Tracks stage, no cues read), so the badge never says "library"
// for a stick the page finds nothing on: rekordbox moved away from the
// record and Engine already has the change, a track the record holds and
// neither library does, a declined item.
//
// Library when the plan touches the library. A record behind the export
// with nothing for the library is None: it is Seabass's own bookkeeping,
// nothing the user has to do (#451). Without a record, Cues when Engine's import counter is not export.pdb's
// sequence (the player would offer its import). Else None. The plan's cue
// items are not looked at: the Tracks stage read no cues, so they mean
// nothing here. Nor are the analysis (grid, waveform) questions the page
// adds on its own (raiseAnalysisConflicts): they never raise "library".
EngineUpdateNeed summarizeEngineUpdate(const domain::EngineUpdateProposal &tracksStagePlan,
                                       std::uint64_t engineCounter);

}  // namespace seabass::application
