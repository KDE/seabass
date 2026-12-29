// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #630: Windows can give the number of a pulled stick to the next disk
// plugged in while its permission prompt is open. The elevated script has to
// compare the disk with the chosen one itself, before Clear-Disk.
//
// The text is looked at on every platform. Its decisions are run where there
// is a PowerShell, with every command that touches a disk replaced by a
// function of the same name (PowerShell takes a function before a cmdlet),
// and with a disk number no computer has. Nothing is ever formatted here.

#undef NDEBUG
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "infrastructure/media/windows_format_script.hpp"
#include "infrastructure/paths/utf8_path.hpp"

using namespace seabass::infrastructure::media;
using seabass::application::DiskToFormat;
using seabass::domain::UsbFilesystem;

namespace
{

constexpr int NoSuchDisk = 98765;

DiskToFormat stick()
{
    DiskToFormat disk;
    disk.wholeDiskPath = "\\\\.\\PhysicalDrive98765";
    disk.hardwareSerial = "  AB'12 ";
    disk.filesystemUuid = "0A2B3C4D";
    disk.capacityBytes = 31'000'000'000ULL;
    return disk;
}

std::string script(const DiskToFormat &disk, const std::string &label = "MY SET",
                   const std::string &resultPath = "C:\\Temp\\r.txt")
{
    return windowsFormatScript(NoSuchDisk, disk, UsbFilesystem::Fat32, label, resultPath);
}

bool has(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

#ifdef _WIN32
// The disk the script finds behind the number.
struct Found
{
    std::string busType = "USB";
    std::string size = "31000000000";
    std::string serial = "AB''12  ";  // as inside a PowerShell literal
    std::string partitionStyle = "MBR";
    std::string volumeSerial = "0A2B3C4D";  // "" for a volume that has none
    std::string secondVolumeSerial;          // of a second partition, where there is one
    bool partitions = true;                  // false: Get-Partition fails as it does for none
    bool partitionsUnread = false;           // Get-Partition fails for another reason
    int letterAfter = 0;                     // so many looks at the partitions find the first without its letter
    bool there = true;
    bool swappedByTheWipe = false;     // another serial once Clear-Disk ran
    bool swappedByTheVolumes = false;  // another serial once the volumes were asked
    int awayAfterTheWipe = 0;          // so many looks after Clear-Disk find no disk
};

struct Ran
{
    std::string result;
    std::string calls;  // the changing commands that ran, in order
    int exitCode = -1;
};

Ran run(const std::filesystem::path &dir, const DiskToFormat &disk, const Found &found)
{
    const std::string base = seabass::pathToUtf8(dir);
    const std::string calls = base + "\\calls.txt";
    std::filesystem::remove(dir / "calls.txt");
    std::filesystem::remove(dir / "result.txt");
    std::string mocks;
    mocks += "$script:wiped = $false\n$script:volumesAsked = $false\n";
    mocks += "$script:away = " + std::to_string(found.awayAfterTheWipe) + "\n";
    mocks += "function Start-Sleep { param($Milliseconds) }\n$script:looks = 0\n";
    // The real ones are in a module, where an error only ends the command
    // when it is told so: one that is not told shows up among the calls.
    const auto told = [&calls](const std::string &name) {
        return "    if (\"$ErrorAction\" -ne 'Stop') { Add-Content -Path '" + calls + "' -Value 'not told to stop: " + name
            + "' }\n";
    };
    mocks += "function Get-Disk { param($Number, $ErrorAction)\n" + told("Get-Disk");
    mocks += found.there ? "" : "    throw 'no such disk'\n";
    mocks += "    if ($script:wiped -and $script:away -gt 0) { $script:away--; throw 'not ready' }\n";
    mocks += "    $s = '" + found.serial + "'\n";
    mocks += found.swappedByTheVolumes ? "    if ($script:volumesAsked) { $s = 'OTHER' }\n" : "";
    mocks += found.swappedByTheWipe ? "    if ($script:wiped) { $s = 'OTHER' }\n" : "";
    mocks += "    [pscustomobject]@{ BusType = '" + found.busType + "'; Size = [uint64]'" + found.size
        + "'; SerialNumber = $s; PartitionStyle = '" + found.partitionStyle + "' } }\n";
    mocks += "function Get-Partition { param($DiskNumber, $ErrorAction)\n" + told("Get-Partition");
    mocks += "    $script:volumesAsked = $true\n";
    // As the cmdlet says it of a disk without partitions.
    mocks += found.partitions ? "" : "    Write-Error -Message 'none' -Category ObjectNotFound -ErrorAction Stop\n";
    mocks += found.partitionsUnread ? "    throw 'not answered'\n" : "";
    mocks += "    $script:looks++\n";
    mocks += "    [pscustomobject]@{ DriveLetter = $(if ($script:looks -gt " + std::to_string(found.letterAfter)
        + ") { [char]'X' } else { [char]0 }) }\n";
    mocks += found.secondVolumeSerial.empty() ? "" : "    [pscustomobject]@{ DriveLetter = [char]'Y' }\n";
    // One without a letter, as an EFI partition is.
    mocks += "    [pscustomobject]@{ DriveLetter = [char]0 } }\n";
    mocks += "function Get-CimInstance { param($ClassName, $Filter, $ErrorAction)\n" + told("Get-CimInstance");
    mocks += "    if ($Filter -eq \"DeviceID='X:'\") { return [pscustomobject]@{ VolumeSerialNumber = '" + found.volumeSerial
        + "' } }\n";
    mocks += "    if ($Filter -eq \"DeviceID='Y:'\") { return [pscustomobject]@{ VolumeSerialNumber = '"
        + found.secondVolumeSerial + "' } }\n";
    mocks += "    throw 'wrong filter' }\n";
    mocks += "function Clear-Disk { param($Number, [switch]$RemoveData, [switch]$RemoveOEM, $Confirm, $ErrorAction)\n" + told("Clear-Disk");
    mocks += "    $script:wiped = $true; Add-Content -Path '" + calls + "' -Value 'clear' }\n";
    mocks += "function Set-Disk { param($Number, $PartitionStyle, $ErrorAction)\n" + told("Set-Disk");
    mocks += "    Add-Content -Path '" + calls + "' -Value 'style' }\n";
    mocks += "function New-Partition { param($DiskNumber, [switch]$UseMaximumSize, [switch]$AssignDriveLetter, $ErrorAction)\n" + told("New-Partition");
    mocks += "    Add-Content -Path '" + calls + "' -Value 'partition'; 'the partition' }\n";
    mocks += "function Format-Volume { param($Partition, $FileSystem, $NewFileSystemLabel, $Confirm, $ErrorAction)\n" + told("Format-Volume");
    mocks += "    Add-Content -Path '" + calls + "' -Value ('format ' + $Partition) }\n";
    {
        std::ofstream out(dir / "script.ps1", std::ios::binary);
        out << "\xEF\xBB\xBF" << mocks << script(disk, "MY SET", base + "\\result.txt");
    }
    Ran ran;
    ran.exitCode = std::system(
        ("powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + base + "\\script.ps1\"").c_str());
    std::ifstream result(dir / "result.txt");
    std::getline(result, ran.result);
    std::ifstream callsFile(calls);
    for (std::string line; std::getline(callsFile, line);) {
        ran.calls += line + ";";
    }
    std::cout << "    -> \"" << ran.result << "\", exit " << ran.exitCode << ", ran " << ran.calls << "\n";
    return ran;
}
#endif

}  // namespace

int main()
{
    // The comparison stands before the wipe, and again before each step that
    // goes by number after it.
    {
        const std::string text = script(stick());
        const auto check = text.find("Test-ChosenDisk $true");
        const auto wipe = text.find("Clear-Disk -Number 98765");
        const auto again = text.find("Test-ChosenDisk $false", check);
        assert(again < wipe && "the disk itself is asked last before the wipe");
        const auto style = text.find("Set-Disk -Number 98765");
        const auto partition = text.find("New-Partition -DiskNumber 98765");
        assert(check != std::string::npos && wipe != std::string::npos && check < wipe);
        const auto second = text.find("Confirm-ChosenDisk", wipe);
        assert(second < style);
        const auto third = text.find("Confirm-ChosenDisk", style);
        assert(third < partition);
        assert(has(text, "exit 10"));
        assert(has(text, "exit 11"));
        assert(has(text, "-ne 'USB'"));
        assert(has(text, "[uint64]'31000000000'"));
        assert(has(text, "Format-Volume -Partition $partition"));
        assert(has(text, "Get-Disk -Number 98765 -ErrorAction Stop"));
        assert(has(text, "Get-Partition -DiskNumber 98765 -ErrorAction Stop"));
        assert(has(text, "-RemoveOEM -Confirm:$false -ErrorAction Stop"));
        std::cout << "case 1 (the script compares before it wipes) OK\n";
    }

    // Quoting: padding goes, a quote is doubled, and so are the typographic
    // ones PowerShell takes for a quote.
    {
        const std::string text = script(stick(), "DJ\xE2\x80\x99s 'SET'");
        assert(has(text, "-cne 'AB''12'"));
        assert(has(text, "'DJ\xE2\x80\x99\xE2\x80\x99s ''SET'''"));
        assert(comparableSerial("  \t12 34\xFF\x01 ") == "1234");
        assert(escapePowerShellSingleQuoted("\xE2\x80") == "\xE2\x80" && "a cut character is left as it is");
        std::cout << "case 2 (serials and labels are quoted) OK\n";
    }

    // Without a serial the volume's own number has to be readable; a blank
    // drive has to be blank still.
    {
        DiskToFormat noSerial = stick();
        noSerial.hardwareSerial.clear();
        const std::string text = script(noSerial);
        assert(has(text, "if ($serial -ne '') { return 'DIFFERENT' }"));
        assert(has(text, "if ($volumes.Count -eq 0) { return 'UNREADABLE' }"));
        assert(!has(script(stick()), "if ($volumes.Count -eq 0)"));

        // Neither: a disk with a volume of its own is another one.
        DiskToFormat nothing = noSerial;
        nothing.filesystemUuid.clear();
        assert(has(script(nothing), "if ($volumes.Count -gt 0) { return 'DIFFERENT' }"));
        assert(!has(text, "if ($volumes.Count -gt 0) { return 'DIFFERENT' }"));
        assert(has(script(nothing), "$look -le 5; $look++) {\n        $volumes"));
        assert(has(text, "$look -le 1; $look++) {\n        $volumes"));

        DiskToFormat blank = noSerial;
        blank.filesystemUuid.clear();
        blank.hasNoPartitions = true;
        assert(has(script(blank), "-ne 'RAW'"));
        assert(!has(script(blank), "Get-Partition -DiskNumber"));
        assert(!has(text, "'RAW'"));
        std::cout << "case 3 (what is compared without a serial) OK\n";
    }

    // What the answers mean.
    {
        assert(windowsFormatOutcome("OK\r", 0).ok);
        for (const auto &outcome : {windowsFormatOutcome("DIFFERENT", 10), windowsFormatOutcome("", 10),
                                    windowsFormatOutcome("UNREADABLE", 11), windowsFormatOutcome("", 11)}) {
            assert(!outcome.ok);
            assert(outcome.untouched);
            assert(outcome.errorMessage.rfind("Nothing was formatted: ", 0) == 0);
            assert(has(outcome.errorMessage, "pick it in the list again"));
        }
        // Anything else may have wiped something.
        for (const auto &outcome : {windowsFormatOutcome("", 1), windowsFormatOutcome("", 0),
                                    windowsFormatOutcome("ERROR: CHANGED", 1), windowsFormatOutcome("ERROR: x", 1)}) {
            assert(!outcome.ok);
            assert(!outcome.untouched);
            assert(has(outcome.errorMessage, "left half formatted"));
            assert(has(outcome.errorMessage, "format it again"));
        }
        std::cout << "case 4 (what the answers mean) OK\n";
    }

#ifdef _WIN32
    // Wine has a powershell.exe that does nothing.
    if (std::system("powershell.exe -NoProfile -Command \"exit 7\"") != 7) {
        std::cout << "NOT RUN: no working PowerShell here, so the script's decisions were not tried\n";
        return 0;
    }
    const auto dir = std::filesystem::temp_directory_path() / "seabass-format-script-test";
    std::filesystem::create_directories(dir);
    const std::string all = "clear;style;partition;format the partition;";

    Ran ran = run(dir, stick(), Found{});
    assert(ran.result == "OK" && ran.exitCode == 0 && ran.calls == all);

    const auto refused = [&](const DiskToFormat &disk, const Found &found, const std::string &why, int code) {
        const Ran r = run(dir, disk, found);
        assert(r.calls.empty() && "nothing may be changed on a disk that is not the chosen one");
        assert(r.result == why);
        assert(r.exitCode == code);
    };
    Found other;
    other.serial = "ZZ99";
    refused(stick(), other, "DIFFERENT", 10);
    other = {};
    other.size = "31000000512";
    refused(stick(), other, "DIFFERENT", 10);
    other = {};
    other.busType = "SATA";
    refused(stick(), other, "DIFFERENT", 10);
    other = {};
    other.volumeSerial = "DEADBEEF";  // two sticks with one made-up serial
    refused(stick(), other, "DIFFERENT", 10);
    other = {};
    other.serial = "";
    refused(stick(), other, "UNREADABLE", 11);
    other = {};
    other.there = false;
    refused(stick(), other, "UNREADABLE", 11);

    // With a serial that matches, a volume that cannot be read is no reason
    // to refuse.
    other = {};
    other.volumeSerial = "";
    ran = run(dir, stick(), other);
    assert(ran.result == "OK" && ran.calls == all);

    DiskToFormat noSerial = stick();
    noSerial.hardwareSerial.clear();
    other = {};
    other.serial = "";
    ran = run(dir, noSerial, other);
    assert(ran.result == "OK" && ran.calls == all);
    other.volumeSerial = "";
    refused(noSerial, other, "UNREADABLE", 11);

    // Chosen with neither: the same size is not enough for a stick that has
    // a volume, with or without a serial number that is the same.
    DiskToFormat nothing = noSerial;
    nothing.filesystemUuid.clear();
    other.volumeSerial = "DEADBEEF";
    refused(nothing, other, "DIFFERENT", 10);
    DiskToFormat onlySerial = stick();
    onlySerial.filesystemUuid.clear();
    refused(onlySerial, Found{}, "DIFFERENT", 10);
    other.volumeSerial = "";
    ran = run(dir, nothing, other);
    assert(ran.result == "OK" && ran.calls == all);
    // Plugged in just now, its volume without a letter for the first looks:
    // another stick once it has one. One that never gets any is not refused.
    other.volumeSerial = "DEADBEEF";
    other.letterAfter = 4;
    refused(nothing, other, "DIFFERENT", 10);
    other.letterAfter = 1000;
    ran = run(dir, nothing, other);
    assert(ran.result == "OK" && ran.calls == all);
    other.letterAfter = 0;
    other.volumeSerial = "";
    other.partitionsUnread = true;
    refused(nothing, other, "UNREADABLE", 11);
    // As a format that failed leaves it: a partition table and nothing in it.
    other = {};
    other.serial = "";
    other.partitions = false;
    ran = run(dir, nothing, other);
    assert(ran.result == "OK" && ran.calls == all);
    other = {};
    other.partitions = false;
    ran = run(dir, onlySerial, other);
    assert(ran.result == "OK" && ran.calls == all);

    // Two partitions: known by either.
    other = {};
    other.serial = "";
    other.volumeSerial = "11112222";
    other.secondVolumeSerial = "0A2B3C4D";
    ran = run(dir, noSerial, other);
    assert(ran.result == "OK" && ran.calls == all);
    other.volumeSerial = "";
    ran = run(dir, noSerial, other);
    assert(ran.result == "OK" && ran.calls == all);
    other.secondVolumeSerial = "33334444";
    refused(noSerial, other, "DIFFERENT", 10);

    DiskToFormat blank = noSerial;
    blank.filesystemUuid.clear();
    blank.hasNoPartitions = true;
    other = {};
    other.serial = "";
    other.partitions = false;
    other.partitionStyle = "RAW";
    ran = run(dir, blank, other);
    assert(ran.result == "OK" && ran.calls == all);
    other.partitionStyle = "MBR";
    refused(blank, other, "DIFFERENT", 10);

    // Swapped while the script asks for the volumes: nothing is wiped.
    other = {};
    other.swappedByTheVolumes = true;
    refused(stick(), other, "DIFFERENT", 10);

    // Not there for a moment after the wipe: the same stick is finished. Not
    // there for longer: said.
    other = {};
    other.awayAfterTheWipe = 3;
    ran = run(dir, stick(), other);
    assert(ran.result == "OK" && ran.calls == all);
    other.awayAfterTheWipe = 100;
    ran = run(dir, stick(), other);
    assert(ran.calls == "clear;" && ran.result == "ERROR: CHANGED" && ran.exitCode == 1);

    // Swapped between the wipe and the next step: the other disk is left
    // alone.
    other = {};
    other.swappedByTheWipe = true;
    ran = run(dir, stick(), other);
    assert(ran.calls == "clear;" && ran.result == "ERROR: CHANGED" && ran.exitCode == 1);

    std::filesystem::remove_all(dir);
    std::cout << "case 5 (the script's decisions, run) OK\n";
#endif

    std::cout << "windows_format_script_test OK\n";
    return 0;
}
