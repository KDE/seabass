// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/bulk_write_strategy.hpp"

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace seabass::infrastructure
{

namespace
{

// Below this many seconds of direct writing, the difference between the
// two approaches is small in absolute terms regardless of what the
// formula below says, and the direct path's simplicity (no scratch copy,
// no atomic swap) is worth more than a saving of a couple of seconds. It
// was a count of 15 items when every item was taken to cost the same
// 0.2 s; 15 x 0.2 s is the same floor where closing a file is free, and
// it lets an item that costs more (a FAT stick mounted with "flush")
// reach it sooner.
constexpr double MinDirectSecondsForWholeFileReplace = 15 * 0.2;

// The whole-file route has to look CLEARLY better, not just marginally,
// before it's worth the extra moving parts -- avoids flip-flopping
// between strategies on borderline estimates that are themselves rough.
constexpr double SafetyMargin = 1.5;

// A conservative order-of-magnitude estimate of one direct reopen+write
// +fsync round trip against removable media, confirmed to be roughly this
// shape (a full database reopen plus a commit) for both
// LibdjinteropEngineCueWriter and OneLibraryCueWriter. Used for an item
// that is not a playlist edit, and for those too until a save has
// measured them on this stick (measuredEditSeconds): a sync writes many
// tracks inside one change, so a playlist edit's measured time says
// nothing about one of its items.
constexpr double ConservativePerItemWriteSeconds = 0.2;

// The kernel's sleep in fat_file_release() at the last close of a file
// written on a vfat mount with "flush" (fs/fat/file.c: msleep(100)).
constexpr double FatFlushCloseSeconds = 0.1;

// The write speed until a save has measured one on this stick, and the
// read speed too when nothing measured that. Deliberately
// pessimistic: guessing a stick is slower than it really is just costs a
// few direct writes' worth of time by not taking the whole-file route;
// guessing it's faster than it really is could make the whole-file route
// the slower choice without our knowing it.
constexpr double FallbackSequentialBytesPerSec = 5.0 * 1024 * 1024;

// The whole-file route's own work besides moving the file: its folder,
// the local copy and the per-change checkpoints of it on fast scratch
// storage. Measured at a few milliseconds for a 3.6 MB m.db on a USB 2
// stick (bench of 2026-12-14); counted generously.
constexpr double WholeFileFixedSeconds = 0.05;

}  // namespace

bool shouldUseWholeFileReplace(const BulkWriteStrategyInputs &inputs)
{
    if (inputs.itemCount < 1) {
        return false;
    }

    // Write: what saves measured, else the fallback. Not the Performance
    // page's read speed: a USB 3 stick that reads at 120 MB/s may write at
    // 10, and a copy planned at its read speed would take ten times what
    // the estimate said -- and, the copy route taken, no direct edit would
    // come along to show it. Read: the Performance page's figure, else
    // the write estimate.
    const double write = inputs.measuredWriteBytesPerSec.value_or(FallbackSequentialBytesPerSec);
    const double read = inputs.knownSequentialBytesPerSec.value_or(write);
    if (write <= 0.0 || read <= 0.0) {
        return false;
    }

    // A playlist edit this stick has been measured at is timed whole,
    // its closes included; anything else costs the conservative estimate
    // plus what closing its files costs on the target.
    const bool measuredEdit = inputs.anyItemCount && inputs.measuredEditSeconds && *inputs.measuredEditSeconds > 0.0;
    const double perItem = measuredEdit ? *inputs.measuredEditSeconds
                                        : ConservativePerItemWriteSeconds
                                              + std::max(inputs.closesPerItem, 0) * std::max(inputs.closeSeconds, 0.0);
    const double directSeconds = inputs.itemCount * perItem + inputs.measuredFoldSeconds.value_or(0.0);
    if (!inputs.anyItemCount && directSeconds < MinDirectSecondsForWholeFileReplace) {
        return false;
    }
    // The whole-file route crosses the slow medium twice: once reading
    // the existing file into scratch, once writing the patched copy back.
    const double bytes = static_cast<double>(inputs.existingFileBytes);
    const double wholeFileSeconds = WholeFileFixedSeconds + bytes / read + bytes / write;

    return wholeFileSeconds * SafetyMargin < directSeconds;
}

namespace
{

// A mount point as mountinfo writes it: space, tab, newline and backslash
// as three octal digits after a backslash.
std::string unescapeMountField(std::string_view field)
{
    std::string out;
    for (std::size_t i = 0; i < field.size(); ++i) {
        if (field[i] == '\\' && i + 3 < field.size()) {
            const std::string_view digits = field.substr(i + 1, 3);
            if (digits.find_first_not_of("01234567") == std::string_view::npos) {
                out += static_cast<char>((digits[0] - '0') * 64 + (digits[1] - '0') * 8 + (digits[2] - '0'));
                i += 3;
                continue;
            }
        }
        out += field[i];
    }
    return out;
}

bool isUnder(std::string_view path, std::string_view mountPoint)
{
    if (mountPoint == "/") {
        return !path.empty() && path.front() == '/';
    }
    return path.substr(0, mountPoint.size()) == mountPoint
        && (path.size() == mountPoint.size() || path[mountPoint.size()] == '/'); // path-ok: mount point of a file path
}

}  // namespace

double closeSecondsFromMountInfo(std::string_view mountInfo, std::string_view absolutePath)
{
    std::size_t bestLength = 0;
    bool found = false;
    double best = 0.0;
    std::istringstream lines{std::string(mountInfo)};
    std::string line;
    while (std::getline(lines, line)) {
        // id parent major:minor root mount-point options [optional...] - fstype source super-options
        std::istringstream words(line);
        std::vector<std::string> fields;
        for (std::string word; words >> word;) {
            fields.push_back(word);
        }
        std::size_t dash = 0;
        for (std::size_t i = 6; i < fields.size(); ++i) {
            if (fields[i] == "-") {
                dash = i;
                break;
            }
        }
        if (dash == 0 || dash + 3 >= fields.size()) {
            continue;
        }
        const std::string mountPoint = unescapeMountField(fields[4]);
        if (!isUnder(absolutePath, mountPoint) || (found && mountPoint.size() < bestLength)) {
            continue;
        }
        // The last of several mounts on one point is the one that is seen.
        found = true;
        bestLength = mountPoint.size();
        best = 0.0;
        if (fields[dash + 1] == "vfat") {
            std::istringstream options(fields[dash + 3]);
            for (std::string option; std::getline(options, option, ',');) {
                if (option == "flush") {
                    best = FatFlushCloseSeconds;
                }
            }
        }
    }
    return best;
}

double closeSecondsOnFilesystemOf(const std::filesystem::path &path)
{
#if defined(__linux__)
    std::error_code ec;
    const std::filesystem::path real = std::filesystem::weakly_canonical(std::filesystem::absolute(path, ec), ec);
    if (ec) {
        return 0.0;
    }
    std::ifstream in("/proc/self/mountinfo");
    if (!in) {
        return 0.0;
    }
    std::ostringstream text;
    text << in.rdbuf();
    return closeSecondsFromMountInfo(text.str(), pathToGenericUtf8(real));
#else
    (void)path;
    return 0.0;
#endif
}

bool hasRoomForWholeFileReplace(const std::filesystem::path &targetDir, const std::filesystem::path &scratchParent,
                                std::uintmax_t existingFileBytes)
{
    const auto target = backup::availableBytes(targetDir);
    const auto scratch = backup::availableBytes(scratchParent);
    // The scratch side holds the scratch copy and, while each change runs,
    // that copy's checkpoint (SaveContext::protectForThisChange()): two of it.
    return target && scratch && *target / 2 >= existingFileBytes && *scratch / 2 >= existingFileBytes;
}

}  // namespace seabass::infrastructure
