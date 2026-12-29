// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/media/windows_removable_media_locator.hpp"

// windows.h must come before any other Windows header, and defines macros
// (min/max) this project never wants -- NOMINMAX suppresses those. MinGW's
// own C++ standard headers already define both, hence the #ifndef guards
// (a plain #define would just be redundant there, but MSVC doesn't
// predefine either, so the guards keep this correct for both toolchains).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "infrastructure/media/drive_looks.hpp"
#include "infrastructure/media/stick_root_scan.hpp"
#include "infrastructure/media/windows_drive_acceptance.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::media
{

using application::DetectedStick;

namespace
{

std::string driveLetterToPath(char letter)
{
    return std::string(1, letter) + ":\\";
}

// A wide string from the OS (a volume label, which the user named and
// which can hold anything) as UTF-8, the encoding every std::string in
// Seabass carries.
// Returns the physical disk number (0, 1, 2, ...) a mounted drive letter
// lives on, via IOCTL_STORAGE_GET_DEVICE_NUMBER -- the standard, minimal
// WinAPI way to answer "which disk is this volume on" without needing to
// shell out to PowerShell a second time (Get-Partition -DriveLetter would
// answer the same question, but this needs no elevation, no process
// launch, and no text parsing).
std::optional<int> physicalDiskNumberForDriveLetter(char letter)
{
    const std::string path = "\\\\.\\" + std::string(1, letter) + ":";
    HANDLE handle = ::CreateFileW(pathFromUtf8(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    STORAGE_DEVICE_NUMBER deviceNumber = {};
    DWORD bytesReturned = 0;
    BOOL ok = ::DeviceIoControl(handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &deviceNumber,
                                 sizeof(deviceNumber), &bytesReturned, nullptr);
    ::CloseHandle(handle);
    if (!ok) {
        return std::nullopt;
    }
    return static_cast<int>(deviceNumber.DeviceNumber);
}

struct UsbDiskInfo
{
    std::uint64_t sizeBytes = 0;
    std::string friendlyName;
    bool blank = false;  // PartitionStyle == "RAW" -- no partition table at all
    // What the device says of itself (STORAGE_DEVICE_DESCRIPTOR::
    // RemovableMedia): a stick says yes, an external SSD or hard drive no.
    bool removableMedia = false;
    // The device's own serial number, the Windows counterpart of udev's
    // ID_SERIAL_SHORT and the "exact same physical stick" evidence
    // StickIdentity::isSameStick() prefers. Empty when it reports none (some
    // cheap sticks do).
    std::string serial;
};

// A descriptor string at `offset` in an IOCTL_STORAGE_QUERY_PROPERTY
// reply, trimmed; empty when the device reports none. The buffer keeps a
// trailing NUL past what the driver may write, so strnlen cannot run off
// the end.
std::string descriptorString(const std::vector<char> &buffer, DWORD offset, DWORD bytesReturned)
{
    if (offset == 0 || offset >= bytesReturned) {
        return {};
    }
    const char *start = buffer.data() + offset;
    std::string text(start, ::strnlen(start, buffer.size() - offset));
    auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    text.erase(text.begin(), std::find_if(text.begin(), text.end(), notSpace));
    text.erase(std::find_if(text.rbegin(), text.rend(), notSpace).base(), text.end());
    return text;
}

// The USB-attached disk of this number, if there is one with media in it,
// one without a partition table too: it has no drive letter to find it by.
//
// Asked of \\.\PhysicalDriveN directly, with access 0 and so no elevation,
// through IOCTLs defined FILE_ANY_ACCESS. It used to run PowerShell's
// Get-Disk, 1.5 s per call on the shakedown laptop at every hotplug and
// every eject (issue #26).
//
// A disk with no media is left out. A stick ejected through the app
// (WindowsRemovableMediaMounter: IOCTL_STORAGE_EJECT_MEDIA) stays
// attached as a disk with no media until it is pulled, and Get-Disk
// reported it as PartitionStyle RAW, size 0 -- which read as a blank
// drive, offered for formatting.
std::optional<UsbDiskInfo> queryUsbDisk(int number)
{
    const std::string path = "\\\\.\\PhysicalDrive" + std::to_string(number);
    HANDLE handle = ::CreateFileW(pathFromUtf8(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;  // numbers need not be contiguous
    }
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    std::vector<char> buffer(4096, '\0');
    DWORD bytesReturned = 0;
    const BOOL described = ::DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                                             buffer.data(), static_cast<DWORD>(buffer.size() - 1),
                                             &bytesReturned, nullptr);
    const auto *descriptor = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(buffer.data());
    if (!described || bytesReturned < sizeof(STORAGE_DEVICE_DESCRIPTOR) || descriptor->BusType != BusTypeUsb) {
        ::CloseHandle(handle);
        return std::nullopt;
    }
    DWORD ignored = 0;
    const BOOL hasMedia =
        ::DeviceIoControl(handle, IOCTL_STORAGE_CHECK_VERIFY2, nullptr, 0, nullptr, 0, &ignored, nullptr);
    DISK_GEOMETRY_EX geometry = {};
    const BOOL sized = hasMedia
        && ::DeviceIoControl(handle, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, &geometry,
                             sizeof(geometry), &ignored, nullptr);
    PARTITION_INFORMATION_EX partition = {};
    const BOOL styled = hasMedia
        && ::DeviceIoControl(handle, IOCTL_DISK_GET_PARTITION_INFO_EX, nullptr, 0, &partition,
                             sizeof(partition), &ignored, nullptr);
    ::CloseHandle(handle);
    if (!hasMedia || !sized || geometry.DiskSize.QuadPart <= 0) {
        return std::nullopt;
    }
    UsbDiskInfo info;
    info.sizeBytes = static_cast<std::uint64_t>(geometry.DiskSize.QuadPart);
    const std::string vendor = descriptorString(buffer, descriptor->VendorIdOffset, bytesReturned);
    const std::string product = descriptorString(buffer, descriptor->ProductIdOffset, bytesReturned);
    info.friendlyName = vendor.empty() ? product : product.empty() ? vendor : vendor + " " + product;
    info.blank = styled && partition.PartitionStyle == PARTITION_STYLE_RAW;
    info.removableMedia = descriptor->RemovableMedia != FALSE;
    info.serial = descriptorString(buffer, descriptor->SerialNumberOffset, bytesReturned);
    return info;
}

// The bus of the disk a drive letter lives on and whether it can be
// unplugged, for a disk that is not on the USB bus: what
// acceptWindowsDrive() decides an external drive by. Two device
// questions through the volume's handle, opened with no access, and no
// read of the filesystem, so a sleeping hard disk is not woken: an
// internal disk is turned down on this and then never looked into
// (detect() runs on the UI thread). Left as it was when the device does
// not answer, which is "no".
void describeNonUsbDisk(char letter, WindowsLetteredDrive &drive)
{
    const std::string path = "\\\\.\\" + std::string(1, letter) + ":";
    HANDLE handle = ::CreateFileW(pathFromUtf8(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return;
    }
    STORAGE_HOTPLUG_INFO hotplug = {};
    DWORD bytesReturned = 0;
    const BOOL hotplugKnown = ::DeviceIoControl(handle, IOCTL_STORAGE_GET_HOTPLUG_INFO, nullptr, 0, &hotplug,
                                                sizeof(hotplug), &bytesReturned, nullptr);
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageDeviceProperty;
    query.QueryType = PropertyStandardQuery;
    std::vector<char> buffer(4096, '\0');
    const BOOL described = ::DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                                             buffer.data(), static_cast<DWORD>(buffer.size() - 1), &bytesReturned,
                                             nullptr);
    ::CloseHandle(handle);
    if (!hotplugKnown || !described || bytesReturned < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
        return;
    }
    drive.hotpluggable = hotplug.DeviceHotplug || hotplug.MediaRemovable;
    const auto bus = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(buffer.data())->BusType;
    if (bus == BusTypeUsb) {
        // A USB disk queryUsbDisks() left out (a bridge that does not
        // answer its media check): still a USB drive.
        drive.bus = WindowsDiskBus::Usb;
    } else if (bus == BusType1394 || bus == BusTypeSd || bus == BusTypeMmc || bus == BusTypeNvme) {
        drive.bus = WindowsDiskBus::ExternalOnly;
    }
}

// The letter Windows itself runs from, upper case, or 0 when it cannot be
// told. Never listed: whatever is on it, it is not a stick.
char systemDriveLetter()
{
    wchar_t directory[MAX_PATH + 1] = {};
    const UINT length = ::GetWindowsDirectoryW(directory, MAX_PATH + 1);
    if (length == 0 || length > MAX_PATH || directory[1] != L':') {
        return 0;
    }
    return static_cast<char>(std::toupper(static_cast<unsigned char>(directory[0])));
}

std::string physicalDrivePath(int number)
{
    return "\\\\.\\PhysicalDrive" + std::to_string(number);
}

// The volume serial number GetVolumeInformation reports, formatted the
// way Windows itself shows it ("1A2B-3C4D" in `dir`, here without the
// dash): the filesystem-level identity, reassigned by a format, same
// role as ID_FS_UUID on Linux.
std::string volumeSerialString(DWORD serial)
{
    char text[16] = {};
    std::snprintf(text, sizeof(text), "%08X", static_cast<unsigned int>(serial));
    return text;
}

// What the name of a device stands for: asked of Windows, not of the device.
std::wstring deviceBehind(const std::wstring &name)
{
    wchar_t target[1024] = {};
    return ::QueryDosDeviceW(name.c_str(), target, 1024) != 0 ? std::wstring(target) : std::wstring();
}

// The letters a stick can have: not the one Windows runs from, and no
// network or optical drive, which would only be asked in vain.
std::vector<char> lettersToAsk(char systemLetter)
{
    std::vector<char> letters;
    // Bit N set means drive letter 'A' + N exists -- the standard way to
    // enumerate assigned drive letters without touching SetupAPI's much
    // heavier device-enumeration API, which isn't needed here since
    // Windows already hands every removable volume a drive letter.
    const DWORD driveMask = ::GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        const char letter = static_cast<char>('A' + i);
        if (!(driveMask & (1u << i)) || letter == systemLetter) {
            continue;
        }
        const std::wstring behind = deviceBehind(std::wstring(1, static_cast<wchar_t>(letter)) + L":");
        if (behind.starts_with(L"\\Device\\CdRom") || behind.starts_with(L"\\Device\\Mup")
            || behind.find(L"Redirector") != std::wstring::npos) {
            continue;
        }
        letters.push_back(letter);
    }
    return letters;
}

// The stick with this letter, or none when it is not one. `usbDisk` is its
// disk when that is on the USB bus. Only with `lookInside` is it asked what is
// on it.
std::optional<DetectedStick> letteredDrive(char letter, const std::optional<int> &diskNumber,
                                           const std::optional<UsbDiskInfo> &usbDisk, char systemLetter,
                                           const std::optional<int> &systemDisk, bool lookInside)
{
    const std::string rootPath = driveLetterToPath(letter);
    const std::filesystem::path rootDirectory = pathFromUtf8(rootPath);
    const UINT driveType = ::GetDriveTypeW(rootDirectory.c_str());
    if (driveType != DRIVE_REMOVABLE && driveType != DRIVE_FIXED) {
        return std::nullopt;
    }
    // A drive Windows calls fixed: many external USB SSDs and hard
    // drives say that of themselves (Kingston's XS series among them),
    // and were listed only as a disk "not mounted" that could not be
    // mounted, while Windows had long given it a letter. Taken when
    // it is on the USB bus, as on Linux and macOS, or, on any other
    // bus, when it can be unplugged and holds a DJ library: that is a
    // drive someone brought to play from. Never the drive Windows runs
    // from, and never an internal disk. Marked reportedFixed either
    // way, so whatever would erase it asks first. The rule itself is
    // acceptWindowsDrive(); here its facts are gathered.
    const bool fixed = driveType == DRIVE_FIXED;
    WindowsLetteredDrive facts;
    facts.kind = fixed ? WindowsDriveKind::Fixed : WindowsDriveKind::Removable;
    facts.onSystemDisk = letter == systemLetter || (diskNumber && systemDisk && *diskNumber == *systemDisk);
    if (usbDisk) {
        facts.bus = WindowsDiskBus::Usb;
    } else if (fixed && !facts.onSystemDisk) {
        describeNonUsbDisk(letter, facts);
    }
    const WindowsDriveAcceptance acceptance = acceptWindowsDrive(facts);
    if (acceptance == WindowsDriveAcceptance::No) {
        return std::nullopt;
    }

    // The wide call: a volume label is the user's own text, and the
    // narrow one would hand it back through the ANSI code page.
    wchar_t volumeName[MAX_PATH + 1] = {};
    DWORD volumeSerial = 0;
    const BOOL readable = ::GetVolumeInformationW(rootDirectory.c_str(), volumeName, MAX_PATH + 1,
                                                  &volumeSerial, nullptr, nullptr, nullptr, 0);
    // A letter with no media behind it is not a stick. Windows keeps
    // the letter of a stick ejected through the app until it is
    // pulled, and it was listed as mounted, under its bare letter,
    // with no library and the tools still offered (issue #26). What
    // the eject promised -- it is safe to pull -- is that it is gone.
    if (!readable) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_NOT_READY || error == ERROR_NO_MEDIA_IN_DRIVE) {
            return std::nullopt;
        }
    }

    DetectedStick stick;
    stick.devicePath = rootPath;
    stick.mountPoint = rootPath;
    stick.mounted = true;

    // TODO(windows): stick.isSdCard is always false here -- unlike
    // Linux's udev ID_DRIVE_FLASH_SD property (see
    // LinuxRemovableMediaLocator::detect()'s own comment), there's no
    // single GetDriveTypeA()-level signal for "this is an SD card
    // reader, not a USB flash drive." Real detection would need
    // SetupAPI (walk the volume's PnP device instance up to its bus,
    // check for a card-reader/MMC-SD device class) or
    // IOCTL_STORAGE_QUERY_PROPERTY's STORAGE_ADAPTER_DESCRIPTOR::
    // BusType == BusTypeSd/BusTypeMmc -- not attempted here since it
    // can't be tested without a real Windows machine. Note the
    // *other* half of this same backlog item (hiding an empty
    // multislot card-reader slot) needs no Windows-side fix at all:
    // GetLogicalDrives() only ever reports a bit for a drive letter
    // Windows has actually assigned, and it never assigns one to an
    // empty slot in the first place, so there's nothing to filter.

    if (readable) {
        stick.label = volumeName[0] != L'\0' ? seabass::pathToUtf8(std::filesystem::path(volumeName)) : rootPath;
        if (volumeSerial != 0) {
            stick.identity.filesystemUuid = volumeSerialString(volumeSerial);
        }
    } else {
        stick.label = rootPath;
    }

    stick.reportedFixed = windowsDriveReportedFixed(facts);
    if (diskNumber && usbDisk) {
        stick.wholeDiskPath = physicalDrivePath(*diskNumber);
        stick.capacityBytes = usbDisk->sizeBytes;
        stick.hasNoFilesystem = false;  // it has a mounted volume, so it's clearly not blank
        stick.identity.hardwareSerial = usbDisk->serial;
    }
    stick.identity.label = stick.label;
    stick.identity.capacityBytes = stick.capacityBytes;

    if (!lookInside) {
        return stick;
    }
    scanMountedRoot(rootPath, stick);
    // Off the USB bus, the library is the only reason to list it.
    if (acceptance == WindowsDriveAcceptance::OnlyWithLibrary && !stick.rekordboxPath && !stick.enginePath
        && !stick.libraryAccessDenied) {
        return std::nullopt;
    }
    return stick;
}

// Any USB disk not already represented by a mounted drive letter
// -- most commonly a genuinely blank drive (PartitionStyle == "RAW"
// has no filesystem to assign a letter to at all), but also covers a
// drive whose one partition simply isn't mounted for some other
// reason. This is what makes a blank stick visible to the Format USB
// Stick feature at all -- GetDriveTypeA() alone never can, since it
// only ever answers for a path that already has a drive letter.
DetectedStick bareDisk(int number, const UsbDiskInfo &info)
{
    DetectedStick stick;
    stick.wholeDiskPath = physicalDrivePath(number);
    stick.capacityBytes = info.sizeBytes;
    stick.hasNoFilesystem = info.blank;
    // No letter to ask Windows about, so the device's own word: an
    // external hard drive holding only another system's partitions
    // lands here, and is the likeliest disk with other data on it.
    stick.reportedFixed = !info.removableMedia;
    stick.label = info.friendlyName.empty() ? stick.wholeDiskPath : info.friendlyName;
    stick.mounted = false;
    stick.identity.hardwareSerial = info.serial;
    stick.identity.label = stick.label;
    stick.identity.capacityBytes = stick.capacityBytes;
    return stick;
}

// The one drive a task has picked, by its letter or by its disk.
struct OnlyDrive
{
    std::optional<char> letter;
    std::optional<int> disk;
};

// That drive, and not what is on it. Of the others Windows is asked no more
// than which disk a letter is on, through a handle opened with no access,
// which does not reach the drive.
std::vector<DetectedStick> listOnly(const OnlyDrive &only)
{
    const char systemLetter = systemDriveLetter();
    const std::optional<int> systemDisk =
        systemLetter != 0 ? physicalDiskNumberForDriveLetter(systemLetter) : std::nullopt;
    const std::optional<int> disk = only.letter ? physicalDiskNumberForDriveLetter(*only.letter) : only.disk;
    const std::optional<UsbDiskInfo> usbDisk = disk && disk != systemDisk ? queryUsbDisk(*disk) : std::nullopt;
    std::vector<DetectedStick> sticks;
    bool claimed = false;
    for (const char letter : lettersToAsk(systemLetter)) {
        if (only.letter ? *only.letter != letter : physicalDiskNumberForDriveLetter(letter) != only.disk) {
            continue;
        }
        if (auto stick = letteredDrive(letter, disk, usbDisk, systemLetter, systemDisk, false)) {
            claimed = true;
            sticks.push_back(std::move(*stick));
        }
    }
    if (disk && usbDisk && !claimed) {
        sticks.push_back(bareDisk(*disk, *usbDisk));
    }
    return sticks;
}

// A drive that has never answered: all that is known is where it is.
DetectedStick unansweredDrive(const std::string &rootPath, const std::optional<int> &diskNumber,
                              const std::optional<UsbDiskInfo> &info)
{
    DetectedStick stick;
    if (diskNumber) {
        stick.wholeDiskPath = physicalDrivePath(*diskNumber);
    }
    if (info) {
        stick.label = info->friendlyName;
        stick.capacityBytes = info->sizeBytes;
        stick.identity.hardwareSerial = info->serial;
    }
    if (stick.label.empty()) {
        stick.label = rootPath.empty() ? stick.wholeDiskPath : rootPath;
    }
    stick.devicePath = rootPath;
    stick.mountPoint = rootPath;
    stick.mounted = !rootPath.empty();
    stick.reportedFixed = true;
    stick.identity.label = stick.label;
    stick.identity.capacityBytes = stick.capacityBytes;
    stick.silent = true;
    stick.unanswered = true;
    return stick;
}

// Every drive, and what is on it. Three rounds, in each of which every drive
// is asked on a thread of its own: which disk a letter is on, what each disk
// is, what is behind each letter. One that is silent in one round is not asked
// in the next.
std::vector<DetectedStick> listAll()
{
    using NumberLooks = DriveLooks<std::optional<int>>;
    using DiskLooks = DriveLooks<std::optional<UsbDiskInfo>>;
    using LetterLooks = DriveLooks<std::optional<DetectedStick>>;
    // Never destroyed: a look left behind may end after main().
    static NumberLooks *numberLooks = new NumberLooks();
    static DiskLooks *diskLooks = new DiskLooks();
    static LetterLooks *letterLooks = new LetterLooks();

    // The disk Windows runs from is never listed, under any of its
    // letters or as a bare disk: on a machine booted from a USB drive it
    // is a USB disk like any other, and would be offered for formatting.
    const char systemLetter = systemDriveLetter();
    const std::optional<int> systemDisk =
        systemLetter != 0 ? physicalDiskNumberForDriveLetter(systemLetter) : std::nullopt;

    const std::vector<char> letters = lettersToAsk(systemLetter);
    std::vector<NumberLooks::Question> whichDisk;
    for (const char letter : letters) {
        whichDisk.push_back({std::string(1, letter), [letter] { return physicalDiskNumberForDriveLetter(letter); }});
    }
    const std::vector<NumberLooks::Reply> numbers = numberLooks->ask(std::move(whichDisk));

    std::vector<int> diskNumbers;
    std::vector<DiskLooks::Question> whatDisk;
    for (int number = 0; number < 64; ++number) {
        // Numbers need not be contiguous.
        if (number == systemDisk
            || (deviceBehind(L"PhysicalDrive" + std::to_wstring(number)).empty()
                && ::GetLastError() == ERROR_FILE_NOT_FOUND)) {
            continue;
        }
        diskNumbers.push_back(number);
        whatDisk.push_back({std::to_string(number), [number] { return queryUsbDisk(number); }});
    }
    const std::vector<DiskLooks::Reply> disks = diskLooks->ask(std::move(whatDisk));
    std::map<int, const DiskLooks::Reply *> diskOf;
    for (std::size_t i = 0; i < diskNumbers.size(); ++i) {
        diskOf[diskNumbers[i]] = &disks[i];
    }

    struct Letter
    {
        std::optional<int> disk;
        std::optional<UsbDiskInfo> usbDisk;
        bool diskKnown = false;
    };
    std::vector<Letter> known(letters.size());
    std::vector<LetterLooks::Question> whatStick;
    for (std::size_t i = 0; i < letters.size(); ++i) {
        const char letter = letters[i];
        Letter &facts = known[i];
        facts.disk = numbers[i].answer.value_or(std::nullopt);
        bool silent = numbers[i].silent;
        facts.diskKnown = numbers[i].answer.has_value();
        if (const auto disk = facts.disk ? diskOf.find(*facts.disk) : diskOf.end(); disk != diskOf.end()) {
            facts.usbDisk = disk->second->answer.value_or(std::nullopt);
            facts.diskKnown = facts.diskKnown && disk->second->answer.has_value();
            silent = silent || disk->second->silent;
        }
        whatStick.push_back({std::string(1, letter) + '\n' + (facts.disk ? std::to_string(*facts.disk) : std::string())
                                 + '\n' + (facts.usbDisk ? facts.usbDisk->serial : std::string()),
                             [letter, disk = facts.disk, usbDisk = facts.usbDisk, systemLetter, systemDisk] {
                                 return letteredDrive(letter, disk, usbDisk, systemLetter, systemDisk, true);
                             },
                             silent});
    }
    const std::vector<LetterLooks::Reply> replies = letterLooks->ask(std::move(whatStick));

    std::vector<DetectedStick> sticks;
    std::set<int> claimedDiskNumbers;
    bool lettersDiskUnknown = false;
    for (std::size_t i = 0; i < letters.size(); ++i) {
        const LetterLooks::Reply &reply = replies[i];
        const Letter &facts = known[i];
        std::optional<DetectedStick> stick = reply.answer.value_or(std::nullopt);
        if (stick) {
            stick->silent = reply.silent;
        } else if (!reply.answer) {
            // Never looked into. An internal disk that takes its time to
            // wake is no stick, and nor is a letter that stands for no disk.
            const bool disk = deviceBehind(std::wstring(1, static_cast<wchar_t>(letters[i])) + L":")
                                  .starts_with(L"\\Device\\Harddisk");
            if (!disk || (facts.disk && facts.disk == systemDisk) || (facts.diskKnown && !facts.usbDisk)) {
                continue;
            }
            stick = unansweredDrive(driveLetterToPath(letters[i]), facts.disk, facts.usbDisk);
            lettersDiskUnknown = lettersDiskUnknown || !facts.disk;
        } else {
            continue;
        }
        if (facts.disk && !stick->wholeDiskPath.empty()) {
            claimedDiskNumbers.insert(*facts.disk);
        }
        sticks.push_back(std::move(*stick));
    }
    for (const auto &[number, reply] : diskOf) {
        if (claimedDiskNumbers.count(number) > 0) {
            continue;
        }
        const std::optional<UsbDiskInfo> info = reply->answer.value_or(std::nullopt);
        if (info) {
            DetectedStick stick = bareDisk(number, *info);
            // It may be the disk of the letter that is silent, and then it is
            // not without a volume as it looks here.
            stick.silent = reply->silent || (lettersDiskUnknown && !info->blank);
            sticks.push_back(std::move(stick));
        } else if (!reply->answer) {
            sticks.push_back(unansweredDrive({}, number, std::nullopt));
        }
    }
    return sticks;
}

// The letter whose root this is: nothing else is ever listed.
std::optional<char> letterOfRoot(const std::string &path)
{
    const std::string root = pathToUtf8(pathFromUtf8(path).make_preferred());
    if (root.size() < 2 || root.size() > 3 || root[1] != ':' || (root.size() == 3 && root[2] != '\\')
        || !std::isalpha(static_cast<unsigned char>(root[0]))) {
        return std::nullopt;
    }
    return static_cast<char>(std::toupper(static_cast<unsigned char>(root[0])));
}

}  // namespace

std::vector<DetectedStick> WindowsRemovableMediaLocator::detect()
{
    return listAll();
}

application::StickIdentity WindowsRemovableMediaLocator::identityAt(const std::string &mountPoint)
{
    const std::optional<char> letter = letterOfRoot(mountPoint);
    return letter ? identityIn(listOnly(OnlyDrive{*letter, std::nullopt}), driveLetterToPath(*letter))
                  : application::StickIdentity{};
}

std::optional<DetectedStick> WindowsRemovableMediaLocator::onDevice(const std::string &devicePath)
{
    // A letter's device path is its root.
    const std::optional<char> letter = letterOfRoot(devicePath);
    return letter ? ofDevice(listOnly(OnlyDrive{*letter, std::nullopt}), driveLetterToPath(*letter)) : std::nullopt;
}

std::vector<DetectedStick> WindowsRemovableMediaLocator::onDisk(const std::string &wholeDiskPath)
{
    for (int number = 0; number < 64; ++number) {
        if (physicalDrivePath(number) == wholeDiskPath) {
            return ofDisk(listOnly(OnlyDrive{std::nullopt, number}), wholeDiskPath);
        }
    }
    return {};
}

}  // namespace seabass::infrastructure::media
