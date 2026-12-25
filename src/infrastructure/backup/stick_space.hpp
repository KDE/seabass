// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <system_error>

namespace seabass::infrastructure::backup
{

// Whether a stick can afford to hold this library's backups, and the
// numbers a person needs to decide what to do about it.
//
// A backup is written to the stick before anything on it changes and it
// stays there afterwards, so a stick with no room for it cannot be saved
// to: such a save is refused (SaveContext::shortOfRoom()). That is worth
// saying before the first change is staged rather than after the work is
// done, which is why this is measured when an edit session opens.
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
    // this backup is on it". The name is from when such a backup was to go
    // to this computer; none ever does.
    bool backupGoesLocal() const;
};

// Measures `stickRoot`. Never throws: an unreadable or absent stick comes
// back all zeros, which reads as "nothing to warn about" rather than as a
// warning nobody can act on.
StickSpace measureStickSpace(const std::filesystem::path &stickRoot);

// The bytes a write at `path` can use, or nothing when the volume cannot
// say: the call fails, or it answers 0 free of a capacity of 0, as some
// network and phone mounts do. For a check that must not read "could not be
// asked" as "full".
std::optional<std::uint64_t> freeBytesIfKnown(const std::filesystem::path &path);

// The same, 0 when the volume cannot say: for a caller that would rather
// refuse than write on a guess, and for the texts.
std::uint64_t availableBytes(const std::filesystem::path &path);

// Test seam: while set, freeBytesIfKnown() answers with it, so a test can have
// a stick of any size without filling a disk.
using FreeBytesMeter = std::function<std::optional<std::uint64_t>(const std::filesystem::path &)>;
void setFreeBytesMeterForTesting(FreeBytesMeter meter);

}  // namespace seabass::infrastructure::backup
