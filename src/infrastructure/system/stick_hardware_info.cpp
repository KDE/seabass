// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/system/stick_hardware_info.hpp"

#include "domain/stick_performance.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/usb_sysfs.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#if defined(__linux__)
#include <sys/statvfs.h>

#include <libudev.h>
#include <memory>
#elif defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/statvfs.h>

#include "infrastructure/media/macos_disk_description.hpp"
#elif defined(_WIN32)
#include <windows.h>
#endif

namespace seabass::infrastructure::system
{

namespace
{

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

// Classifies a raw negotiated link speed (as reported by the OS, in
// Mbps) into the human label DJs actually recognize ("USB 2.0",
// "USB 3.0")  -- see the header's own doc comment for why this speed
// class, not physical connector shape, is what gets tracked.
std::string classifySpeed(double mbps)
{
    std::ostringstream label;
    if (mbps >= 19000) {
        label << "20 Gbps (USB 3.2 Gen2x2 SuperSpeed+)";
    } else if (mbps >= 9000) {
        label << "10 Gbps (USB 3.1/3.2 Gen2 SuperSpeed+)";
    } else if (mbps >= domain::kSuperSpeedMbps) {
        label << "5 Gbps (USB 3.0/3.1 Gen1 SuperSpeed)";
    } else if (mbps >= 400) {
        label << "480 Mbps (USB 2.0 High-Speed)";
    } else if (mbps >= 10) {
        label << "12 Mbps (USB 1.1 Full-Speed)";
    } else if (mbps > 0) {
        label << "1.5 Mbps (USB 1.0 Low-Speed)";
    } else {
        return "";
    }
    return label.str();
}

std::string fallbackIdentifier(const std::string &stickLabel, std::uint64_t totalBytes)
{
    return stickLabel + "-" + std::to_string(totalBytes);
}

// /proc/mounts writes space, tab, newline and backslash as \040, \011,
// \012 and \134.
std::string unescapeMountField(const std::string &field)
{
    std::string out;
    out.reserve(field.size());
    for (std::size_t i = 0; i < field.size(); ++i) {
        if (field[i] == '\\' && i + 3 < field.size()) {
            const char a = field[i + 1], b = field[i + 2], c = field[i + 3];
            if (a >= '0' && a <= '3' && b >= '0' && b <= '7' && c >= '0' && c <= '7') {
                out.push_back(static_cast<char>((a - '0') * 64 + (b - '0') * 8 + (c - '0')));
                i += 3;
                continue;
            }
        }
        out.push_back(field[i]);
    }
    return out;
}

std::string withoutTrailingSlash(std::string path)
{
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

}  // namespace

MountEntry findMountEntry(std::istream &mounts, const std::string &mountPoint)
{
    const std::string wanted = withoutTrailingSlash(mountPoint);
    MountEntry entry;
    std::string anyType;
    std::string line;
    while (std::getline(mounts, line)) {
        std::istringstream fields(line);
        std::string device, mount, fstype;
        if (!(fields >> device >> mount >> fstype)) {
            continue;
        }
        const bool isDevice = device.rfind("/dev/", 0) == 0;
        if (isDevice && mount == mountPoint) {
            entry.rawDeviceMatch = true;
        }
        if (unescapeMountField(mount) != wanted) {
            continue;
        }
        // Later lines are mounted on top of earlier ones: an autofs
        // placeholder comes first, the stick after it.
        anyType = fstype;
        if (isDevice) {
            entry.device = device;
            entry.filesystem = fstype;
        }
    }
    if (entry.device.empty()) {
        entry.filesystem = anyType;
    }
    return entry;
}

#if defined(__linux__)

namespace
{

std::string basename(const std::string &path)
{
    auto pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

}  // namespace

StickHardwareInfo readStickHardwareInfo(const std::string &mountPoint, const std::string &stickLabel)
{
    StickHardwareInfo info;

    MountEntry mount;
    {
        std::ifstream in("/proc/mounts");
        mount = findMountEntry(in, mountPoint);
    }
    info.filesystem = lower(mount.filesystem);
    {
        struct statvfs vfs{};
        if (statvfs(mountPoint.c_str(), &vfs) == 0) {
            info.totalBytes = static_cast<std::uint64_t>(vfs.f_blocks) * vfs.f_frsize;
            info.freeBytes = static_cast<std::uint64_t>(vfs.f_bavail) * vfs.f_frsize;
            // On vfat/exfat the kernel reports the cluster size as the
            // fragment size; confirmed 32 KiB on a real stick.
            info.clusterBytes = vfs.f_frsize;
        }
    }

    // USB speed + a stable identifier: both come from udev, keyed off the
    // device node backing this mount point.
    const std::string &devnode = mount.device;
    std::string labelInId = stickLabel;
    if (!devnode.empty()) {
        std::unique_ptr<udev, decltype(&udev_unref)> ctx(udev_new(), udev_unref);
        if (ctx) {
            std::unique_ptr<udev_device, decltype(&udev_device_unref)> dev(
                udev_device_new_from_subsystem_sysname(ctx.get(), "block", basename(devnode).c_str()),
                udev_device_unref);
            if (dev) {
                if (const char *uuid = udev_device_get_property_value(dev.get(), "ID_FS_UUID")) {
                    info.stickIdentifier = uuid;
                }
                if (const char *plain = udev_device_get_property_value(dev.get(), "ID_FS_LABEL")) {
                    const char *encoded = udev_device_get_property_value(dev.get(), "ID_FS_LABEL_ENC");
                    labelInId = media::labelForIdentifier(stickLabel, encoded != nullptr ? encoded : "", plain);
                }
                if (udev_device *usbDev =
                        udev_device_get_parent_with_subsystem_devtype(dev.get(), "usb", "usb_device")) {
                    if (const char *port = udev_device_get_sysname(usbDev)) {
                        info.usbPort = port;
                    }
                    if (const char *speed = udev_device_get_sysattr_value(usbDev, "speed")) {
                        double mbps = 0.0;
                        try {
                            mbps = std::stod(speed);
                        } catch (const std::exception &) {
                            mbps = 0.0;
                        }
                        info.usbSpeedMbps = mbps;
                        info.usbSpeedLabel = classifySpeed(mbps);
                        if (const char *syspath = udev_device_get_syspath(usbDev)) {
                            info.usbGeneration = usbGenerationOf(syspath);
                            info.computerHasFasterPort = fasterUsbSocketExists("/sys/bus/usb/devices", info.usbPort, mbps);
                        }
                    }
                }
            }
        }
    }

    const std::string fallback = fallbackIdentifier(labelInId, info.totalBytes);
    if (info.stickIdentifier.empty()) {
        info.stickIdentifier = fallback;
        info.identifierIsFallback = true;
    }
    // Before the mount field was unescaped, this lookup missed and the
    // stick was known by the fallback.
    if (!mount.rawDeviceMatch && info.stickIdentifier != fallback) {
        info.legacyStickIdentifier = fallback;
    }

    return info;
}

#elif defined(_WIN32)

// Unverified on real Windows hardware -- written against documented
// Win32 APIs (GetVolumeInformationW, GetDiskFreeSpaceExW) but this
// project's dev/test environment is Linux-only, see the class comment
// in stick_hardware_info.hpp. USB speed detection is not implemented
// here: unlike Linux's plain sysfs "speed" attribute, doing this
// properly on Windows needs SetupAPI/IOCTL_STORAGE_QUERY_PROPERTY
// device enumeration, a meaningfully bigger and riskier-to-get-right-
// unverified undertaking than this pass covers -- usbSpeedLabel/
// usbSpeedMbps are left at their "unknown" defaults on this platform
// for now.
StickHardwareInfo readStickHardwareInfo(const std::string &mountPoint, const std::string &stickLabel)
{
    StickHardwareInfo info;

    // Widened as UTF-8, not byte by byte: a mount point is usually "E:\",
    // but a volume mounted into an NTFS folder can be named anything.
    // make_preferred() because a page hands its mount point back
    // forward-slash ("E:/", gui/qt_path.hpp), which the check below would
    // otherwise have turned into "E:/\".
    std::wstring root = pathFromUtf8(mountPoint).make_preferred().wstring();
    if (!root.empty() && root.back() != L'\\') {
        root += L'\\';
    }

    wchar_t fsName[MAX_PATH + 1] = {};
    DWORD volumeSerial = 0;
    if (GetVolumeInformationW(root.c_str(), nullptr, 0, &volumeSerial, nullptr, nullptr, fsName, MAX_PATH)) {
        std::wstring wname(fsName);
        info.filesystem = lower(std::string(wname.begin(), wname.end()));
    }

    ULARGE_INTEGER freeAvailable{}, totalBytes{}, totalFree{};
    if (GetDiskFreeSpaceExW(root.c_str(), &freeAvailable, &totalBytes, &totalFree)) {
        info.totalBytes = totalBytes.QuadPart;
        info.freeBytes = freeAvailable.QuadPart;
    }
    DWORD sectorsPerCluster = 0, bytesPerSector = 0, freeClusters = 0, totalClusters = 0;
    if (GetDiskFreeSpaceW(root.c_str(), &sectorsPerCluster, &bytesPerSector, &freeClusters, &totalClusters)) {
        info.clusterBytes = static_cast<std::uint64_t>(sectorsPerCluster) * bytesPerSector;
    }

    // The volume serial plays the role ID_FS_UUID plays on Linux --
    // formatted exactly as WindowsRemovableMediaLocator formats it
    // (8 upper-case hex digits), so StickIdentity::libraryId() and this
    // identifier agree on the same stick.
    if (volumeSerial != 0) {
        char text[16] = {};
        std::snprintf(text, sizeof(text), "%08X", static_cast<unsigned int>(volumeSerial));
        info.stickIdentifier = text;
    } else {
        info.stickIdentifier = fallbackIdentifier(stickLabel, info.totalBytes);
        info.identifierIsFallback = true;
    }
    return info;
}

#elif defined(__APPLE__)

namespace
{

// Whether `path` is the mount point statfs reported for it, both resolved
// (/tmp is /private/tmp) and without a trailing slash.
bool isTheMountPoint(const std::string &path, const char *mountedOn)
{
    std::error_code ec;
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(pathFromUtf8(path), ec);
    if (ec) {
        return false;
    }
    return withoutTrailingSlash(pathToUtf8(resolved)) == withoutTrailingSlash(mountedOn);
}

}  // namespace

// statfs names the filesystem and the device behind a mount point, and
// DiskArbitration (the same description the locator reads) knows the
// volume's UUID and the drive's serial. Without this the whole struct was
// zeroes: every stick identified as "<label>-0", the weakest identity
// there is, so two sticks sharing a label were one stick to the edit
// locks and to every backup record written on a Mac.
StickHardwareInfo readStickHardwareInfo(const std::string &mountPoint, const std::string &stickLabel)
{
    StickHardwareInfo info;

    struct statfs fs{};
    if (::statfs(mountPoint.c_str(), &fs) == 0) {
        info.filesystem = lower(fs.f_fstypename);  // "msdos", "exfat", "apfs"
    }
    {
        struct statvfs vfs{};
        if (::statvfs(mountPoint.c_str(), &vfs) == 0) {
            info.totalBytes = static_cast<std::uint64_t>(vfs.f_blocks) * vfs.f_frsize;
            info.freeBytes = static_cast<std::uint64_t>(vfs.f_bavail) * vfs.f_frsize;
            info.clusterBytes = vfs.f_frsize;
        }
    }
    std::string volumeUuid;
    if (fs.f_mntfromname[0] != '\0') {
        if (const auto bsdName = media::bsdNameFromDevicePath(fs.f_mntfromname)) {
            if (const auto disk = media::describeDisk(*bsdName)) {
                volumeUuid = disk->volumeUuid;
            }
        }
    }
    // The volume's UUID names the stick only when the path IS the volume's
    // mount point. statfs answers for any path on the volume, so without
    // the comparison two folders on one disk (two test sticks under the
    // scratch root, #189) were one library to the edit locks, where Linux,
    // reading /proc/mounts, knows each by its label and size. A folder
    // opened as a library, or a library below a stick's root, was known by
    // the volume's UUID before this: that is its legacy identifier, so the
    // backups and history recorded under it are still found.
    //
    // The USB link speed has no equivalent of sysfs's "speed" attribute
    // here; IOKit reports a device's speed class rather than the
    // negotiated rate, so the performance page says nothing instead of
    // guessing.
    if (!volumeUuid.empty() && isTheMountPoint(mountPoint, fs.f_mntonname)) {
        info.stickIdentifier = volumeUuid;
    } else {
        info.stickIdentifier = fallbackIdentifier(stickLabel, info.totalBytes);
        info.identifierIsFallback = true;
        if (!volumeUuid.empty()) {
            info.legacyStickIdentifier = volumeUuid;
        }
    }
    return info;
}

#else

StickHardwareInfo readStickHardwareInfo(const std::string & /*mountPoint*/, const std::string &stickLabel)
{
    StickHardwareInfo info;
    info.stickIdentifier = fallbackIdentifier(stickLabel, 0);
    info.identifierIsFallback = true;
    return info;
}

#endif

}  // namespace seabass::infrastructure::system
