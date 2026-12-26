// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"

// The genres a save hands its record writers (#368 S3,
// SaveContext::AfterCommit::genres), read from the stick as the save left
// it: after the commit, after a cancel that kept what landed, after a
// change that was skipped. Never from what the save meant to write. A
// save that went back hands on nothing.
namespace seabass::gui
{

// Every library's rows as read after the commit. A library that could not
// be read, or (export.pdb, Engine) is not on the stick, is nullopt;
// OneLibrary only counts when the stick has one.
struct GenreLibraries
{
    std::string stickRoot;
    std::optional<std::vector<domain::Track>> rekordbox;  // export.pdb
    bool oneLibraryOnStick = false;
    std::optional<std::vector<domain::Track>> oneLibrary;
    std::optional<std::vector<domain::Track>> engine;  // streaming rows left out
    // Why a library could not be read, for the log; empty when every one
    // that is there was.
    std::string error;

    // export.pdb, Engine and (when there is one) OneLibrary were all read.
    bool whole() const { return rekordbox && engine && (!oneLibraryOnStick || oneLibrary); }
};

// Reads every library of the stick, never throwing. `rekordboxPath` and
// `enginePath` are the save's catalogs; one left empty is looked for
// beside the other (catalogPathFor), so a save that names only Engine
// still compares with the rekordbox the stick holds. The live files are
// read, never a read copy.
GenreLibraries readGenreLibraries(const std::string &stickRoot, const std::string &rekordboxPath,
                                  const std::string &enginePath);

// How many times readGenreLibraries has run in this process: for tests
// that a save which needs no genres opens no library for them.
std::uint64_t genreLibraryReadsForTesting();

// The pathKey of each file in `written`, as the record keys it; a file
// whose key cannot be made is left out. Never throws.
std::set<std::string> writtenGenreKeys(const std::string &stickRoot, const std::vector<std::string> &written);

// What the record writers are told, from `libraries` and the files whose
// genre this save wrote (PendingChange::genresWritten of every change
// that landed):
//
// agreed: EVERY file all libraries agree on, whether or not the save
//   touched it, keyed as the record keys it: its pathKey and export.pdb's
//   own stick-relative spelling of the path, never Engine's. Engine's rows
//   are the file's as the planner pairs them (engineUpdatePairs), and a
//   row it leaves unpaired at the path of a paired one is a second row of
//   that file. Agree means export.pdb has the file under one spelling of
//   its path, Engine has at least one row of it, and every row of it in
//   export.pdb, Engine and OneLibrary has the same genre by
//   application::sameGenre (case and outer blanks ignored); the genre kept
//   is export.pdb's exact text, "" for none on every side. A file with
//   several rows in a library agrees only if all of them do. A genre one
//   library alone holds is not here, so the record carries the one
//   recorded before.
// unknownKeys: the pathKey of every written file that could not be read
//   back: a library not read (then every written file), the file missing
//   from export.pdb or Engine, held by export.pdb under two spellings
//   (#473), sharing one Engine path with another file, or with a genre a
//   library could not read (Track::genreUnread). A file with such a genre
//   is never agreed either.
// apartKeys, apartPaths, unknownPaths (#474): a plain key under which the
//   stick tells two files apart goes into apartKeys, every spelling of
//   those files into apartPaths, and such a file's unknown comes as its
//   spellings in unknownPaths, not as the key both share. A key the stick
//   cannot tell apart stays in unknownKeys.
// changed: a genre was written (`written` is not empty).
infrastructure::local::GenresAfterCommit genresFrom(const GenreLibraries &libraries,
                                                    const std::vector<std::string> &written);

}  // namespace seabass::gui
