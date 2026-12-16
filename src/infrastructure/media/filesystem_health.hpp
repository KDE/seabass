// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace seabass::infrastructure::media
{

// Whether the filesystem holding `path` is mounted read-only.
//
// A stick pulled mid-write leaves FAT/exFAT inconsistent, and the kernel
// then refuses to write to it: Linux remounts it read-only on the first
// bad cluster count ("FAT-fs (sdb1): Filesystem has been set read-only"),
// which is how a save of a thousand small files reports a thousand
// failures for one cause. Asked before staging, it is one sentence
// instead ("the stick is read-only"), and asked of a save's own failure
// it names the reason rather than the file that happened to be first.
bool isMountedReadOnly(const std::string &path);

// The same question for a caller that must tell "not read-only" from
// "could not ask": no value when the filesystem gave no answer (the
// stick is failing, or went away). isMountedReadOnly() says false then.
std::optional<bool> mountedReadOnly(const std::string &path);

// Whether the device under `path` refuses writes itself (a switch, or a
// stick that has stopped taking them), not only the file system on it
// (#364). No value where the system does not tell the two apart: only
// Linux is asked, whose kernel has a flag of its own for it.
std::optional<bool> deviceReadOnly(const std::string &path);

// The device a path is mounted from, so that two moments can be compared:
// equal means that nothing was pulled, plugged in again or replaced in
// between. `diskSequence` is the kernel's: a new number for every disk that
// appears, and for every card put into a reader, also under the old name
// and with the same file system. nullopt where any of it cannot be read (an
// older kernel, no stick there) and off Linux. The folders are for tests.
struct MountedDevice
{
    std::string name;  // "sdb1"
    std::string diskSequence;
    std::string sectors;
    std::string filesystem;  // "vfat", "exfat"
    bool mountedReadOnly = false;
    bool deviceReadOnly = false;

    bool operator==(const MountedDevice &) const = default;
};
std::optional<MountedDevice> mountedDevice(const std::string &path,
                                           const std::filesystem::path &mounts = "/proc/self/mounts",
                                           const std::filesystem::path &blockDevices = "/sys/class/block");

// The device behind a mount point ("/dev/sdb1", "disk4s1", "E:"), or
// empty when it cannot be told. Only used to talk to the platform's own
// repair tool.
std::string deviceForMountPoint(const std::string &mountPoint);

// Whether this path is a filesystem's own mount point rather than a
// directory somewhere inside one. Repair works on a whole filesystem, so
// the difference is the difference between checking a USB stick and
// checking the disk the user's home directory is on.
bool isMountPointRoot(const std::string &path);

struct FilesystemRepairResult
{
    bool repaired = false;
    // Said to the user as-is: what happened, or why it could not run.
    std::string message;
    // The platform's own permission prompt was declined. Not a failure of
    // the repair, and not something to apologise for -- the user said no.
    bool declined = false;
    // The check ran and gave its verdict. False where it could not start,
    // or where nothing tells that from a check that failed (macOS and
    // Windows): only a verdict says something of the stick (#364).
    bool checked = false;
};

// Runs the platform's own filesystem check-and-repair on the stick at
// `mountPoint`, unmounting and remounting it around the repair where the
// platform needs that.
//
// Nothing here elevates Seabass itself. Each platform asks in its own
// way: polkit on Linux (udisks2 does the work), UAC on Windows (an
// elevated PowerShell, the same consent prompt formatting already uses),
// and diskutil on macOS, which asks only if the volume needs it.
//
// The Windows and macOS paths are written from their vendors' own
// documentation and have never been run on real hardware -- see
// docs/manual-testing.md.
FilesystemRepairResult repairFilesystem(const std::string &mountPoint);

}  // namespace seabass::infrastructure::media
