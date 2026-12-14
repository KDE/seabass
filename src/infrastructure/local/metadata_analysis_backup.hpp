// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/track.hpp"
#include "infrastructure/local/analysis_backup.hpp"

namespace seabass::infrastructure::local
{

class MetadataStore;

// What a Metadata Backup run keeps of each track's analysis (#149).
struct AnalysisBackupOptions
{
    // The analyses at all.
    bool analyses = true;
    // The .EXT and .2EX of a rekordbox track (see
    // BackUpDetailedWaveformsByDefault).
    bool detailedWaveforms = BackUpDetailedWaveformsByDefault;
    // The stick's application::StickIdentity::libraryId() and name: whose
    // history the records go into (MetadataStore::stickKeyOf()).
    std::string libraryId;
    std::string stickLabel;
    // Only count the tracks whose analysis a run would keep
    // (AnalysisBackupSummary::tracksToKeep): reads the stick and the
    // store, writes nothing. What a scan asks, so a Save is there to press
    // when only analyses changed.
    bool countOnly = false;
    // With countOnly: only the bytes of the detailed waveforms on the stick
    // (AnalysisBackupSummary::detailedBytesOnStick), plain file sizes. Reads
    // no analysis file, Engine row or cue origins and compares nothing, so
    // every other count of the summary stays 0. What a scan asks with the
    // box off, which has no use for the rest. Only read with countOnly: a
    // call that writes ignores it.
    bool sizesOnly = false;
    // Called after a rekordbox or OneLibrary set (with its analysis path)
    // or an Engine row (with its id) is read and before it is checked
    // again: a test changes it there, as a save running at that moment
    // would.
    std::function<void(const std::string &analyzePathOrEngineId)> afterSetRead;
};

struct AnalysisBackupSummary
{
    // Tracks looked at (stored rows), and analyses read off the stick.
    int tracks = 0;
    int analysesRead = 0;
    // Tracks with at least one analysis the store does not hold as it is
    // on the stick: what a run keeps (counted in a countOnly run too).
    int tracksToKeep = 0;
    // What the detailed waveforms cost: the bytes of the .EXT and .2EX
    // files of every track given, stored or not, each set once, whatever
    // detailedWaveforms says. Only counted in a countOnly run.
    std::uint64_t detailedBytesOnStick = 0;
    // Records the store did not hold yet; the rest it held already.
    int analysesAdded = 0;
    // Analyses not read again: unchanged since the newest record
    // (SkipAnalysisFilesUnchangedSinceLastRun).
    int analysesUnchanged = 0;
    // Newest records with a part missing or cut short on disk: read off
    // the stick again and kept anew, and named.
    int recordsDamaged = 0;
    // Records the commit left out, and named: a row taken out of the
    // store since, or a part another run's sweep took (AnalysisIntake).
    int recordsLeftOut = 0;
    // An .EXT or .2EX left out of its record as it cannot be read (F).
    int partsLeftOut = 0;
    // Part files no record named any more, taken away after the run.
    int partsSwept = 0;
    // Parts written under the store's analysis folder, and their bytes.
    int filesAdded = 0;
    std::uint64_t bytesAdded = 0;
    // A library's analysis that could not be read: it is left out.
    int unreadable = 0;
    // An analysis that changed on the stick while it was read (a save
    // writing it then): not kept this run, read again on the next.
    int changedWhileRead = 0;
    // Tracks whose cue origins record (#192) was kept, new or changed;
    // counting only, those there are to keep. Apart from tracksToKeep.
    int cueOriginsKept = 0;
    // Which of the tracks given (their index in the list) have an analysis
    // to keep, and which a cue origins record: what lets a page narrow the
    // count to a playlist's tracks and count a track once where both
    // changed. Each index once, in order.
    std::vector<std::size_t> analysesAt;
    std::vector<std::size_t> cueOriginsAt;
    // The stick's Engine library is Engine 1.x: nothing of it is kept, and
    // the page says so once, not a track at a time.
    bool engine1xNotKept = false;
    // Every problem above, one line each naming the track and the library
    // (unreadable, parts left out, damaged records, records left out),
    // for the log and the page's summary.
    std::vector<std::string> problems;
    bool cancelled = false;
};

// Reads the analysis of every library each of `tracks` has on the stick
// (its catalog rows, Track::catalogRows, or the track itself where it was
// never folded) and keeps it in `store` beside the track's row
// (`rowIds[i]`, from MetadataStore::rowIdsFor(); 0 skips the track).
// - rekordbox and onelibrary rows: the analysis files the row names
//   (CatalogRowRef::analysisFile), and the row's tempo;
// - engine rows: the row's analysis columns and overview file, and
//   whether the row carries the mark of Engine's rekordbox import.
// A row with no analysis is no record. One whose analysis cannot be read
// is counted and named, never a reason to stop: the rest of the stick is
// still worth keeping. Reads the stick only; writes the store in one
// AnalysisRun (parts as they come, one flush, one transaction), and
// sweeps the parts no record names after it. Each track's audio size is
// read off the stick (the file's size on disk). A cancelled run keeps
// what it read. `progress` ticks once a track. Throws where the store
// cannot be written: the rows stored before it are kept all the same.
AnalysisBackupSummary backUpAnalyses(MetadataStore &store, const std::vector<domain::Track> &tracks,
                                     const std::vector<std::int64_t> &rowIds, const std::filesystem::path &stickRoot,
                                     const AnalysisBackupOptions &options, application::ProgressReporter &progress,
                                     const application::CancellationToken &cancel);

}  // namespace seabass::infrastructure::local
