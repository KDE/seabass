// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/media/filesystem_health.hpp"

#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/statvfs.h>
#endif

#ifdef __linux__
#include <fstream>
#include <sstream>
#endif

#ifdef __APPLE__
#include <sys/mount.h>
#include <sys/param.h>
#endif

#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/process/run_command.hpp"

namespace seabass::infrastructure::media
{

namespace fs = std::filesystem;
using process::runCommand;

bool isMountedReadOnly(const std::string &path)
{
    return mountedReadOnly(path).value_or(false);
}

std::optional<bool> mountedReadOnly(const std::string &path)
{
    if (path.empty()) {
        return std::nullopt;
    }
#ifdef _WIN32
    // The volume the path sits on, which for a stick is its drive root.
    wchar_t root[MAX_PATH] = {};
    if (::GetVolumePathNameW(pathFromUtf8(path).c_str(), root, MAX_PATH) == 0) {
        return std::nullopt;
    }
    DWORD flags = 0;
    if (::GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0) == 0) {
        return std::nullopt;
    }
    return (flags & FILE_READ_ONLY_VOLUME) != 0;
#else
    struct statvfs info = {};
    if (::statvfs(path.c_str(), &info) != 0) {
        // Unreadable is not the same as read-only, and guessing either way
        // would put a wrong sentence in front of the user.
        return std::nullopt;
    }
    return (info.f_flag & ST_RDONLY) != 0;
#endif
}

namespace
{

// "/media/sebas/A3/" and "/media/sebas/A3" are the same place; "/" keeps
// its one character.
std::string trimTrailingSeparators(std::string path)
{
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) {
        path.pop_back();
    }
    return path;
}

#ifdef __linux__
// Mount points in /proc/self/mounts carry octal escapes for spaces
// ("\040") and a few other characters.
std::string decodeMountPoint(const std::string &raw)
{
    std::string decoded;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size()) {
            decoded += static_cast<char>(std::stoi(raw.substr(i + 1, 3), nullptr, 8));
            i += 3;
        } else {
            decoded += raw[i];
        }
    }
    return decoded;
}
#endif

}  // namespace

std::string deviceForMountPoint(const std::string &mountPoint)
{
    if (mountPoint.empty()) {
        return {};
    }
#if defined(_WIN32)
    wchar_t root[MAX_PATH] = {};
    if (::GetVolumePathNameW(pathFromUtf8(mountPoint).c_str(), root, MAX_PATH) == 0) {
        return {};
    }
    std::string drive = pathToUtf8(fs::path(root));
    // "E:\" -> "E:", which is what Repair-Volume's -DriveLetter wants
    // without its colon, and what the caller trims.
    while (!drive.empty() && (drive.back() == '\\' || drive.back() == '/')) {
        drive.pop_back();
    }
    return drive;
#elif defined(__APPLE__)
    struct statfs info = {};
    if (::statfs(mountPoint.c_str(), &info) != 0) {
        return {};
    }
    return info.f_mntfromname;  // "/dev/disk4s1"
#else
    // /proc/self/mounts, not /etc/mtab: the kernel's own view, and the one
    // that is right after a udisks2 mount this process never saw.
    std::ifstream mounts("/proc/self/mounts");
    std::string line;
    std::string best;
    std::string bestMount;
    while (std::getline(mounts, line)) {
        std::istringstream fields(line);
        std::string device;
        std::string where;
        if (!(fields >> device >> where)) {
            continue;
        }
        const std::string decoded = decodeMountPoint(where);
        // The longest mount point that is a prefix of the path: a stick
        // mounted under /media/<user>/<label> sits inside "/" too.
        if (mountPoint.rfind(decoded, 0) == 0 && decoded.size() > bestMount.size()) {
            bestMount = decoded;
            best = device;
        }
    }
    return best;
#endif
}

std::optional<bool> deviceReadOnly(const std::string &path)
{
#ifdef __linux__
    const std::string device = deviceForMountPoint(path);
    if (device.rfind("/dev/", 0) != 0) {
        return std::nullopt;
    }
    // Resolved: /dev/mapper/x is a link, and sysfs knows only "dm-0".
    std::error_code ec;
    const fs::path real = fs::canonical(device, ec);
    std::ifstream flag(fs::path("/sys/class/block") / (ec ? fs::path(device) : real).filename() / "ro");
    char value = 0;
    if (!flag.get(value) || (value != '0' && value != '1')) {
        return std::nullopt;
    }
    return value == '1';
#else
    (void)path;
    return std::nullopt;
#endif
}

std::optional<MountedDevice> mountedDevice(const std::string &path, const fs::path &mounts,
                                           const fs::path &blockDevices)
{
#ifdef __linux__
    const std::string wanted = trimTrailingSeparators(path);
    std::ifstream in(mounts);
    std::string line;
    std::string device;
    std::string options;
    MountedDevice found;
    while (std::getline(in, line)) {
        std::istringstream fields(line);
        std::string from;
        std::string where;
        std::string type;
        std::string how;
        // The last of several on one place is the one on top.
        if (fields >> from >> where >> type >> how && decodeMountPoint(where) == wanted) {
            device = from;
            found.filesystem = type;
            options = how;
        }
    }
    if (device.rfind("/dev/", 0) != 0) {
        return std::nullopt;
    }
    found.mountedReadOnly = options == "ro" || options.rfind("ro,", 0) == 0;
    std::error_code ec;
    const fs::path real = fs::canonical(device, ec);
    found.name = pathToUtf8((ec ? fs::path(device) : real).filename());
    const fs::path block = fs::canonical(blockDevices / found.name, ec);
    if (ec) {
        return std::nullopt;
    }
    const auto read = [](const fs::path &file) {
        std::string value;
        std::ifstream(file) >> value;
        return value;
    };
    found.sectors = read(block / "size");
    found.diskSequence = read(block / "diskseq");
    if (found.diskSequence.empty()) {
        found.diskSequence = read(block.parent_path() / "diskseq");  // a partition's is its disk's
    }
    const std::string readOnly = read(block / "ro");
    if (found.sectors.empty() || found.sectors == "0" || found.diskSequence.empty() || readOnly.empty()) {
        return std::nullopt;
    }
    found.deviceReadOnly = readOnly != "0";
    return found;
#else
    (void)path;
    (void)mounts;
    (void)blockDevices;
    return std::nullopt;
#endif
}

bool isMountPointRoot(const std::string &path)
{
    if (path.empty()) {
        return false;
    }
#if defined(_WIN32)
    wchar_t root[MAX_PATH] = {};
    if (::GetVolumePathNameW(pathFromUtf8(path).c_str(), root, MAX_PATH) == 0) {
        return false;
    }
    return trimTrailingSeparators(pathToUtf8(fs::path(root))) == trimTrailingSeparators(path);
#elif defined(__APPLE__)
    struct statfs info = {};
    if (::statfs(path.c_str(), &info) != 0) {
        return false;
    }
    return trimTrailingSeparators(info.f_mntonname) == trimTrailingSeparators(path);
#else
    std::ifstream mounts("/proc/self/mounts");
    std::string line;
    while (std::getline(mounts, line)) {
        std::istringstream fields(line);
        std::string device;
        std::string where;
        if (!(fields >> device >> where)) {
            continue;
        }
        if (trimTrailingSeparators(decodeMountPoint(where)) == trimTrailingSeparators(path)) {
            return true;
        }
    }
    return false;
#endif
}

namespace
{

#ifdef __linux__
// udisks2 addresses a block device by object path, the same shape the
// formatter builds for Block.Format.
std::string blockObjectPath(const std::string &devicePath)
{
    return "/org/freedesktop/UDisks2/block_devices/" + pathToUtf8(pathFromUtf8(devicePath).filename());
}
#endif

}  // namespace

FilesystemRepairResult repairFilesystem(const std::string &mountPoint)
{
    FilesystemRepairResult result;
    // A path inside a filesystem resolves to the filesystem it sits on --
    // a library opened from a folder would resolve to the disk holding the
    // user's home directory, and repairing that is not what anyone pressed
    // for. Only a mount point of its own is a drive to check.
    if (!isMountPointRoot(mountPoint)) {
        result.message = mountPoint + " is a folder on another drive, not a drive of its own, so Seabass did not "
                                      "try to check it.";
        return result;
    }
    const std::string device = deviceForMountPoint(mountPoint);
    if (device.empty()) {
        result.message = "Seabass could not tell which drive " + mountPoint + " is, so it did not try to repair it.";
        return result;
    }

#if defined(__linux__)
    // udisks2 does the work and polkit asks the user: nothing here runs as
    // root, and Seabass never sees a password. Filesystem.Repair needs the
    // filesystem unmounted, so it goes down and comes back around it.
    const auto unmounted = runCommand({"udisksctl", "unmount", "-b", device});
    if (unmounted.exitCode != 0) {
        const bool declined = unmounted.output.find("Not authorized") != std::string::npos;
        result.declined = declined;
        result.message = declined
            ? "The permission prompt was declined, so nothing was checked."
            : "Seabass could not unmount the stick to check it: " + unmounted.output;
        return result;
    }

    const auto repaired = runCommand({"gdbus", "call", "--system", "--dest", "org.freedesktop.UDisks2",
                                       "--object-path", blockObjectPath(device), "--method",
                                       "org.freedesktop.UDisks2.Filesystem.Repair", "{}"});
    // Mounted again either way: a stick left unmounted by a failed repair
    // is a worse place to be than where the user started.
    const auto remounted = runCommand({"udisksctl", "mount", "-b", device});
    if (repaired.exitCode != 0) {
        const bool declined = repaired.output.find("NotAuthorized") != std::string::npos
            || repaired.output.find("Not authorized") != std::string::npos;
        result.declined = declined;
        result.message = declined ? "The permission prompt was declined, so nothing was checked."
                                  : "The check could not run: " + repaired.output;
        return result;
    }
    // Repair() answers with whether the filesystem is consistent now.
    result.checked = true;
    result.repaired = repaired.output.find("true") != std::string::npos;
    result.message = result.repaired
        ? "The filesystem was checked and repaired."
        : "The check ran, but the filesystem is still damaged."
          + std::string(remounted.exitCode == 0 ? "" : " The stick could not be mounted again either.");
    return result;
#elif defined(__APPLE__)
    // diskutil asks for authorisation itself when the volume needs it, and
    // handles unmounting around its own repair.
    const auto repaired = runCommand({"diskutil", "repairVolume", device});
    result.repaired = repaired.exitCode == 0;
    result.checked = result.repaired;
    result.message = result.repaired ? "The filesystem was checked and repaired." : repaired.output;
    return result;
#elif defined(_WIN32)
    // Repair-Volume -OfflineScanAndFix is chkdsk /f, and wants an
    // administrator: the same UAC consent prompt formatting already uses,
    // never a password Seabass handles.
    std::string drive = device;
    if (!drive.empty() && drive.back() == ':') {
        drive.pop_back();
    }
    const std::string parameters = "-NoProfile -ExecutionPolicy Bypass -Command \"Repair-Volume -DriveLetter "
        + drive + " -OfflineScanAndFix\"";
    SHELLEXECUTEINFOA execInfo = {};
    execInfo.cbSize = sizeof(SHELLEXECUTEINFOA);
    execInfo.fMask = SEE_MASK_NOCLOSEPROCESS;
    execInfo.lpVerb = "runas";
    execInfo.lpFile = "powershell.exe";
    execInfo.lpParameters = parameters.c_str();
    execInfo.nShow = SW_HIDE;
    if (!::ShellExecuteExA(&execInfo) || execInfo.hProcess == nullptr) {
        const DWORD error = ::GetLastError();
        result.declined = error == ERROR_CANCELLED;
        result.message = result.declined
            ? "The Windows permission prompt was declined, so nothing was checked."
            : "Windows would not start the check (error " + std::to_string(error) + ").";
        return result;
    }
    ::WaitForSingleObject(execInfo.hProcess, INFINITE);
    DWORD exitCode = 1;
    ::GetExitCodeProcess(execInfo.hProcess, &exitCode);
    ::CloseHandle(execInfo.hProcess);
    result.repaired = exitCode == 0;
    result.checked = result.repaired;
    result.message = result.repaired ? "The filesystem was checked and repaired."
                                     : "The check ran but reported a problem it could not fix.";
    return result;
#else
    result.message = "Seabass cannot check a filesystem on this platform.";
    return result;
#endif
}

}  // namespace seabass::infrastructure::media
