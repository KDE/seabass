// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/kept_engine_analysis.hpp"

// One library's analysis of one track as Metadata Backup keeps it (#149):
// the beat grid and the waveforms, read off a stick and put back on one.
//
// Kept as the stick holds it, not decoded: a rekordbox or OneLibrary row's
// analysis files whole (.DAT with the grid and the overview, .EXT and .2EX
// with the detailed and colour waveforms), an Engine row's analysis columns
// exactly as SQLite stores them and its overview file. That is what
// Restore original analysis already keeps and puts back byte for byte
// (kept_rekordbox_analysis_file.hpp, kept_engine_analysis_file.hpp), it
// carries every waveform variant including those Seabass does not draw,
// and putting it back needs no encoder.
//
// The bare writes at the end are for a test and a tool: a restore goes
// through gui/edit/changes/restore_backed_up_analysis_change.hpp, which
// backs up first, writes through the save's sessions, puts the rows' tempo
// back and keeps the ledgers right.
namespace seabass::infrastructure::engine
{
class EngineAnalysisRowAccess;
}

namespace seabass::infrastructure::local
{

// The choices the issue and its review left open (#149, the design note),
// each in one place so it is easy to turn:
//
// - Q1: the detailed and colour waveforms (a rekordbox track's .EXT and
//   .2EX, most of the size) are kept unless the person turns them off.
//   The .DAT (grid, overview) always is. Turned off, a restore onto a
//   track whose .EXT is on the stick is refused (see Q5).
inline constexpr bool BackUpDetailedWaveformsByDefault = true;
// - Q5 (review 5, D): a restore never leaves a track with two analyses
//   mixed: where the stick has a file of the set (.EXT, .2EX, Engine's
//   overview file) the backup has not, it is refused, nothing written.
//   Never deleted to make the set match.
inline constexpr bool RefuseWhereBackupLacksAPart = true;
// - Q6: a restore onto a track whose analysis files are gone writes the
//   kept files without their cue lists, unless the cues go back in the
//   same restore: a grid restore never brings cues back unasked.
inline constexpr bool RestoreKeptCueListsWithoutCues = false;
// - Q8 (B): an analysis kept for another encoding of the audio (another
//   file size: an ID3 edit counts) is not put back, nor one whose size
//   was not known when it was kept.
inline constexpr bool RestoreOntoAnotherAudioSize = false;
// - C: a row's tempo goes back with the grid only where the row's tempo
//   now is the tempo of the grid it has now (it moved with the analysis);
//   one the DJ set by hand since is left. The key is not kept at all.
inline constexpr bool RestoreRowTempoOnlyWhereItFollowsTheGrid = true;
// - E (review 10): a backup run reads a rekordbox track's analysis files
//   again only where one changed since the newest record (its path, size
//   or modification time, the time within FAT's 2 s).
inline constexpr bool SkipAnalysisFilesUnchangedSinceLastRun = true;
// - F (review 12): an .EXT or .2EX that cannot be read is left out of the
//   record and named; the .DAT is still kept.
inline constexpr bool KeepTheDatWhereASiblingIsDamaged = true;

// The libraries, named as the cue-origins record (#192) names them.
inline constexpr const char *AnalysisLibraryRekordbox = "rekordbox";
inline constexpr const char *AnalysisLibraryOneLibrary = "onelibrary";
inline constexpr const char *AnalysisLibraryEngine = "engine";

struct BackedUpAnalysis
{
    std::string library;
    // rekordbox and onelibrary: each analysis file the track has, by its
    // extension without the dot ("DAT", "EXT", "2EX"), as its bytes.
    std::map<std::string, std::string> anlzFiles;
    // engine: the row's analysis as stored, its overview file included.
    std::optional<application::EngineAnalysisColumns> engineColumns;
    // The audio file's size on disk when the analysis was read, 0 when not
    // known. A grid belongs to one encoding of the audio (an MP3's lead-in
    // moves every beat), and the size is how the analysis ledger tells two
    // encodings apart too: a restore needs it to match (Q8).
    std::uint64_t audioBytes = 0;
    // rekordbox and onelibrary: the row's tempo, in hundredths of a BPM, as
    // its catalog held it (nullopt: not known). Put back with the grid.
    std::optional<std::int64_t> rowTempo;
    // engine: the row carried the mark of Engine's rekordbox import, so its
    // grid is on rekordbox's timeline (#50, EngineCueBlobs::rekordboxImportMark).
    bool engineOnRekordboxTimeline = false;

    friend bool operator==(const BackedUpAnalysis &, const BackedUpAnalysis &) = default;
};

// The file of the analysis set `analyzePath` names (as Track::analysisFile
// spells it, "/PIONEER/USBANLZ/.../ANLZ0000.DAT") with the extension
// `extension` ("DAT", "EXT", "2EX"), under the PIONEER folder
// `pioneerRoot`. Throws where `analyzePath` does not name a .DAT: its
// siblings cannot be told from it.
std::filesystem::path anlzSetFile(const std::filesystem::path &pioneerRoot, const std::string &analyzePath,
                                  const std::string &extension);

// What a backup run compares to tell a set unchanged since it was read
// (E): each file's place, size and modification time, one line a file.
std::string anlzSetStamp(const std::filesystem::path &pioneerRoot, const std::string &analyzePath,
                         bool detailedWaveforms);
// Whether two stamps name the same files, of the same sizes, modified
// within FAT's 2 s of each other.
bool anlzSetStampsMatch(const std::string &a, const std::string &b);

// The analysis files `analyzePath` names under `pioneerRoot`. nullopt
// where there is no .DAT (nothing analysed the track), or with *error
// where the .DAT is there and cannot be read; an .EXT or .2EX that is not
// there is left out, and so are both when `detailedWaveforms` is false.
// One that is there and cannot be read is left out too (F), and named in
// *leftOut, when given.
std::optional<BackedUpAnalysis> readAnlzAnalysisForBackup(const std::filesystem::path &pioneerRoot,
                                                          const std::string &library, const std::string &analyzePath,
                                                          std::uint64_t audioBytes, std::string *error,
                                                          bool detailedWaveforms = true,
                                                          std::vector<std::string> *leftOut = nullptr);

// An Engine row's analysis, from the Engine Library folder
// `engineLibraryDir`. nullopt with *error where the row cannot be read;
// nullopt without one where it holds no grid (not analysed).
std::optional<BackedUpAnalysis> readEngineAnalysisForBackup(const std::filesystem::path &engineLibraryDir,
                                                            std::int64_t trackId, std::uint64_t audioBytes,
                                                            std::string *error);
// The same over `rows`, a connection held for many rows of the library.
std::optional<BackedUpAnalysis> readEngineAnalysisForBackup(engine::EngineAnalysisRowAccess &rows,
                                                            const std::filesystem::path &engineLibraryDir,
                                                            std::int64_t trackId, std::uint64_t audioBytes,
                                                            std::string *error);

// One file of a track's analysis set, as a restore will write it.
struct AnlzFileToWrite
{
    std::filesystem::path path;
    // The file as it was read when the restore was planned; nullopt where
    // there was none. The write refuses one that changed since.
    std::optional<std::string> current;
    std::string bytes;
};
// Every file of a set a restore writes, or why it writes none.
struct AnlzPutBackPlan
{
    std::vector<AnlzFileToWrite> files;
    std::string refusal;
};
// Plans putting `analysis` back on the set `analyzePath` names, reading
// the stick, writing nothing. Each file the backup holds:
// - where the stick has it: the backup's sections with the cue lists of
//   the file as it is now (rekordbox::restoreAnlzAnalysis()), since those
//   are the DJ's, and its PPTH (the audio file's path) too (G): an export
//   since may have moved the audio file;
// - where it has not: the backup's file, its PPTH that of a file of the
//   set the stick has, and its cue lists left out unless
//   `withKeptCueLists` (Q6).
// Refused, nothing planned, where the stick has a file of the set the
// backup has not (Q5), or the backup has no .DAT.
AnlzPutBackPlan planAnlzPutBack(const std::filesystem::path &pioneerRoot, const std::string &analyzePath,
                                const BackedUpAnalysis &analysis, bool withKeptCueLists);
// Writes every file of `files` or none: each is written beside its place
// first, then all are moved into place, and a failure part way puts back
// the ones already moved. A file that changed since it was read (not its
// AnlzFileToWrite::current) is refused before the first move. False with
// *error, the stick as it was, where one cannot be written.
bool writeAnlzFilesAllOrNothing(const std::vector<AnlzFileToWrite> &files, std::string *error);

// The first beat's tempo, in hundredths of a BPM, of the grid in a .DAT's
// bytes; nullopt where it has none.
std::optional<std::int64_t> anlzGridTempo(const std::string &datBytes);

// Puts a rekordbox or OneLibrary analysis back on the files `analyzePath`
// names, as planAnlzPutBack() plans it (cue lists of a missing file
// kept: a bare write for a test and a tool) and
// writeAnlzFilesAllOrNothing() writes it. False with *error, nothing
// written, where it is refused or cannot be written.
bool writeBackAnlzAnalysis(const std::filesystem::path &pioneerRoot, const std::string &analyzePath,
                           const BackedUpAnalysis &analysis, std::string *error);

// Puts an Engine analysis back on row `trackId` through the Engine writer
// (LibdjinteropEngineCueWriter::putBackAnalysis(): the overview file at
// the row's own place first, then the columns in one transaction, the
// rekordbox-import mark handled there). False with *error, nothing
// changed, where the row cannot be written or the writer refuses.
bool writeBackEngineAnalysis(const std::filesystem::path &engineLibraryDir, std::int64_t trackId,
                             const BackedUpAnalysis &analysis, std::string *error);

}  // namespace seabass::infrastructure::local
