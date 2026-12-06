// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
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
};

struct AnalysisBackupSummary
{
    // Tracks looked at (stored rows), and analyses read off the stick.
    int tracks = 0;
    int analysesRead = 0;
    // Records the store did not hold yet; the rest it held already.
    int analysesAdded = 0;
    // rekordbox and OneLibrary sets not read again: unchanged since the
    // newest record (SkipAnalysisFilesUnchangedSinceLastRun).
    int analysesUnchanged = 0;
    // An .EXT or .2EX left out of its record as it cannot be read (F).
    int partsLeftOut = 0;
    // Part files no record named any more, taken away after the run.
    int partsSwept = 0;
    // Parts written under the store's analysis folder, and their bytes.
    int filesAdded = 0;
    std::uint64_t bytesAdded = 0;
    // A library's analysis that could not be read: it is left out, and
    // the first few are named here (the whole count in `unreadable`).
    int unreadable = 0;
    std::vector<std::string> problems;
    bool cancelled = false;
};

// Reads the analysis of every library each of `tracks` has on the stick
// (its catalog rows, Track::catalogRows, or the track itself where it was
// never folded) and keeps it in `store` beside the track's row
// (`rowIds[i]`, from MetadataBackupSummary::rowIds; 0 skips the track).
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
// what it read. `progress` ticks once a track.
AnalysisBackupSummary backUpAnalyses(MetadataStore &store, const std::vector<domain::Track> &tracks,
                                     const std::vector<std::int64_t> &rowIds, const std::filesystem::path &stickRoot,
                                     const AnalysisBackupOptions &options, application::ProgressReporter &progress,
                                     const application::CancellationToken &cancel);

}  // namespace seabass::infrastructure::local
