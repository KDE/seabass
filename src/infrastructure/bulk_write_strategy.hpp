// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace seabass::infrastructure
{

struct BulkWriteStrategyInputs
{
    int itemCount = 0;
    std::uintmax_t existingFileBytes = 0;
    // Real measured sequential throughput for this exact stick, when
    // available (see infrastructure::local::StickPerformanceHistory). Left unset by every caller
    // in this codebase today -- wiring that lookup in needs a mount
    // point/stick label these callers don't currently carry -- so a
    // conservative fallback below is used instead.
    std::optional<double> knownSequentialBytesPerSec;
    // Skip the minimum item count and decide on the estimate alone. For a
    // save made only of playlist edits: each one is its own commit and
    // round of fsyncs against the stick, and the scratch route's extra
    // parts are already proven on the save path, so a handful of them is
    // no reason to write the stick change by change. The size comparison
    // still applies: a database large enough to cost more to copy twice
    // than to write directly stays direct.
    bool anyItemCount = false;
};

// True if copying the whole existing file to fast local scratch, applying
// all itemCount writes there, and copying the result back in one pass is
// CLEARLY faster than itemCount direct writes against the real (possibly
// slow, removable) target -- not just marginally faster, so a handful of
// edits always takes the simpler, already-proven direct path instead of
// the extra moving parts (scratch copy, atomic swap) the whole-file
// route needs. See the .cpp for the constants and reasoning behind them.
bool shouldUseWholeFileReplace(const BulkWriteStrategyInputs &inputs);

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
