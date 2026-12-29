// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "application/ports/progress_reporter.hpp"
#include "domain/usb_filesystem.hpp"

namespace seabass::application
{

// How far a format() that failed got (#232). The caller starts it at
// Untouched; a formatter sets Begun just before the first step that may
// change the disk.
enum class FormatState {
    Untouched,  // nothing was written: a refused permission prompt, a check
    Busy,       // the system said the drive was busy at the first step; it
                // may or may not have wiped it before saying so
    Begun,      // the disk may be changed: the drive may be half formatted
};

// The disk to format, and who it was at the last look before the format. A
// path alone is where a disk is, and belongs to the next one plugged in: a
// formatter that waits for a person first (Windows' permission prompt)
// compares the rest again before it changes anything (#630).
struct DiskToFormat
{
    // The *disk*, not a partition (e.g. "/dev/sdb", not "/dev/sdb1").
    std::string wholeDiskPath;
    std::string hardwareSerial;  // "" when the device reports none
    std::string filesystemUuid;  // of one of its partitions; "" when none is mounted
    std::uint64_t capacityBytes = 0;
    bool hasNoPartitions = false;  // blank: no partition table at all
};

// Port for formatting a whole removable disk with a fresh MBR partition
// table and a single primary partition -- the only partitioning scheme
// this project ever creates, since GPT is a documented "formats fine,
// player refuses it" failure mode on real CDJ/XDJ/Engine OS hardware.
class UsbFormatter
{
public:
    virtual ~UsbFormatter() = default;

    // The largest volume this platform can actually create for the given
    // filesystem, if there's a real ceiling -- nullopt means no known
    // limit. Exists because Windows' own filesystem-creation path refuses
    // to create a FAT32 volume over 32GB (a Microsoft-imposed limit, not
    // a filesystem one); Linux's mkfs.vfat has no such ceiling. Callers
    // MUST check this before calling format() -- see
    // application::use_cases::FormatUsbStick, which refuses the whole
    // operation up front rather than discovering the failure after
    // the disk has already been wiped.
    virtual std::optional<std::uint64_t> maxSizeFor(domain::UsbFilesystem fs) const = 0;

    // This destroys any existing partition table and
    // everything on the disk. On success, the disk has one MBR primary
    // partition spanning the whole disk, formatted as `fs` with
    // `volumeLabel`. On failure, returns false and fills errorMessage.
    //
    // state comes in as Untouched and is set to Begun just before the first
    // step that may change the disk. A formatter may set it back for a
    // refusal of that step it recognises: Untouched when nothing was
    // written, Busy when the drive was busy (#232).
    virtual bool format(const DiskToFormat &disk, domain::UsbFilesystem fs, const std::string &volumeLabel,
                         std::string &errorMessage, FormatState &state, ProgressReporter &progress) = 0;
};

}  // namespace seabass::application
