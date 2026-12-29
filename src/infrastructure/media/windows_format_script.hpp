// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>

#include "application/ports/usb_formatter.hpp"
#include "domain/usb_filesystem.hpp"

namespace seabass::infrastructure::media
{

// The PowerShell script WindowsUsbFormatter runs elevated, and what its
// answer means. Apart from the formatter so that both can be tested on any
// platform (windows_format_script_test).
//
// The script knows the disk by its number only, and Windows hands a freed
// number to the next disk plugged in. The permission prompt can stay open
// for as long as it likes, so what was checked before it says nothing about
// the disk behind the number after it (#630): the script itself compares
// the disk with the chosen one, right before Clear-Disk.

// The script's exit codes. The first two are given before anything was
// changed on any disk.
constexpr unsigned long WindowsFormatOtherDisk = 10;   // not the chosen disk
constexpr unsigned long WindowsFormatUnreadable = 11;  // gone, or it does not say who it is

// Text for inside a single-quoted PowerShell literal, where a doubled quote
// stands for one. PowerShell takes the typographic single quotes (U+2018 to
// U+201B, in UTF-8 E2 80 98 to 9B) for a quote as well.
inline std::string escapePowerShellSingleQuoted(const std::string &s)
{
    std::string escaped;
    escaped.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\'') {
            escaped += "''";
        } else if (s.compare(i, 2, "\xE2\x80") == 0 && i + 2 < s.size()
                   && static_cast<unsigned char>(s[i + 2]) >= 0x98 && static_cast<unsigned char>(s[i + 2]) <= 0x9B) {
            const std::string quote = s.substr(i, 3);
            escaped += quote + quote;
            i += 2;
        } else {
            escaped.push_back(s[i]);
        }
    }
    return escaped;
}

// A serial number as both sides compare it: its visible ASCII characters.
// Devices pad it with spaces, and the bytes some cheap sticks report beyond
// ASCII are read differently here and by PowerShell. The script does the
// same to what it reads.
inline std::string comparableSerial(const std::string &serial)
{
    std::string out;
    for (const char c : serial) {
        if (c >= 0x21 && c <= 0x7E) {
            out.push_back(c);
        }
    }
    return out;
}

inline std::string windowsFormatScript(int diskNumber, const application::DiskToFormat &disk,
                                       domain::UsbFilesystem fs, const std::string &volumeLabel,
                                       const std::string &resultPath)
{
    const std::string number = std::to_string(diskNumber);
    const std::string serial = escapePowerShellSingleQuoted(comparableSerial(disk.hardwareSerial));
    const std::string volumeSerial = escapePowerShellSingleQuoted(comparableSerial(disk.filesystemUuid));
    const std::string answer = "Set-Content -LiteralPath '" + escapePowerShellSingleQuoted(resultPath) + "' -Value ";

    std::string s;
    // Said again at each of the disk commands: they live in a module, which
    // does not see this one unless the script runs in the global scope.
    s += "$ErrorActionPreference = 'Stop'\n";
    s += "$begun = $false\n";
    // Empty when disk N is the chosen one; otherwise why not.
    s += "function Test-ChosenDisk([bool]$beforeTheWipe) {\n";
    s += "    try { $disk = Get-Disk -Number " + number + " -ErrorAction Stop } catch { return 'UNREADABLE' }\n";
    s += "    if (@($disk).Count -ne 1 -or -not $disk.Size) { return 'UNREADABLE' }\n";
    s += "    if (\"$($disk.BusType)\" -ne 'USB') { return 'DIFFERENT' }\n";
    s += "    if ([uint64]$disk.Size -ne [uint64]'" + std::to_string(disk.capacityBytes) + "') { return 'DIFFERENT' }\n";
    s += "    $serial = \"$($disk.SerialNumber)\" -replace '[^\\x21-\\x7E]', ''\n";
    if (!serial.empty()) {
        s += "    if ($serial -eq '') { return 'UNREADABLE' }\n";
        s += "    if ($serial -cne '" + serial + "') { return 'DIFFERENT' }\n";
    } else {
        s += "    if ($serial -ne '') { return 'DIFFERENT' }\n";
    }
    // What the wipe takes away can only be compared before it.
    s += "    if (-not $beforeTheWipe) { return '' }\n";
    if (disk.hasNoPartitions) {
        // Chosen as blank: a disk with anything on it is not it.
        s += "    if (\"$($disk.PartitionStyle)\" -ne 'RAW') { return 'DIFFERENT' }\n";
    }
    if (!disk.hasNoPartitions) {
        // The serial number Windows gives a volume when it is formatted:
        // tells apart drives that report no serial number of their own, or
        // all the same one. Asked also when the chosen disk had none: then
        // one that has one is not it. A disk without any partition, as a
        // format that failed leaves it, is an error of its own to
        // Get-Partition, and no reason to refuse.
        // With no number at all to go by, a partition without a letter may be
        // a stick plugged in just now, its volume not there yet: asked again
        // for a moment. Not refused, as some partitions never get a letter.
        const std::string looks = serial.empty() && volumeSerial.empty() ? "5" : "1";
        s += "    for ($look = 1; $look -le " + looks + "; $look++) {\n";
        s += "        $volumes = @(); $unread = $false; $noLetter = $false\n";
        s += "        try {\n";
        s += "            $partitions = @(Get-Partition -DiskNumber " + number + " -ErrorAction Stop)\n";
        s += "            $noLetter = @($partitions | Where-Object { [int]$_.DriveLetter -eq 0 }).Count -gt 0\n";
        s += "            $volumes = @($partitions | Where-Object { [int]$_.DriveLetter -ne 0 } | "
             "ForEach-Object { (Get-CimInstance -ClassName Win32_LogicalDisk -Filter (\"DeviceID='\" + "
             "$_.DriveLetter + \":'\") -ErrorAction Stop).VolumeSerialNumber } | Where-Object { $_ } | "
             "ForEach-Object { \"$_\".TrimStart('0') })\n";
        s += "        } catch { $unread = \"$($_.CategoryInfo.Category)\" -ne 'ObjectNotFound' }\n";
        s += "        if ($volumes.Count -gt 0 -or $unread -or -not $noLetter) { break }\n";
        s += "        if ($look -lt " + looks + ") { Start-Sleep -Milliseconds 500 }\n";
        s += "    }\n";
        if (!volumeSerial.empty()) {
            s += "    if ($volumes.Count -gt 0 -and $volumes -notcontains '" + volumeSerial
                + "'.TrimStart('0')) { return 'DIFFERENT' }\n";
            if (serial.empty()) {
                s += "    if ($volumes.Count -eq 0) { return 'UNREADABLE' }\n";
            }
        } else {
            s += "    if ($volumes.Count -gt 0) { return 'DIFFERENT' }\n";
            if (serial.empty()) {
                s += "    if ($unread) { return 'UNREADABLE' }\n";
            }
        }
    }
    s += "    return ''\n";
    s += "}\n";
    // Windows reads the disk anew after the wipe, and may not have it for a
    // moment: asked again for that, never for another disk.
    s += "function Confirm-ChosenDisk {\n";
    s += "    for ($look = 1; $look -le 5; $look++) {\n";
    s += "        $why = Test-ChosenDisk $false\n";
    s += "        if ($why -ne 'UNREADABLE') { break }\n";
    s += "        if ($look -lt 5) { Start-Sleep -Milliseconds 500 }\n";
    s += "    }\n";
    s += "    if ($why -ne '') { throw 'CHANGED' }\n";
    s += "}\n";
    s += "try {\n";
    s += "    $why = Test-ChosenDisk $true\n";
    // Partitions and volumes can take a while to answer: the disk itself
    // once more, straight before the wipe.
    s += "    if ($why -eq '') { $why = Test-ChosenDisk $false }\n";
    s += "    if ($why -eq 'DIFFERENT') { try { " + answer + "$why } catch { }; exit " + std::to_string(WindowsFormatOtherDisk) + " }\n";
    s += "    if ($why -ne '') { try { " + answer + "$why } catch { }; exit " + std::to_string(WindowsFormatUnreadable) + " }\n";
    s += "    $begun = $true\n";
    s += "    Clear-Disk -Number " + number + " -RemoveData -RemoveOEM -Confirm:$false -ErrorAction Stop\n";
    // Set-Disk, not Initialize-Disk: Clear-Disk removes the
    // partitions but leaves the disk INITIALIZED (still GPT if it
    // was GPT before), so Initialize-Disk always fails afterwards
    // with "the disk has already been initialized" -- discovered by
    // running this against real hardware, after Clear-Disk had
    // already destroyed the previous layout. Set-Disk changes the
    // partition style of an already-initialized disk directly and is
    // what actually enforces this feature's "always MBR" promise.
    s += "    Confirm-ChosenDisk\n";
    s += "    Set-Disk -Number " + number + " -PartitionStyle MBR -ErrorAction Stop\n";
    // -AssignDriveLetter matters as much as the format itself here.
    // Without it Windows creates the partition but assigns no drive
    // letter, so a *successful* format hands the user a stick they
    // cannot open: it doesn't appear in Explorer, and this app's own
    // WindowsRemovableMediaLocator can't see it either -- detect()
    // reports devicePath empty, mounted false, and falls back to the
    // hardware model ("ASolid USB") instead of the volume label that
    // was just written. Confirmed on real hardware for both
    // filesystems; the drive letter had to be assigned by hand
    // afterwards to make the stick usable again.
    //
    // Unlike Linux, there's no separate mount step afterwards that
    // could recover this (see WindowsRemovableMediaMounter::mount(),
    // which only confirms a letter Windows already assigned) -- so if
    // it isn't requested here, nothing else will do it.
    s += "    Confirm-ChosenDisk\n";
    s += "    $partition = New-Partition -DiskNumber " + number + " -UseMaximumSize -AssignDriveLetter -ErrorAction Stop\n";
    // By the partition just made, not by number or letter: it stays on the
    // disk it was made on.
    s += "    Format-Volume -Partition $partition -FileSystem ";
    s += fs == domain::UsbFilesystem::Fat32 ? "FAT32" : "exFAT";
    s += " -NewFileSystemLabel '" + escapePowerShellSingleQuoted(volumeLabel) + "' -Confirm:$false -ErrorAction Stop | Out-Null\n";
    s += "    " + answer + "'OK'\n";
    s += "} catch {\n";
    s += "    if (-not $begun) { try { " + answer + "'UNREADABLE' } catch { }; exit "
        + std::to_string(WindowsFormatUnreadable) + " }\n";
    s += "    " + answer + "('ERROR: ' + $_.Exception.Message)\n";
    s += "    exit 1\n";
    s += "}\n";
    return s;
}

struct WindowsFormatOutcome
{
    bool ok = false;
    // Only where the script said it stopped before Clear-Disk.
    bool untouched = false;
    std::string errorMessage;
};

// What the script's result line and exit code say. The line decides; the
// exit code stands in for one that could not be written.
inline WindowsFormatOutcome windowsFormatOutcome(std::string line, unsigned long exitCode)
{
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    WindowsFormatOutcome outcome;
    if (line == "OK") {
        outcome.ok = true;
        return outcome;
    }
    if (line == "DIFFERENT" || (line.empty() && exitCode == WindowsFormatOtherDisk)) {
        outcome.untouched = true;
        outcome.errorMessage = "Nothing was formatted: the drive at that connection is not the one you chose. It may "
                               "have been swapped while Windows asked for permission. Plug in the USB Stick you want "
                               "to format, pick it in the list again and format it again.";
        return outcome;
    }
    if (line == "UNREADABLE" || (line.empty() && exitCode == WindowsFormatUnreadable)) {
        outcome.untouched = true;
        outcome.errorMessage = "Nothing was formatted: Windows could not tell whether that drive is still the one you "
                               "chose. It may have been unplugged while Windows asked for permission. Plug in the USB "
                               "Stick you want to format, pick it in the list again and format it again.";
        return outcome;
    }
    if (line == "ERROR: CHANGED") {
        outcome.errorMessage = "The drive was unplugged or swapped while it was being formatted, so it is left half "
                               "formatted and may not work until it is formatted again. Plug it in, pick it in the "
                               "list again and format it again.";
        return outcome;
    }
    // Begun, as far as anyone knows: say what that leaves behind.
    if (line.empty()) {
        line = "Windows did not say why";
    } else if (line.rfind("ERROR: ", 0) == 0) {
        line.erase(0, 7);
    }
    while (!line.empty() && (line.back() == '.' || line.back() == ' ')) {
        line.pop_back();
    }
    outcome.errorMessage = "The format did not finish (" + line + "), so the drive is left half formatted and may not "
                           "work until it is formatted again. Pick it in the list again and format it again.";
    return outcome;
}

}  // namespace seabass::infrastructure::media
