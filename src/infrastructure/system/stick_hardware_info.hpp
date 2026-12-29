// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <iosfwd>
#include <string>
#include <optional>
#include <string_view>

#include "domain/stick_speed_advice.hpp"
#include "infrastructure/media/volume_label.hpp"

namespace seabass::infrastructure::system
{

// Whether a stick identifier is the fallback, "<label>-<size in bytes>",
// for a stick with this label: not a volume's own, and shared by any two
// sticks of one kind with one name.
inline bool isFallbackStickIdentifier(std::string_view identifier, std::string_view stickLabel)
{
    const std::size_t dash = identifier.rfind('-');
    if (dash == std::string_view::npos || dash + 1 == identifier.size()
        || identifier.find_first_not_of("0123456789", dash + 1) != std::string_view::npos) {
        return false;
    }
    // On Linux with "_" for a space (labelForIdentifier()).
    const std::string_view label = identifier.substr(0, dash);
    return label == stickLabel || media::recordedLabelMayBe(label, stickLabel);
}

// Best-effort hardware facts about a mounted stick, resolved from its
// mount point alone (the GUI only ever has stick root paths, never a raw
// device node). Every field defaults to "unknown" rather than throwing --
// this backs an informational statistics page, not a write path, so a
// partial answer beats a hard failure.
struct StickHardwareInfo
{
    std::string filesystem;    // lowercase OS-reported type, e.g. "vfat", "exfat", "ntfs3"; empty if undetectable
    std::uint64_t totalBytes = 0;
    std::uint64_t freeBytes = 0;  // available to this user, not raw free blocks (matches "df"'s own convention)
    // The filesystem's allocation unit (FAT cluster): a stick formatted
    // with tiny clusters has a huge allocation table and pays one USB
    // command per cluster run when reading a fragmented file. 0 if
    // unknown.
    std::uint64_t clusterBytes = 0;
    // The negotiated USB link speed, not the physical connector shape
    // (USB-A vs USB-C): the kernel exposes the former via a plain sysfs
    // attribute on the USB device, but has no portable, generic way to
    // expose the latter for an arbitrary mass-storage device -- see
    // linux_stick_hardware_info.cpp's own comment for why speed class is
    // used as the practical stand-in for "which USB generation/port."
    std::string usbSpeedLabel;  // e.g. "480 Mbps (USB 2.0 High-Speed)"; empty if not detected as a USB device
    double usbSpeedMbps = 0.0;  // 0 if unknown
    // Which port of this computer the stick is in: on Linux the USB
    // device's sysfs name, bus and port path ("2-1.3"), which stays the
    // same for the same socket. Empty where it is not read (macOS,
    // Windows) or not a USB device.
    std::string usbPort;
    // What the stick itself can do (USB 2 only, or USB 3 whatever the port
    // gives it) and whether this computer has a faster socket than the one
    // in use (#351): read from sysfs on Linux, "not known" everywhere else
    // and wherever sysfs does not say.
    domain::StickSpeedFacts::StickGeneration usbGeneration = domain::StickSpeedFacts::StickGeneration::Unknown;
    std::optional<bool> computerHasFasterPort;
    // Best-effort stable identifier for this specific physical stick
    // (filesystem UUID when available), so benchmark history can tell
    // "same stick, different session" apart from "different stick."
    // Falls back to stickLabel + total capacity when no UUID is
    // available -- never empty.
    std::string stickIdentifier;
    bool identifierIsFallback = false;  // that fallback: no UUID, so it says little about which stick this is
    // The identifier an earlier build gave this stick: on Linux the label +
    // capacity one, where the /proc/mounts lookup missed a mount point
    // holding a space (or tab, newline, backslash) or given with a trailing
    // slash; on macOS the volume's UUID for a folder that is not the
    // volume's mount point (#189). Backups and history recorded under it
    // are this stick's. Empty when the identifier did not change.
    std::string legacyStickIdentifier;
};

StickHardwareInfo readStickHardwareInfo(const std::string &mountPoint, const std::string &stickLabel);

// The /proc/mounts line for a mount point, its escapes decoded and a
// trailing slash ignored: the last /dev/ device mounted there (the one on
// top) and its filesystem type. Pure, so it can be tested on any platform.
struct MountEntry
{
    std::string device;
    std::string filesystem;
    // The earlier lookup, which compared the raw field, found a /dev/
    // device too. When it did not, the stick had the fallback identifier.
    bool rawDeviceMatch = false;
};

MountEntry findMountEntry(std::istream &mounts, const std::string &mountPoint);

}  // namespace seabass::infrastructure::system
