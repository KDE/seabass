// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/find_unreferenced_files.hpp"
#include "domain/track.hpp"

namespace seabass::application
{

// Whether two spellings open one file, or nullopt when it cannot be told: a
// test's answer in place of infrastructure::paths::sameFileOnStick(), which
// is what an empty one means.
using SameFile = std::function<std::optional<bool>(const std::string &, const std::string &)>;

// The file a spelling stands for among the spellings of one path key, and
// whether it could not be told apart from another one.
struct SpelledFile
{
    std::size_t file = 0;
    bool unsure = false;
    bool missing = false;  // opens nothing, and goes with a file that opens
};

// Per spelling, its file: normalizedPathKey ignores letter case and the
// composed form of accents, so a stick can hold two files under one key
// (#432). By `sameFile`, not empty here. A spelling that opens nothing is no
// file of its own: FAT32 may answer "not there" for another spelling of a
// file it has. Unless `rowOf` says otherwise, for a caller about to delete
// what it is told: asked whether such a spelling is the other one's file
// (infrastructure::paths::isRowOfFile()), it sees a file on the stick that
// none of `spellings` names, and no answer leaves the spelling unsure.
std::vector<SpelledFile> tellFilesApart(const std::vector<std::string> &spellings, const SameFile &sameFile,
                                        const SameFile &rowOf = {});

// Turns rows into files: one Track per distinct file path, with every
// format's row for it recorded in Track::catalogRows.
//
// Rows whose paths share a normalizedPathKey() but are spelled differently
// are folded only while the stick does not say they are two files (#432):
// folded, a removal of one took the other's rows. A spelling that opens
// nothing goes with the only file there is under that key, which then has
// Track::spellingMissing set. Where it cannot
// be told (the folders cannot say, a path cannot be looked at, or a spelling
// opens nothing beside two files), the rows stay apart and each of them has
// Track::spellingUnsure set. So do a spelling the stick takes for more than
// one of the files (it lists none of the names it might mean, and each would
// do) and the files it was taken for.
//
// DeviceLibrary, OneLibrary and Engine are one library written three
// times, for three hardware products, and are meant to list the same
// tracks. So "three formats listing one file" and "three copies of a
// track" are opposite states -- the first is the library being correct,
// the second is what deduplication exists to remove -- and nothing
// downstream can tell them apart without this step.
//
// DuplicateTrackFinder matches on artist, title and length and has no
// notion of paths, so handed the raw rows of a real stick it groups a
// file with itself: measured on one, 4369 rows point at 1564 files, and
// grouping them uncollapsed put a row for the survivor's own file into
// the removal list of 1156 groups -- 1465 rows that would have been
// deleted for files being kept.
//
// What the collapsed Track carries, and why:
//
// - The FIRST row for a file, in the order given, is the base. Callers
//   pass their catalogs in a fixed order, so the result is stable.
// - Every empty field is then filled from the other rows, first
//   non-empty wins: bitrate, duration, bpm, key, artwork, rating,
//   comment, play count, last played. This is recovery, not guesswork:
//   the formats describe the same library, so a value one of them left
//   out is one another already holds about that same track. It matters
//   concretely -- Engine stores no bitrate at all, so before the fill a
//   file written there scored 0 kbps against its own uncatalogued copy
//   and lost the survivor comparison in every one of a real stick's 435
//   groups.
// - Cues are the union across rows (LocalRestorePlanner::mergeCues),
//   the same rule the cleanup planner uses to merge across copies: a
//   cue that exists in only one catalog is still a cue on that file.
//
// Filling a gap never loses anything, because collapsing removes no row
// from anywhere -- it only stops one file from looking like several.
// Where two formats disagree about the SAME file's rating or comment,
// the first is kept for comparison purposes and the disagreement stays
// exactly where it was, on disk. That disagreement is a real defect --
// the formats are supposed to agree -- but it is synchronization's to
// repair, not deduplication's, and a cleanup must not quietly pick a
// winner while removing something else.
//
// A useful by-product: after this, a file whose catalogRows do not cover
// every format present on the stick is precisely a track one format has
// and another does not. That set difference is the divergence detection
// docs/deduplication-roadmap.md defers to a later Library Health page,
// and it now falls out of a scan rather than needing one of its own.
//
// A track with no resolvable path passes through untouched and alone:
// with nothing to compare, "same file" cannot be established, and
// guessing would merge two real files. Same for a streaming track, whose
// path names a cache on some other machine -- callers filter those out
// before this, and this refuses to fold them together regardless.
// Order matters when an operation is scoped to less than the whole
// library: collapse FIRST, then domain::filterByScope() the files.
//
// Scoping the rows first would hand the collapse a partial set, and a
// file would come out carrying only the rows that happened to be in
// scope -- so removing it would drop those and leave the others still
// pointing at it, which is the exact state the formats are supposed to
// never be in. Collapsing first gives whole files, and TrackScope
// matches a file on any of its rows, so a playlist or a selection that
// names the track in one format still selects the file.
std::vector<domain::Track> collapseCatalogRows(const std::vector<domain::Track> &rows, const SameFile &same = {});

// Which of `spellings`, the paths of the files sharing one key, `path`
// names: the only one, the one spelled like it, else the only one the stick
// says it is. nullopt when none of these says.
std::optional<std::size_t> spellingNamed(const std::vector<std::string> &spellings, const std::string &path,
                                         const SameFile &same = {});

// collapseCatalogRows() for Metadata Backup and Restore and for Clean Up:
// the same fold with OneLibrary's rating and comment left out, as they
// were before the OneLibrary reader read them (#105). Folded after
// export.pdb's, they only ever fill a blank, and the decisions these
// features make on the folded value were made and measured without them:
// a stale OneLibrary rating would hide a backed-up one from Restore, and a
// OneLibrary-only rating on a Clean Up survivor would release a group
// whose removal takes a rating export.pdb holds nowhere else. Showing
// such disagreements is a separate feature.
std::vector<domain::Track> withoutOneLibraryAnnotations(std::vector<domain::Track> rows);

// After a fold made withoutOneLibraryAnnotations(): each OneLibrary
// CatalogRowRef of `files` gets back the rating and comment its row in
// `rowsAsRead` holds. The folded Track keeps them out; the row refs carry
// them, because a save that writes or removes a row compares what that
// catalog holds now with what it held at the scan (#424).
void restoreOneLibraryRowAnnotations(std::vector<domain::Track> &files,
                                     const std::vector<domain::Track> &rowsAsRead);

// What a cleanup scan should group, given every catalog on the stick.
//
// Two answers, and the difference is a safety rule rather than a
// preference. With every catalog readable, the rows of all of them are
// folded into files, so a plan carries each catalog's row for a file and
// one save can remove them all. With ANY catalog unreadable, this
// returns the caller's single-catalog rows untouched and says so.
//
// A partial collapse is worse than none. A file whose Engine row was
// never seen looks Engine-free, so the plan carries no Engine row, the
// save removes only the rekordbox one, and Engine is left listing a file
// rekordbox no longer does -- the split state deduplication exists to
// prevent, manufactured by deduplication itself. Finding fewer duplicates
// is a poor outcome; misleading the writer about what a file is, is a
// destructive one.
//
// Streaming rows are dropped here rather than at the call site: their
// path names a cache on another machine, so they must never be a
// survivor or a doomed copy, and every caller needed the same filter.
struct CleanupScanRows
{
    std::vector<domain::Track> rows;
    // False when a catalog could not be read and `rows` is therefore the
    // caller's own single-catalog list.
    bool collapsedAcrossCatalogs = false;
};

CleanupScanRows collapseForCleanupScan(const CatalogTracks &catalogs,
                                        const std::vector<std::string> &unreadableCatalogs,
                                        std::vector<domain::Track> singleCatalogRows);

}  // namespace seabass::application
