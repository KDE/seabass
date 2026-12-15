// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

namespace seabass::infrastructure
{

struct BulkWriteStrategyInputs
{
    int itemCount = 0;
    std::uintmax_t existingFileBytes = 0;
    // The stick's read speed as the USB Stick Performance page measured
    // it (infrastructure::local::StickPerformanceHistory), when it has.
    // Only ever the read side of the copy: never taken for its write.
    std::optional<double> knownSequentialBytesPerSec;
    // What earlier saves measured of this stick in this port
    // (domain::measuredWriteCostsFor): write speed over scratch commits
    // of a megabyte or more, seconds per playlist edit written directly, and
    // seconds OneLibrary's WAL fold took. Each unset when not measured.
    std::optional<double> measuredWriteBytesPerSec;
    std::optional<double> measuredEditSeconds;
    std::optional<double> measuredFoldSeconds;
    // Skip the minimum item count and decide on the estimate alone. For a
    // save made only of playlist edits: each one is its own commit and
    // round of fsyncs against the stick, and the scratch route's extra
    // parts are already proven on the save path, so a handful of them is
    // no reason to write the stick change by change. The size comparison
    // still applies: a database large enough to cost more to copy twice
    // than to write directly stays direct.
    bool anyItemCount = false;
    // What closing one written file costs on the target, on top of the
    // write itself (closeSecondsOnFilesystemOf()): a tenth of a second on a
    // FAT stick mounted with "flush", nothing elsewhere. A direct write
    // pays it closesPerItem times per item; the whole-file route closes
    // its files on local scratch, and the stick's few at the commit.
    double closeSeconds = 0.0;
    // How many files one item closes on the target when written directly.
    // An SQLite commit in rollback-journal mode creates, writes and closes
    // its -journal, so one at least; an imported track was measured at
    // nine on an Engine m.db (one per transaction).
    int closesPerItem = 1;
};

// True if copying the whole existing file to fast local scratch, applying
// all itemCount writes there, and copying the result back in one pass is
// CLEARLY faster than itemCount direct writes against the real (possibly
// slow, removable) target -- not just marginally faster, so a handful of
// edits always takes the simpler, already-proven direct path instead of
// the extra moving parts (scratch copy, atomic swap) the whole-file
// route needs. See the .cpp for the constants and reasoning behind them.
bool shouldUseWholeFileReplace(const BulkWriteStrategyInputs &inputs);

// What one close of a written file costs on the filesystem `path` is on,
// for BulkWriteStrategyInputs::closeSeconds: 0.1 on Linux for a vfat
// mount with "flush", the 100 ms the kernel sleeps at the last close of a
// writable file there, which is how desktops mount a FAT32 stick. Zero
// for anything else, on any other platform, and for a path whose mount
// cannot be told.
double closeSecondsOnFilesystemOf(const std::filesystem::path &path);
// The same, from the text of a /proc/self/mountinfo, for a path already
// made absolute and free of symlinks. For the test.
double closeSecondsFromMountInfo(std::string_view mountInfo, std::string_view absolutePath);

// Soft preflight only for the whole-file-replace route above: false just
// means "use the direct per-item writes instead", never an error.
// Running out of space mid-swap (old file + new temp file briefly
// coexisting on the target's filesystem, plus the scratch copy and its
// per-change checkpoint on temp storage) would be a strictly worse failure mode than the simpler path
// this falls back to. Shared by every call site that stages a whole-file
// replace (sync, cleanup, library-consistency repair) rather than
// duplicating the same two checks in each. `scratchParent` is the folder
// the scratch copy's own folder will be made in. A folder that cannot be
// measured has no room.
bool hasRoomForWholeFileReplace(const std::filesystem::path &targetDir, const std::filesystem::path &scratchParent,
                                std::uintmax_t existingFileBytes);

}  // namespace seabass::infrastructure
