// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>

namespace seabass::infrastructure::backup
{

// Whether a stick can afford to hold this library's backups, and the
// numbers a person needs to decide what to do about it.
//
// A cue backup is written before anything on the stick changes and it
// stays there afterwards, so on a stick with no room the backup goes to
// local disk instead and undo stops being portable. That is worth saying
// before the first change is staged rather than after the work is done,
// which is why this is measured when an edit session opens.
struct StickSpace
{
    std::uint64_t capacityBytes = 0;
    std::uint64_t freeBytes = 0;
    // Every analysis file the library owns, which is what a whole-library
    // operation would back up. Nothing is staged when this is measured, so
    // there is no file list yet and the worst case is the honest bound --
    // the question being answered is whether this stick has room to be
    // edited against at all.
    std::uint64_t worstCaseBackupBytes = 0;

    // Free space a stick keeps in hand beyond the backup itself. One
    // constant, chosen rather than measured: a gigabyte is about a hundred
    // tracks, and 2% covers larger sticks where a flat gigabyte would be
    // meaninglessly small.
    std::uint64_t headroomBytes() const;

    // True when writing the worst-case backup would take the stick below
    // that headroom. `needed` is in the comparison because a single backup
    // can be larger than any fixed threshold: RV2 carries 1992 tracks and
    // 318 MB of analysis files, and at the same ~160 KB per track a
    // ten-thousand-track library is about 1.6 GB. So the question is never
    // "is this stick low" on its own, but "will it still have room once
    // this backup is on it".
    bool backupGoesLocal() const;
};

// Measures `stickRoot`. Never throws: an unreadable or absent stick comes
// back all zeros, which reads as "nothing to warn about" rather than as a
// warning nobody can act on.
StickSpace measureStickSpace(const std::filesystem::path &stickRoot);

// The same capacity and free space, without walking the analysis tree:
// worstCaseBackupBytes stays 0. For a caller that decides on free space
// alone (a save's tidy-up after it wrote), where the walk is the slow half
// of the measurement on a stick and its result goes unused.
StickSpace measureStickFreeSpace(const std::filesystem::path &stickRoot);

// What availableBytes() goes by.
struct SpaceFigures
{
    // Free on the filesystem. None for a tmpfs or ramfs mounted without a
    // size limit, which reports a size of zero.
    std::optional<std::uint64_t> filesystemBytes;
    // A filesystem that keeps its files in memory (Linux: tmpfs, ramfs).
    bool inMemory = false;
    // Memory free now; none when it cannot be read.
    std::optional<std::uint64_t> memoryBytes;
    // Free swap the files can move to: none for a ramfs.
    std::uint64_t swapBytes = 0;
};

// Asked of the system; nullopt and `ec` set when the volume cannot be asked.
std::optional<SpaceFigures> measureSpaceFigures(const std::filesystem::path &folder, std::error_code &ec);

// The bytes a write there can use. On a filesystem kept in memory the
// smaller of its own figure and memory plus swap: a tmpfs reports what is left of its size
// limit, usually half the RAM, whether or not that much RAM is free
// (#228). Either figure alone when the other is missing.
std::optional<std::uint64_t> usableBytes(const SpaceFigures &figures);

// The bytes a write in the folder `path` can use, nullopt and `ec` set
// when that cannot be measured: never to be shown as "0 free". A caller
// that would rather refuse than write on a guess refuses, and says the
// space could not be measured. The one measurement for the whole write
// side: saves, restore, clone, compact and the backup store all call this.
std::optional<std::uint64_t> availableBytes(const std::filesystem::path &path, std::error_code &ec);
std::optional<std::uint64_t> availableBytes(const std::filesystem::path &path);

// Throws std::runtime_error, with a text for the user, when `folder` has
// less than `needed` bytes free `toDo` ("to read its library"). One that
// cannot be measured is let through: a write that fails says so.
void requireFreeSpace(const std::filesystem::path &folder, std::uint64_t needed, const std::string &toDo);

// When set, asked instead of the system; nullopt is "cannot be measured"
// and sets `ec`. Set only while nothing else measures.
using SpaceMeter = std::function<std::optional<SpaceFigures>(const std::filesystem::path &, std::error_code &)>;
SpaceMeter &spaceMeterForTesting();

}  // namespace seabass::infrastructure::backup
