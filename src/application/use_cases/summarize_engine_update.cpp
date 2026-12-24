// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/summarize_engine_update.hpp"

#include <algorithm>

namespace seabass::application
{

std::string engineUpdateNeedName(EngineUpdateNeed need)
{
    switch (need) {
    case EngineUpdateNeed::Cues:
        return "cues";
    case EngineUpdateNeed::Library:
        return "library";
    case EngineUpdateNeed::None:
        break;
    }
    return {};
}

bool engineUpdateTouchesLibrary(const domain::EngineUpdateProposal &p)
{
    // A cue's by its key's prefix, as EngineUpdateProposal::onlyCues()
    // tells them; a beat grid's or a waveform's too, which only the page
    // asks; a refusal by its two empty sides (nothing to choose).
    const bool libraryConflict = std::any_of(p.conflicts.begin(), p.conflicts.end(), [](const auto &c) {
        const bool refusal = c.rekordboxChoice.empty() && c.engineChoice.empty();
        return !refusal && c.header.key.rfind("cue:", 0) != 0 && c.header.key.rfind("analysis:", 0) != 0;
    });
    return libraryConflict || !p.playlistsToCreate.empty() || !p.tracksToAdd.empty() || !p.playlistsToRename.empty()
        || !p.membership.empty() || !p.metadataToEngine.empty() || !p.playlistsToDelete.empty()
        || !p.tracksToRemove.empty() || !p.restoresToRekordbox.empty();
}

bool engineUpdateLeavesOpen(const domain::EngineUpdateProposal &p)
{
    return std::any_of(p.conflicts.begin(), p.conflicts.end(), [](const auto &c) {
        return c.header.key.rfind("cue:", 0) != 0 && c.header.key.rfind("analysis:", 0) != 0;
    });
}

EngineUpdateNeed summarizeEngineUpdate(const domain::EngineUpdateProposal &tracksStagePlan, std::uint64_t engineCounter)
{
    if (engineUpdateTouchesLibrary(tracksStagePlan)) {
        return EngineUpdateNeed::Library;
    }
    if (tracksStagePlan.hasBaseline) {
        return EngineUpdateNeed::None;  // a record behind the export is Seabass's own bookkeeping
    }
    return tracksStagePlan.currentSequence != engineCounter ? EngineUpdateNeed::Cues : EngineUpdateNeed::None;
}

}  // namespace seabass::application
