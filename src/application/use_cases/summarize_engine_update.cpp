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

namespace
{

// A conflict that is the library's to settle: not a cue's (by its key's
// prefix, as EngineUpdateProposal::onlyCues() tells them), not a beat
// grid's or a waveform's (which only the page asks), and not the one
// question about the genres nothing recorded (#368), which left open is a
// normal choice and asked again on the page, never something to sync.
bool libraryQuestion(const domain::EngineUpdateConflict &c)
{
    return c.header.key.rfind("cue:", 0) != 0 && c.header.key.rfind("analysis:", 0) != 0
        && c.header.key != domain::UnrecordedGenresItemKey;
}

}  // namespace

namespace
{

bool hasLibraryRow(const domain::EngineUpdateProposal &p, bool (*counts)(const domain::EngineUpdateItemHeader &))
{
    // A refusal by its two empty sides (nothing to choose).
    const bool libraryConflict = std::any_of(p.conflicts.begin(), p.conflicts.end(), [](const auto &c) {
        const bool refusal = c.rekordboxChoice.empty() && c.engineChoice.empty();
        return !refusal && libraryQuestion(c);
    });
    const auto any = [counts](const auto &rows) {
        return std::any_of(rows.begin(), rows.end(), [counts](const auto &row) { return counts(row.header); });
    };
    return libraryConflict || any(p.playlistsToCreate) || any(p.tracksToAdd) || any(p.playlistsToRename) || any(p.membership)
        || any(p.metadataToEngine) || any(p.playlistsToDelete) || any(p.tracksToRemove) || any(p.restoresToRekordbox)
        || any(p.tags);
}

}  // namespace

bool engineUpdateTouchesLibrary(const domain::EngineUpdateProposal &p)
{
    return hasLibraryRow(p, [](const domain::EngineUpdateItemHeader &) { return true; });
}

bool engineUpdateWaitsForLibrary(const domain::EngineUpdateProposal &p)
{
    return hasLibraryRow(p, [](const domain::EngineUpdateItemHeader &header) { return !header.forDeletedTrack; });
}

bool engineUpdateLeavesOpen(const domain::EngineUpdateProposal &p)
{
    return std::any_of(p.conflicts.begin(), p.conflicts.end(), [](const auto &c) { return libraryQuestion(c); });
}

EngineUpdateNeed summarizeEngineUpdate(const domain::EngineUpdateProposal &tracksStagePlan, std::uint64_t engineCounter)
{
    if (engineUpdateWaitsForLibrary(tracksStagePlan)) {
        return EngineUpdateNeed::Library;
    }
    if (tracksStagePlan.hasBaseline) {
        return EngineUpdateNeed::None;  // a record behind the export is Seabass's own bookkeeping
    }
    return tracksStagePlan.currentSequence != engineCounter ? EngineUpdateNeed::Cues : EngineUpdateNeed::None;
}

}  // namespace seabass::application
