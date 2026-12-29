// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "gui/edit/pending_change.hpp"
#include "domain/track.hpp"
#include "infrastructure/hashing/sha512.hpp"

#include <QString>

#include <cstdint>

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace seabass::gui
{

class SaveContext;

// A track's analysis files moved to the folder its path gives (#551): the
// folder a player computes from the path (rekordbox::anlzFolderFor()) and
// looks in, where a track relinked to another path, or written by Seabass
// before #550, does not have them. Shared by Relink (Moved files) and
// Library Health's "Analysis in the wrong folder".
//
// The order keeps every row naming files that are there at every moment
// (a pulled stick included): the new files are written and flushed first,
// then the rows are pointed at them (the caller), and the old files go
// only after the save's commit, and only where no row of either library
// still names them.

// What the folder the analysis belongs in holds, as far as a move needs to
// know: where the set goes, and what is already there.
struct AnalysisFolderPlace
{
    enum class Kind {
        // No file of this track there: the set goes to `targetDat`, the
        // first free number by the #550 rule.
        Free,
        // A player's own file for this track at `targetDat` (#550):
        // replaced, the cues it holds (`theirCues`) carried into the set.
        PlayerFile,
        // A whole set of this same track at `targetDat` that no row names,
        // the same analysis as the moving set: every file of it byte for
        // byte, the cue points by pad, kind, place and name (never their
        // colour). Replaced, with a backup.
        SameCopy,
        // Such a set that differs in anything else (`differs` says what), or
        // whose cues could not be read: both left as they are, unless the DJ
        // chooses the analysis the library names (AnalysisMoveChoice::
        // UseNamed); then it replaces that set, which is backed up and
        // named in the save's summary.
        Conflict,
        // A player's file for this track whose cues cannot go beside the
        // moving set's without losing some (the same pad or place, a list
        // that does not decode, a grid of its own and cues): left, and
        // nothing moves.
        PlayerFileKept,
        // The folder, or the moving set, could not be read to the end.
        CannotTell,
        // The path cannot be written into analysis files.
        NoFolder,
        // The moving set's .DAT is not there.
        NothingToMove,
        // The moving set's path names another song the library lists: it
        // is that song's analysis, and stays where it is.
        AnotherSongs,
    };
    Kind kind = Kind::CannotTell;
    std::string targetDat;  // "/PIONEER/USBANLZ/Pxxx/xxxxxxxx/ANLZnnnn.DAT", where the set goes
    std::optional<std::vector<domain::CuePoint>> ourCues;  // the moving set's; nothing when they cannot be read
    std::optional<std::vector<domain::CuePoint>> theirCues;  // what is at targetDat, PlayerFile/SameCopy/Conflict/PlayerFileKept
    std::string why;  // one plain clause for the log, and the page for the kinds that do not move
    std::string differs;  // Conflict: what differs between the two analyses, for the DJ to choose by
};

// Where the analysis set `oldDat` names goes for the track at `trackPath`
// ("/Contents/..."), on the stick at `stickRoot`. `rowNames` says whether a
// row of either library names an analysis path (any spelling of it): a
// file a row names is that row's. `listedAt`, given, says whether the
// library lists a file at a place ("/Contents/..."): a set whose path names
// such a file, other than `trackPath` or `formerPlace` (where a relinked
// file was), is that song's (AnotherSongs). Reads the moving set whole,
// the folder and the files in it; writes nothing. A file of the moving set
// that does not read or does not take the path is CannotTell.
AnalysisFolderPlace placeForAnalysis(const std::string &stickRoot, const std::string &trackPath, const std::string &oldDat,
                                     const std::function<bool(const std::string &)> &rowNames,
                                     const std::function<bool(const std::string &)> &listedAt = {},
                                     const std::string &formerPlace = {});

// What a move of the set `oldDat` to `place` backs up: the old files, kept
// for Undo, and the files at the new place, an existing one kept as well, a
// new one noted absent with the room it takes beside the old ones (#551,
// condition 4). Paths absolute, on the stick at `stickRoot`.
std::vector<BackupTarget> analysisMoveBackups(const std::string &stickRoot, const std::string &oldDat,
                                              const AnalysisFolderPlace &place, const std::string &label);

// Whether `analyzePath` is in the folder `trackPath` gives (case does not
// count). False for a path that cannot be held in analysis files.
bool analysisInItsFolder(const std::string &analyzePath, const std::string &trackPath);

// No row names it and no file is at it: libraryRowsNaming() and
// libraryFilesListed() answer yes to it only where a library does not read
// whole.
inline constexpr const char *ReadsWholeProbe = "//seabass: no such place//";

// Whether a row of export.pdb or exportLibrary.db on the stick whose
// PIONEER folder is `pioneerRoot` names an analysis path, as they are now
// on the stick, by application::normalizedPathKey(). A library that is
// there and cannot be read names every path. Reads both once.
std::function<bool(const std::string &)> libraryRowsNaming(const std::string &pioneerRoot);

// Whether a row of export.pdb or exportLibrary.db on the stick lists a file
// at a place ("/Contents/..."), by application::normalizedPathKey(). A
// library that is there and cannot be read, or has rows that cannot be
// read, lists every place. Reads both once.
std::function<bool(const std::string &)> libraryFilesListed(const std::string &pioneerRoot);

// One track whose rows name analysis files outside the folder its path
// gives (#551), as Library Health lists it.
struct MisplacedAnalysis
{
    std::string trackPath;  // "/Contents/...", export.pdb's spelling where it has a row (the folder follows it)
    std::string dat;  // the .DAT the rows name
    bool rekordbox = false;  // export.pdb has a row of the track naming it
    bool oneLibrary = false;  // exportLibrary.db has one
    // export.pdb's row is one rekordbox exported (its master ids are not 0):
    // rekordbox put the files there, so the row is offered unticked. A
    // track only exportLibrary.db lists is false here, though it is not
    // known either way: the "All that Seabass made" tick never takes it
    // (it takes rows of export.pdb only), and its row can be ticked one by
    // one.
    bool fromRekordbox = false;
    std::string title;
    std::string artist;
};

// The tracks of `rekordbox` (export.pdb's rows) and `oneLibrary`
// (exportLibrary.db's) whose analysis is not in the folder their path
// gives, on the stick at `stickRoot`. Paths and rows only: no analysis file
// is read. `fromCollection`: trackIdsFromRekordboxCollection(). A track
// export.pdb has is listed by its row there, with exportLibrary.db's row
// counted when it names the same files; a track exportLibrary.db alone has
// by its row there.
std::vector<MisplacedAnalysis> findMisplacedAnalysis(const std::string &stickRoot, const std::vector<domain::Track> &rekordbox,
                                                     const std::vector<domain::Track> &oneLibrary,
                                                     const std::set<std::uint32_t> &fromCollection);

enum class AnalysisMoveChoice { LeaveConflict, UseNamed };

// Writes the set `oldDat` names as `place.targetDat`, naming `trackPath`,
// with what it replaces backed up and every new file noted for Undo, each
// written durably before this returns. Carries a player's cues in. Returns
// false, writing nothing, for a place that does not move (Conflict unless
// `choice` is UseNamed, PlayerFileKept, CannotTell, NoFolder,
// NothingToMove); throws on a failure while writing (the save goes back).
// The rows are the caller's to point, then queueOldAnalysisRemoval() with
// `copied`: each file's hash, by extension, of the bytes read to copy it.
using AnalysisSetDigests = std::map<std::string, infrastructure::hashing::Sha512Digest>;
bool writeAnalysisAtPlace(SaveContext &ctx, const std::string &label, const std::string &stickRoot,
                          const std::string &trackPath, const std::string &oldDat, const AnalysisFolderPlace &place,
                          AnalysisMoveChoice choice = AnalysisMoveChoice::LeaveConflict, AnalysisSetDigests *copied = nullptr);

// The old set `oldDat` names, backed up now, removed after the save's
// commit (when change `changeId` landed) unless a row of export.pdb or
// exportLibrary.db then still names it: a duplicate row, or another track
// an old import gave the same files. Only files whose bytes are still the
// ones `copied` hashed go. All stay where another program changed either
// library during the save. Never at the cost of the save: a file that
// cannot be removed stays, said in the log.
void queueOldAnalysisRemoval(SaveContext &ctx, const std::string &label, const std::string &stickRoot,
                             const std::string &oldDat, const QString &changeId, AnalysisSetDigests copied);

// Tests: called with each old file right before it is removed, after the
// save's commit (a pull at the third place of a move).
std::function<void(const std::string &file)> &oldAnalysisRemovalForTesting();

// The bytes every new file of a move adds to the stick, for the room
// check before a save: the moving set's files' sizes. 0 where they cannot
// be measured.
std::uintmax_t analysisSetBytes(const std::string &stickRoot, const std::string &oldDat);

}  // namespace seabass::gui
