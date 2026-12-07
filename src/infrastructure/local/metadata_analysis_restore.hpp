// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "domain/metadata_restore.hpp"
#include "domain/track.hpp"
#include "infrastructure/local/metadata_store.hpp"

namespace seabass::infrastructure::engine
{
class EngineAnalysisRowAccess;
}

namespace seabass::infrastructure::local
{

// Which of a track's rekordbox and OneLibrary rows have no .EXT on the
// stick (MetadataRestoreProposal::cueFileGone).
std::set<std::string> rowsWithoutCueFile(const domain::Track &track, const std::filesystem::path &stickRoot);

// What Restore Metadata offers of a track's backed-up beat grid and
// waveforms (#149), for the tracks of one stick. Reads only.
//
// Per library, the newest record (MetadataStore::analysisRecordFor(), the
// one for the audio's size first) against what the stick has:
// - rekordbox and OneLibrary: the .DAT the track's row names, without its
//   cue lists. The .EXT and .2EX are only looked for, not read: they come
//   from the same analysis as the .DAT, and reading them all is the
//   better part of 2 GB on a big stick. One that is gone is a gap.
// - Engine: each of the file's rows.
//
// What a record lacks comes from a fuller one of the same analysis
// (MetadataStore::analysisRecord()). A library that is refused does not keep
// the others from being offered (RestoreAnalysisOffer::leftOut), except
// rekordbox's two, which share one set of files: both go or neither.
//
// `from` says whose: this stick's first and then the newest, or one
// stick's only. Only the newest of those is offered, not the older ones of
// the history.
class AnalysisRestorePlanner
{
public:
    // `stickTracks`: every track of the stick, folded into files: which of
    // a song's copies are still there decides whose record may stand in.
    AnalysisRestorePlanner(MetadataStore &store, const std::vector<domain::Track> &stickTracks,
                           std::filesystem::path stickRoot, MetadataStore::AnalysisFrom from = {});
    ~AnalysisRestorePlanner();

    domain::RestoreAnalysisOffer offerFor(const domain::Track &track, std::int64_t storedRowId);

private:
    MetadataStore &m_store;
    std::filesystem::path m_stickRoot;
    MetadataStore::AnalysisFrom m_from;
    std::set<std::string> m_present;
    std::unique_ptr<engine::EngineAnalysisRowAccess> m_engineRows;
};

}  // namespace seabass::infrastructure::local
