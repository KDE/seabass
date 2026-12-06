// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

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
// Putting it back here is the bare write: the staged change a restore
// makes (backup first, the ledgers, the rows' tempo) is built on it.
namespace seabass::infrastructure::local
{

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
    // The audio file's size in bytes when the analysis was read, 0 when not
    // known. A grid belongs to one encoding of the audio (an MP3's lead-in
    // moves every beat), and the size is how the analysis ledger tells two
    // encodings apart too.
    std::uint64_t audioBytes = 0;

    friend bool operator==(const BackedUpAnalysis &, const BackedUpAnalysis &) = default;
};

// The analysis files `analyzePath` names (as Track::analysisFile spells it,
// "/PIONEER/USBANLZ/.../ANLZ0000.DAT"), under the PIONEER folder
// `pioneerRoot`. nullopt where there is no .DAT (nothing analysed the
// track), or with *error where a file is there and cannot be read; an
// .EXT or .2EX that is not there is left out.
std::optional<BackedUpAnalysis> readAnlzAnalysisForBackup(const std::filesystem::path &pioneerRoot,
                                                          const std::string &library, const std::string &analyzePath,
                                                          std::uint64_t audioBytes, std::string *error);

// An Engine row's analysis, from the Engine Library folder
// `engineLibraryDir`. nullopt with *error where the row cannot be read;
// nullopt without one where it holds no grid (not analysed).
std::optional<BackedUpAnalysis> readEngineAnalysisForBackup(const std::filesystem::path &engineLibraryDir,
                                                            std::int64_t trackId, std::uint64_t audioBytes,
                                                            std::string *error);

// Puts a rekordbox or OneLibrary analysis back on the files `analyzePath`
// names: each file the backup holds as rekordbox::restoreAnlzAnalysis()
// gives it, the backup's sections with the cue lists of the file as it is
// now, since those are the DJ's and are restored, or not, on their own.
// A file the stick has not got is written as the backup holds it. A file
// the stick has and the backup has not is left alone. False with *error,
// and the files not yet written left as they were, where one cannot be.
bool writeBackAnlzAnalysis(const std::filesystem::path &pioneerRoot, const std::string &analyzePath,
                           const BackedUpAnalysis &analysis, std::string *error);

// Puts an Engine analysis back on row `trackId`: the columns in one
// transaction, the overview file written, or taken away where the backup
// had none. False with *error where the row cannot be written.
bool writeBackEngineAnalysis(const std::filesystem::path &engineLibraryDir, std::int64_t trackId,
                             const BackedUpAnalysis &analysis, std::string *error);

}  // namespace seabass::infrastructure::local
