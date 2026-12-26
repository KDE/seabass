// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "application/ports/cancellation_token.hpp"

namespace seabass::infrastructure::stick_backup
{

struct TreeEntry
{
    std::string relativePath;  // forward slashes, no leading or trailing slash
    bool isDirectory = false;
    std::uint64_t size = 0;
    std::int64_t mtimeUnix = 0;
};

struct TreeWalk
{
    std::vector<TreeEntry> entries;    // sorted by relativePath, so a parent precedes its children
    std::vector<std::string> skipped;  // "<path>: <reason>" -- symlinks, unreadable entries
    std::uint64_t totalFileBytes = 0;
    bool cancelled = false;
    // Set when the stick itself could not be read: its root would not open,
    // or was gone once the walk was over. `entries` then says nothing about
    // what is on the stick.
    std::string rootError;
    // The root did not list to the end: `entries` is on the stick, and
    // nothing is known about the rest.
    bool rootListedInPart = false;
    // Where the walk could not look, so a path missing from `entries` there
    // is not known to be gone: "Contents/Album/" for what is below a folder,
    // "Contents/a.mp3" for that entry and what is below it.
    std::vector<std::string> unreadable;
    // Of those, where something other than a refused permission stopped it.
    std::set<std::string> broken;
    // Of those, names a Mac lists and cannot read (#486, #487).
    std::set<std::string> unreadableNames;
    // Whether `relativePath` is in one of those places.
    bool couldNotLookAt(std::string_view relativePath) const;
    // `unreadable` composed, for couldNotLookAt(), and the first and last
    // place it was composed from: composed again only when those changed.
    mutable std::vector<std::string> unreadableComposed;
    mutable std::vector<std::string> unreadableComposedFrom;
    // A restore's leftover transient files (isRestoreLeftover): never in
    // `entries`, so no backup stores one, but listed here so a restore
    // can remove the ones a stopped run left behind.
    std::vector<std::string> restoreLeftovers;
};

// What a restore names its own transient files on the target: a file
// being written, and a database's old -wal, -journal or -shm moved aside
// while the restored main file is put in place. Either is left behind
// only by a run that stopped there, and is never part of the library.
inline constexpr std::string_view RestoreTempSuffix = ".seabass-restore-tmp";
inline constexpr std::string_view RestoreAsideSuffix = ".seabass-restore-aside";
// Beside a -wal or -journal moved aside: what the main file it belongs to
// was when it was moved (size, mtime, SHA-256 of the whole file), so the
// log is only ever put back beside that same main file.
inline constexpr std::string_view RestoreAsideMainSuffix = ".seabass-restore-aside.main";
// A second aside of the same log: the live one, moved while one an
// earlier, stopped restore left still holds the first name. When both
// are there, this one is the newer.
inline constexpr std::string_view RestoreSecondAsideSuffix = ".seabass-restore-aside.2";

// A file a restore names one of those: `relativePath` ends in the temp
// suffix, or has ".seabass-restore-aside" in its name (an aside, a second
// aside, a record, or the temporary file a record is written through).
// Never part of the library; a restore decides what to do with each.
bool isRestoreLeftover(std::string_view relativePath);

// Names that are never part of a stick's library and are often not even
// readable: OS metadata directories at the root, SQLite's regenerable
// -shm files anywhere, a restore's own transient files (above),
// Seabass's own write lock, and its record of what the last restore wrote
// onto this stick (restored_databases.hpp).
bool isExcludedFromBackup(std::string_view relativePath, bool isDirectory);

// Whether not being able to read `place` (a TreeWalk::unreadable entry) takes
// nothing from a backup: what no backup takes, and, when it is only refused
// (`broken` false), the system's folders that a healthy stick may keep closed.
bool isUnreadableOnAHealthyStick(std::string_view place, bool broken);

// One stat-only pass over the stick: what is there, how big, when last
// written. Never opens a file. Symlinks are skipped and reported (a
// backup stores files, never links); errors on individual entries are
// reported and skipped rather than aborting the walk (a stick pulled
// mid-walk or a permission-denied entry should not take the whole run
// down). Checks `cancel` periodically.
//
// An entry that is gone by the time it is looked at is gone; one that
// cannot be looked at for any other reason is in TreeWalk::unreadable.
TreeWalk walkStickTree(const std::filesystem::path &root, application::CancellationToken cancel);

// Whether the stick's root can be listed. Unlike DirectoryReader, which
// takes a folder without read permission for an empty one. The walk asks
// the same of every folder below it that seems empty.
bool stickRootReadable(const std::filesystem::path &root, std::error_code &ec);

// Test seam, unset in the app: an error to meet at this point of the walk,
// where a real folder cannot be made to fail on every system. Called with
// "" for the root.
// MayRead: a folder that opened and has nothing in it, asked whether it may
// be read at all.
enum class WalkStep { Open, List, Look, MayRead };
extern std::function<std::error_code(WalkStep step, const std::string &relativePath)> walkErrorForTesting;

// Two names the folder lists as one, or, on a Mac (`onAMac`), two accented
// names that differ only in how an accent is stored or in case and open one
// file: neither has been read, nor anything below them, and both are taken
// out of `entries` into `unreadable` (#486, #487). Run by walkStickTree on
// the sorted entries of the stick at `root`.
void leaveOutNamesListedTwice(TreeWalk &walk, const std::filesystem::path &root, bool onAMac);

// Test seam, unset in the app: whether the composed spelling of a listed name
// opens the same entry as the listed one, as macOS answers it for a FAT32 or
// exFAT stick (#489), or whether two listed names open one entry (#487). Set,
// the walk acts as on a Mac: every folder counts as listing names
// decomposed, and a listed accented name that is not found is one it
// cannot read.
extern std::function<bool(const std::filesystem::path &listed, const std::filesystem::path &composed)> sameEntryForTesting;

// Unix seconds from a std::filesystem timestamp, truncated toward zero.
std::int64_t toUnixSeconds(std::filesystem::file_time_type time);
std::filesystem::file_time_type fromUnixSeconds(std::int64_t seconds);

// A path as an archive entry name or a manifest key: UTF-8 with forward
// slashes on every platform, so a key written on Windows matches one
// read on a Mac. This is the one definition of that spelling; every
// archive entry and every manifest key goes through it. It is
// deliberately not called pathToUtf8: that name, tree-wide, means the
// native form (src/infrastructure/paths/utf8_path.hpp), and a same-named
// function that answered with slashes would hide it inside this
// namespace. The way back is seabass::pathFromUtf8, which reads either
// separator.
std::string archiveNameOf(const std::filesystem::path &path);

}  // namespace seabass::infrastructure::stick_backup
