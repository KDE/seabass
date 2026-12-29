// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "infrastructure/hashing/sha256.hpp"

namespace seabass::infrastructure::track_import
{

struct FileCopyOptions
{
    application::CancellationToken cancel;
    // Called with the bytes written so far, after each piece.
    std::function<void(std::uint64_t)> progress;
    std::size_t chunkSize = std::size_t{1} << 20;
    // The copy is flushed to the device before it is read back and
    // renamed. False for a caller that copies many files and flushes the
    // stick once after the last of them (CopyAhead::flush()): until that
    // flush a pulled stick may leave a renamed file that is not whole,
    // which such a caller has to know and say.
    bool flushEach = true;
    // Called right before the copy gets its name, with what it holds: a
    // rename may be done and still answer with an error, and the caller then
    // knows the file by its bytes (#583).
    std::function<void(std::uint64_t bytes, const hashing::Sha256Digest &sha256)> beforePlacing;
};

// What copyFileVerified did. Exactly one of the three is the answer:
// copied, cancelled, or an error.
struct FileCopyResult
{
    bool copied = false;
    bool cancelled = false;
    // Why not, in words for a result list. Empty when copied or cancelled.
    std::string error;
    // When copied: the file's size and the SHA-256 of its bytes, which is
    // what the destination was read back and found to hold.
    std::uint64_t bytes = 0;
    hashing::Sha256Digest sha256{};
    // When copied, for an audio file of 2 MB or more: the hash of its
    // first and last MB (undoEndsHashOf()), read from the source while it
    // was proven unchanged, so Undo Last Save can compare the copy without
    // reading it back (#413). Empty otherwise.
    std::string endsSha256;
    // When copied: the source's modification time, as it was read. The
    // copy is given it too, but a filesystem that refuses the time leaves
    // the copy at the time it was made.
    std::filesystem::file_time_type sourceModified{};
};

// Copies one audio file onto a stick, for the track import.
//
// The bytes go to "<destination>.seabass-import-tmp" piece by piece, never
// all in memory (copyFileDurablyAtomic reads its whole source first and is
// for databases). When the source is read to its end the copy is flushed
// to the device, read back and compared with what was read from the
// source, given the source's modification time, and only then renamed to
// `destination`. So a file under the destination's name is always a whole
// one: a cancel, a full stick, a pulled stick or a source that changed
// while it was read leave at most the temporary file, which the next copy
// to that place removes, and sweepImportLeftovers() the next import into
// that folder.
//
// A source that was written to while it was read (its size or its
// modification time is another afterwards) is not imported: a tagger
// rewrites a tag in place, at the same size. A rewrite within one tick
// of the source filesystem's clock (2 s on FAT) is not seen.
//
// Refuses, touching nothing: a destination that exists (the import plan
// picks a free name; this never replaces a file), a place it could not
// look at, a source that is not a regular file. Folders above the
// destination are created, and taken away again, while empty, when the
// copy does not arrive.
//
// A file that comes to `destination` while the copy is made is not replaced
// either: the last rename is renameNoReplace(), which says on which
// filesystems a gap is left between its look and the rename.
//
// Two things are the caller's: that `destination` is inside the stick,
// and that no other copy goes there meanwhile (the stick's write lock).
// Two copies into one new folder at the same time may take that folder
// from each other: one copy at a time.
//
// The read-back is of the file as the operating system has it, which may
// be its cache rather than the device: it proves the temporary file holds
// these bytes and nothing else (a stale one that was not emptied would
// not), not that the stick's flash does.
//
// Never throws.
[[nodiscard]] FileCopyResult copyFileVerified(const std::filesystem::path &source,
                                              const std::filesystem::path &destination,
                                              const FileCopyOptions &options);

// The suffix of the temporary file.
inline constexpr const char *ImportTempSuffix = ".seabass-import-tmp";

// The suffix of a file copied ahead and verified, waiting for the save
// that gives it its rows: "<destination>.seabass-import-ok" (CopyAhead).
inline constexpr const char *ImportVerifiedSuffix = ".seabass-import-ok";

// The waiting files (ImportVerifiedSuffix) a live CopyAhead of this
// process holds: the ones sweepImportLeftovers() leaves. A waiting file
// nothing holds is a leftover, of an import that was interrupted: no
// library names it, and no save will take it. Paths compare by
// application::normalizedPathKey, so two spellings of one file are one,
// and so, on a stick that tells case apart, are two names that differ
// only in case: the safe direction, the file is kept.
//
// holdImportWaitingFile() returns false, holding nothing new, when the
// file is held already. Never throw.
[[nodiscard]] bool holdImportWaitingFile(const std::filesystem::path &waiting);
void releaseImportWaitingFile(const std::filesystem::path &waiting);
[[nodiscard]] bool importWaitingFileHeld(const std::filesystem::path &waiting);

// Whether the file at `path` is a regular file (a link is not one, nor is
// what it points to) of `bytes` whose SHA-256 is `sha256`, read whole
// now. Empty when it is; otherwise why not, naming the file by its name
// only. Never throws.
[[nodiscard]] std::string fileMatches(const std::filesystem::path &path, std::uint64_t bytes,
                                      const hashing::Sha256Digest &sha256);

// Resume: whether the regular file at `waiting` (a waiting file an
// interrupted import left, which nothing holds) holds exactly the bytes
// of `source` now, read whole, both of them: then it is taken as it is,
// with nothing copied, and the answer is `copied` with the size, the
// digest and the source's time, as copyFileVerified() would give them.
// Otherwise neither copied nor cancelled, error empty: the caller copies
// again. The name alone never proves a file whole (a stick pulled before
// CopyAhead::flush() may leave a renamed file that is not), the bytes do.
// A source written to while it was read is not taken. Touches nothing.
// Never throws.
[[nodiscard]] FileCopyResult takeWaitingFile(const std::filesystem::path &source,
                                             const std::filesystem::path &waiting,
                                             const application::CancellationToken &cancel);

// Removes what interrupted copies left in `folder`: the regular files
// directly in it whose name ends with ImportTempSuffix, and those whose
// name ends with ImportVerifiedSuffix that no live CopyAhead holds
// (importWaitingFileHeld()); nothing else.
// A link is never followed nor removed, whatever its name; nothing below
// the folder is looked at. `folder` has to be inside `stickRoot`, and
// every folder from the root down to it a folder and not a link;
// otherwise, and for a folder that is not there, nothing is removed.
// Returns the files removed. Never throws.
//
// For the import, which calls it for the folders it copies into before
// the first copy into each: a leftover is a whole file's worth of room
// that no library names and that nothing else would ever take away.
std::vector<std::filesystem::path> sweepImportLeftovers(const std::filesystem::path &stickRoot,
                                                        const std::filesystem::path &folder);

// A file an interrupted import left on the stick, as Library Health
// finds it: a waiting file (ImportVerifiedSuffix, copied whole by its
// name but not yet taken into a library) or a temporary one
// (ImportTempSuffix, a copy stopped part way).
struct ImportLeftover {
    std::filesystem::path path;
    bool whole = false;  // a waiting file, not a temporary one
    std::uint64_t bytes = 0;
};

// The folder every import copies into, below the stick root.
inline constexpr const char *ImportContentsFolder = "Contents";

// Every leftover under `<stickRoot>/Contents`, at any depth: each regular
// file whose name is longer than and ends with ImportVerifiedSuffix or
// ImportTempSuffix and that no live CopyAhead of this process holds.
// Only real folders are walked, never a link, and a link is never
// reported; a folder that cannot be read is passed over. Reads only.
// Throws application::OperationCancelled when `cancel` is set.
std::vector<ImportLeftover> findImportLeftovers(const std::filesystem::path &stickRoot,
                                                const application::CancellationToken &cancel);

// Empty when `path` is, right now, a leftover findImportLeftovers() would
// report: provably a file Seabass made. Otherwise why it is not, in words
// for the user. Asked again just before a leftover is removed. Never throws.
//
// What proves it Seabass's: the two suffixes are names only Seabass gives
// (a copy is renamed away from them before any library row names it, so
// no row names a leftover); it sits under the stick's Contents folder,
// where imports copy, reached through real folders only; it is a regular
// file, not a link; and no import of this run is copying into it.
std::string importLeftoverRefusal(const std::filesystem::path &stickRoot, const std::filesystem::path &path);

}  // namespace seabass::infrastructure::track_import
