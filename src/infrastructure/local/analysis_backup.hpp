// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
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
//   The .DAT (grid, overview) always is. Turned off, the record says so
//   (BackedUpAnalysis::partsNotKept). A restore takes what it lacks from a
//   fuller record of the same analysis (MetadataStore::analysisRecord());
//   where there is none it puts back the .DAT and leaves the stick's .EXT
//   and .2EX as they are, saying so.
inline constexpr bool BackUpDetailedWaveformsByDefault = true;
// - Q5 (review 5, D): a restore never leaves a track with two analyses
//   mixed unsaid: where the stick has a file of the set (.EXT, .2EX,
//   Engine's overview file) the backup has not, it is refused, nothing
//   written, never deleted to make the set match. Except a file the
//   record left out on purpose (Q1, F: partsNotKept): that one stays as
//   the stick has it, and the restore says so.
inline constexpr bool RefuseWhereBackupLacksAPart = true;
//   And where that file is an .EXT made for another beat grid than the one
//   put back, the restore is refused: two grids in one track. A working
//   default, not a decision of Sebastian's (leavesTwoGrids()).
inline constexpr bool RefuseTwoGridsInOneSet = true;
// - Q6: a restore onto a track whose analysis files are gone writes the
//   kept files without their cue lists, unless the cues go back in the
//   same restore: a grid restore never brings cues back unasked.
inline constexpr bool RestoreKeptCueListsWithoutCues = false;
// - Q8 (B): an analysis kept for another encoding of the audio (another
//   file size: an ID3 edit counts) is not put back, nor one whose size
//   was not known when it was kept.
inline constexpr bool RestoreOntoAnotherAudioSize = false;
// - C: a row's tempo and key go back with the grid only where the row's
//   own now still follow its analysis; one the DJ set by hand since is
//   left.
//   - rekordbox and OneLibrary: the row's tempo goes back where it is the
//     tempo of the grid the row has now. Their key is not kept at all
//     (the analysis files hold none).
//   - Engine: the row's bpm goes back where it equals its bpmAnalyzed, and
//     its key where it equals the key of its analysis record (trackData);
//     the grid lock is the DJ's and is never changed. Engine's key is kept
//     (in the columns), and goes back by this rule.
inline constexpr bool RestoreRowTempoOnlyWhereItFollowsTheGrid = true;
// - E (review 10): a backup run keeps an analysis again only where it
//   changed since the newest record, and only where that record's parts
//   are all still on disk at their size.
//   - rekordbox and OneLibrary: the .DAT (small) is read every run and
//     compared with the record's; the .EXT and .2EX are read again only
//     where one's path, size or modification time changed (the time to
//     the second, exactly; a player without a clock writes a fixed time,
//     but it rewrites the .DAT with any change it makes). Each copy of a
//     song on the stick is compared with its own record (stickFile).
//   - Engine: the row's analysis columns, its mark and its overview
//     file's size and time, as one fingerprint (engineAnalysisStamp()).
inline constexpr bool SkipAnalysisFilesUnchangedSinceLastRun = true;
// - F (review 12): an .EXT or .2EX that cannot be read is left out of the
//   record and named; the .DAT is still kept.
inline constexpr bool KeepTheDatWhereASiblingIsDamaged = true;
// - The history of one audio file's analysis in one library on one stick
//   (each stick has its own, decided 7 December 2026): the first
//   record ever kept, always, and the newest record of each of this many
//   other, different analyses seen last. An older analysis that returns is
//   the newest again, not stored twice. Two records are the same analysis
//   where only the DJ's own work in them differs (the cue lists, the row's
//   tempo, key and grid lock; and Engine's bpmAnalyzed, which a player
//   writes from the grid, #242), or where one lacks a part (the .EXT, the
//   .2EX, Engine's overview file): neither a cue edit nor a poorer copy
//   pushes an analysis out. Where the newest record of an analysis lacks a
//   part an older one has, the fuller one is kept beside it.
//   The same analysis for another audio size is a different one, since a
//   restore takes only the size the stick has (Q8).
inline constexpr int DifferentAnalysesKeptBesideTheFirst = 2;
// - Which of those go first (a working assumption): Seabass's own grids, so
//   that Analyse again run twice does not push out a grid the DJ made. The
//   first record and the newest stay whoever made them.
inline constexpr bool DropSeabassGridsFirst = true;

// The biggest part a record may hold (a whole .EXT of an hour-long track is
// a few MB). A file over it on the stick is not kept, and named.
inline constexpr std::size_t AnalysisPartLimit = std::size_t(64) << 20;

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
    // engine: the row carried the mark of Engine's rekordbox import (#50,
    // EngineCueBlobs::rekordboxImportMark): its cues were on rekordbox's
    // timeline. Its grid was not: the player never rewrites a marked row's
    // beatData, it only draws it early for the first load (Prime 4 and
    // Go+, 2026-11-22), so a grid kept is on Engine's timeline either way
    // and goes back as kept. Kept for the record.
    bool engineOnRekordboxTimeline = false;
    // rekordbox and onelibrary: files of the set the stick had and the
    // record left out on purpose, by extension: "EXT" and "2EX" with the
    // detailed waveforms turned off (Q1), or one that could not be read
    // (F). A restore leaves those as the stick has them.
    std::vector<std::string> partsNotKept;
    // The audio file the analysis was read for, by its place on the stick
    // (MetadataStore::stickFileOf(): "Contents/..."), empty where not known.
    // Two files of one song (the same file in two folders, an MP3 and a
    // WAV of it) are one stored row: each keeps records of its own, and
    // each is compared with and put back from its own.
    std::string stickFile;
    // The stick it was kept from (MetadataStore::stickKeyOf()), and its
    // name then, for display. Each stick has a history of its own. "" in a
    // record of before sticks were kept apart.
    std::string stick;
    std::string stickLabel;
    // Whether the grid is one Seabass's own analysis made: the stick's
    // analysis ledger has this grid's fingerprint for the track. nullopt
    // where that is not known (the ledger cannot be read, or lists only
    // part). Says who made it; not part of what makes a record different.
    std::optional<bool> seabassGrid;

    friend bool operator==(const BackedUpAnalysis &, const BackedUpAnalysis &) = default;
};

// The file of the analysis set `analyzePath` names (as Track::analysisFile
// spells it, "/PIONEER/USBANLZ/.../ANLZ0000.DAT") with the extension
// `extension` ("DAT", "EXT", "2EX"), under the PIONEER folder
// `pioneerRoot`. Throws where `analyzePath` does not name a .DAT: its
// siblings cannot be told from it.
std::filesystem::path anlzSetFile(const std::filesystem::path &pioneerRoot, const std::string &analyzePath,
                                  const std::string &extension);

// Whether the cues of the analysis set `analyzePath` names may have been set
// after `libraryAt`, when the library was last written: the XDJ-RX2 saves a
// cue to the .DAT or .EXT alone (#658). So it is with a time later than that,
// or one that cannot be right. False says nothing new: also where neither file
// is there to look at.
bool cuesMayBeLaterThan(std::int64_t libraryAt, const std::filesystem::path &pioneerRoot, const std::string &analyzePath);

// What a backup run compares to tell a set's .EXT and .2EX unchanged since
// they were read (E): each file's place, size and modification time, one
// line a file; a line saying they are not kept where `detailedWaveforms`
// is false. Not the .DAT: that one is read every run.
std::string anlzSetStamp(const std::filesystem::path &pioneerRoot, const std::string &analyzePath,
                         bool detailedWaveforms);
// Whether two stamps name the same files, of the same sizes, modified at
// the same second. Exactly: a tolerance would let an .EXT rewritten at the
// same size within it pass for the one kept. A time not known matches
// nothing.
bool anlzSetStampsMatch(const std::string &a, const std::string &b);

// The analysis files `analyzePath` names under `pioneerRoot`. nullopt
// where there is no .DAT (nothing analysed the track), or with *error
// where the .DAT is there and cannot be read or is over AnalysisPartLimit;
// an .EXT or .2EX that is not there is left out, and so are both when
// `detailedWaveforms` is false (in partsNotKept where the stick has them).
// One that is there and cannot be read, or is over the limit, is left out
// too (F), in partsNotKept, and named in *leftOut, when given.
std::optional<BackedUpAnalysis> readAnlzAnalysisForBackup(const std::filesystem::path &pioneerRoot,
                                                          const std::string &library, const std::string &analyzePath,
                                                          std::uint64_t audioBytes, std::string *error,
                                                          bool detailedWaveforms = true,
                                                          std::vector<std::string> *leftOut = nullptr);

// The read a backup run compares to tell an Engine row's analysis unchanged
// since its newest record (E): a fingerprint of the row's analysis columns,
// its mark, and its overview file's size and modification time. Empty with
// *error where the row cannot be read; empty without one where it holds no
// grid. Reads no overview file.
std::string engineAnalysisStamp(engine::EngineAnalysisRowAccess &rows, const std::filesystem::path &engineLibraryDir,
                                std::int64_t trackId, std::string *error);

// An Engine row's analysis, from the Engine Library folder
// `engineLibraryDir`, its m.db read as StickDatabaseRead reads it. nullopt with *error where the row cannot be read or
// a part is over AnalysisPartLimit; nullopt without one where it holds no
// grid (not analysed).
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
    // Files of the set the record left out on purpose (partsNotKept) and
    // the stick has: left as they are, by extension.
    std::vector<std::string> keptAsTheyAre;
    // The .EXT goes back where the stick has none, and the cues the
    // backup's file holds are left out of it (`withKeptCueLists` off), or
    // those of its .DAT where that goes back as well.
    bool extWithoutItsCues = false;
    std::string refusal;
};
// Whether the .DAT `keptDat` put back beside the .EXT `ext` would leave two
// beat grids in one set. By the .EXT's own grid (PQT2 names the first and
// last beat, how many there are and the sum of all); where it has none, or
// one of no beats, by
// whether the .DAT there now (`datNow`) has another.
bool leavesTwoGrids(const std::string &keptDat, const std::string &ext, const std::optional<std::string> &datNow);
inline constexpr const char *TwoGridsRefusal =
    "the backup has no detailed waveforms for it, and the ones on the stick are of another beat grid";

// Plans putting `analysis` back on the set `analyzePath` names, reading
// the stick, writing nothing. Each file the backup holds:
// - where the stick has it: the backup's sections with the cue lists of
//   the file as it is now (rekordbox::restoreAnlzAnalysis()), since those
//   are the DJ's, and its PPTH (the audio file's path) too (G): an export
//   since may have moved the audio file;
// - where it has not: the backup's file, its PPTH that of a file of the
//   set the stick has (else the backup's .DAT's: the .EXT may come from an
//   older record), and its cue lists left out unless
//   `withKeptCueLists` (Q6). But a .DAT whose .EXT the stick still has gets
//   that one's cues in its lists, as they are now, whatever the backup's.
// - where the stick has a file the record left out on purpose
//   (partsNotKept): not written, in keptAsTheyAre; refused where that
//   would leave two grids (RefuseTwoGridsInOneSet).
// Refused, nothing planned, where the stick has another file of the set
// the backup has not (Q5), or the backup has no .DAT.
AnlzPutBackPlan planAnlzPutBack(const std::filesystem::path &pioneerRoot, const std::string &analyzePath,
                                const BackedUpAnalysis &analysis, bool withKeptCueLists);
// Writes every file of `files` or none, except on a crash part way, where
// Undo Last Save puts the set back from the save's backup. Each is written
// beside its place first (".seabass-new"), then all are moved into place,
// the file there moved aside first (".seabass-old"), and each read back;
// a failure part way puts back the ones already moved. Refused before the
// first move: a file that changed since it was read (not its
// AnlzFileToWrite::current), and a set an earlier write left cut short (a
// ".seabass-old" where its file is gone: Undo Last Save puts that one
// back). Other leftovers of an earlier write are taken away first. False
// with *error where one cannot be written: the stick as it was, or, where
// putting a file back failed too, *error says which, and that the save's
// rollback from its backup puts it back.
bool writeAnlzFilesAllOrNothing(const std::vector<AnlzFileToWrite> &files, std::string *error);
// For tests only: called with each file writeAnlzFilesAllOrNothing() has
// just moved into place, before it is read back (a test changes it there).
// Empty to clear.
void setAnlzMovedIntoPlaceHookForTests(std::function<void(const std::filesystem::path &)> hook);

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
