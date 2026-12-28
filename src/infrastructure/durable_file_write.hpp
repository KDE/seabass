// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <string>
#include <system_error>

namespace seabass::infrastructure
{

// Atomically (same-directory temp file + rename) and durably (the temp
// file is fsync'd / FlushFileBuffers'd before the rename; the
// containing directory is fsync'd after the rename on POSIX -- the
// standard "durable rename" pattern) replaces the file at `path` with
// `data`. Works whether or not a file already exists at `path` -- no
// partial/truncated file is ever visible there, and a crash right after
// this returns true can't lose the write to a write-back cache, which
// matters for this project's actual medium: a USB stick that can be
// pulled at any moment.
//
// Returns false, leaving whatever was at `path` before (if anything)
// completely untouched, if the write, fsync, or rename failed.
bool writeFileDurablyAtomic(const std::string &path, const std::string &data);

// Appends `data` to the file at `path`, creating it if needed, and
// makes it durable before returning: the write goes through O_APPEND
// (so a second process appending to the same file cannot overwrite this
// line) and is fsync'd, and a file this call created also gets its
// directory entry flushed. Returns false if any of that failed.
//
// For the append-only records this project keeps ON a stick, where the
// medium can be pulled between the write and the page cache reaching
// it: a line saying an audio file has been orphaned is worth nothing if
// the catalog edit is durable and the line is not.
bool appendToFileDurably(const std::string &path, const std::string &data);

// Same guarantee as writeFileDurablyAtomic(), but the new content comes
// from an existing file (sourcePath) instead of an in-memory buffer --
// for replacing a database file with a modified scratch copy of itself,
// where reading the whole thing into one std::string first and reusing
// the tested primitive above is simpler than a second streaming-copy
// implementation, and these files (library metadata, not embedded
// audio) are small enough that holding the whole thing in memory isn't
// a concern. Returns false, leaving targetPath untouched, if sourcePath
// can't be read.
bool copyFileDurablyAtomic(const std::string &sourcePath, const std::string &targetPath);

// The second half of the durable-rename pattern on its own: fsync the
// directory that contains `filePath`, so a rename/create/unlink of that
// entry survives a crash. No-op on Windows (MoveFileEx-based renames have
// no equivalent gap). Exposed for callers that do their own rename -- the
// stick backup's compaction replaces a multi-GB archive by rename and
// cannot go through writeFileDurablyAtomic()'s in-memory buffer.
//
// On FAT under Linux the whole filesystem is flushed first (syncfs()): a
// rename there makes a new entry, of 0 bytes, and the kernel fills it in up
// to half a minute later. The folder's fsync alone writes that empty entry
// out, or, over a file that was there, the old entry with its space already
// given up. The file's own fsync would fill it in, but a file moved out of
// a folder just made could then keep its old name on the stick as well.
//
// False, with `error` (when given) saying why, if the folder could not be
// opened or flushed. Most callers flush the folder as a last step and go
// on either way.
bool fsyncDirectoryContaining(const std::string &filePath, std::error_code *error = nullptr);

// For tests only: asked with the folder before each folder flush above; a
// non-empty answer fails that flush with it, an empty one lets it run.
// {} takes it away again. Set only while no save runs.
using DirectorySyncFailureForTests = std::function<std::error_code(const std::string &folder)>;
void setDirectorySyncFailureForTests(DirectorySyncFailureForTests failure);

// For tests only, Linux: the steps of a folder flush. Asked IsFat, anything
// but 0 makes it one on FAT; told Filesystem and Folder after the real
// flush, an error number fails it with that. {} takes it away again. Set
// only while no save runs.
enum class FolderFlushStep { IsFat, Filesystem, Folder };
using FolderFlushForTests = std::function<int(FolderFlushStep step, const std::string &folder)>;
void setFolderFlushForTests(FolderFlushForTests flush);

// Writes out everything still pending for the filesystem `path` is on, and
// returns once it is on the device. The durable writes above each flush
// their own file, but a save also writes things that are not worth an
// fsync apiece and are megabytes together: the backup archive, the log,
// the caches. Left to the kernel, those were written when the stick was
// unmounted, which is where the DJ then waited, with no progress and no
// idea why eject took half a minute. Asked for at the end of a save
// instead, under "Committing changes to the stick". False where the
// platform offers no such call (Windows without elevation) or it failed;
// nothing depends on the answer.
bool flushFilesystemOf(const std::string &path);

}  // namespace seabass::infrastructure
