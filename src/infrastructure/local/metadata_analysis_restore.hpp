// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/restored_grid_over_cues.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/track.hpp"
#include "infrastructure/local/metadata_store.hpp"

namespace seabass::infrastructure
{
class StickDatabaseRead;
}

namespace seabass::infrastructure::engine
{
class EngineAnalysisRowAccess;
class LibdjinteropEngineCueWriter;
}

namespace seabass::infrastructure::local
{

// The cue points a Restore Metadata save leaves on the track, on
// rekordbox's timeline, where its cues go back with the grid (#453).
struct CuesAfterRestore
{
    // The list rekordbox's libraries get; nullopt: the set's as it is.
    std::optional<std::vector<domain::CuePoint>> rekordbox;
    // Each Engine row's, by id; a row not listed: its own as they are.
    std::map<std::int64_t, std::vector<domain::CuePoint>> engine;
    // The cue points the backup kept with the grid: the grid's own,
    // not measured where a row has one at the same place.
    std::vector<domain::CuePoint> gridsOwn;
};

// Which of a track's rekordbox and OneLibrary rows have no .EXT on the
// stick (MetadataRestoreProposal::cueFileGone).
std::set<std::string> rowsWithoutCueFile(const domain::Track &track, const std::filesystem::path &stickRoot);

// What putting a backed-up .DAT (`putBack`, its bytes) on the set
// `analyzePath` names would do to the cue points set on the grid of the
// .DAT there now (`now`; nullopt or empty: none) (#453):
// restoredGridFinding() over the set's cue points as the stick has them,
// or `cuesAfter` where the same save restores them (rekordbox's timeline),
// those at the stored place of one of `gridsOwn` left out. GoesIn where
// the stick's .DAT has no grid; CannotTell where a grid or the cue points
// cannot be read. Reads only, never throws.
application::RestoredGridFinding anlzSetGridOverCues(const std::filesystem::path &pioneerRoot,
                                                     const std::string &analyzePath,
                                                     const std::optional<std::string> &now, const std::string &putBack,
                                                     const std::optional<std::vector<domain::CuePoint>> &cuesAfter,
                                                     const std::vector<domain::CuePoint> &gridsOwn);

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
    // `stop`: the comparison's own token. Where Engine's library is read
    // in place (no copy), the read is held for as long as the planner
    // lives, and a save that waits for it sets the token: the comparison
    // stops and lets the stick go rather than hold the save up.
    AnalysisRestorePlanner(MetadataStore &store, const std::vector<domain::Track> &stickTracks,
                           std::filesystem::path stickRoot, MetadataStore::AnalysisFrom from = {},
                           application::CancellationToken stop = {});
    ~AnalysisRestorePlanner();

    // `cuesAfter`: where the cue points will be when the track's cues are
    // restored with its grid (RestoreAnalysisOffer::gridOverCuesWithCues);
    // null: no cue points of it to restore, both findings alike.
    domain::RestoreAnalysisOffer offerFor(const domain::Track &track, std::int64_t storedRowId,
                                          const CuesAfterRestore *cuesAfter = nullptr);

private:
    // Engine's writer on m_engineRead, the read copy of its library,
    // for measuring a backed-up grid under a row's cue points (#453);
    // opened at the first track that needs it, null where it cannot be.
    engine::LibdjinteropEngineCueWriter *engineMeter();

    MetadataStore &m_store;
    std::filesystem::path m_stickRoot;
    MetadataStore::AnalysisFrom m_from;
    // Whether another of the stick's files shares `file`'s history (their
    // names differ only in how an accent is stored, #475) and its size, so
    // that nothing tells whose a record is.
    bool sharesItsHistory(const std::string &file, const std::string &stickFile, std::uint64_t audioBytes) const;

    // The stick's files by MetadataStore::stickFileOf.
    std::map<std::string, std::vector<std::string>> m_present;
    // Declared before what reads through it.
    std::unique_ptr<StickDatabaseRead> m_engineRead;
    std::unique_ptr<engine::EngineAnalysisRowAccess> m_engineRows;
    std::unique_ptr<engine::LibdjinteropEngineCueWriter> m_engineMeter;
    bool m_engineMeterTried = false;
};

}  // namespace seabass::infrastructure::local
