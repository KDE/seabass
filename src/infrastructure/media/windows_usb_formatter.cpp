// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/media/windows_usb_formatter.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

#include "infrastructure/media/windows_format_script.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::media
{

namespace
{

// wholeDiskPath is always "\\.\PhysicalDriveN" -- constructed by
// WindowsRemovableMediaLocator itself, never a path this project accepts
// from anywhere else (see FormatUsbStick's own staleness check, which
// re-validates the path is still one of that locator's current results
// before this ever runs).
std::optional<int> parseDiskNumber(const std::string &wholeDiskPath)
{
    auto pos = wholeDiskPath.rfind("PhysicalDrive");
    if (pos == std::string::npos) {
        return std::nullopt;
    }
    std::string digits = wholeDiskPath.substr(pos + std::string("PhysicalDrive").size());
    if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](unsigned char c) { return std::isdigit(c); })) {
        return std::nullopt;
    }
    return std::stoi(digits);
}

// Under the user's temp directory, whose path carries the user's name:
// a path, never a narrow string, so a name outside the ANSI code page
// still opens.
std::filesystem::path tempFilePath(const std::string &suffix)
{
    std::error_code ec;
    const std::filesystem::path tempDir = std::filesystem::temp_directory_path(ec);
    auto uniquePart = std::chrono::steady_clock::now().time_since_epoch().count();
    std::ostringstream oss;
    oss << "seabass-format-" << ::GetCurrentProcessId() << "-" << uniquePart << suffix;
    return tempDir / oss.str();
}

}  // namespace

std::optional<std::uint64_t> WindowsUsbFormatter::maxSizeFor(domain::UsbFilesystem fs) const
{
    if (fs == domain::UsbFilesystem::Fat32) {
        // Windows' own Format-Volume (like the format.com/GUI path it
        // wraps, and diskpart before it) refuses to create a FAT32 volume
        // over 32GB -- a Microsoft-imposed limit, not a filesystem one.
        // Verified as a known, documented Windows limitation; not yet
        // independently reproduced against a real >32GB stick on real
        // hardware (see the plan's "Real-hardware verification" section)
        // -- this ceiling exists specifically so FormatUsbStick refuses
        // that combination before Clear-Disk ever runs, rather than
        // discovering the failure after the disk is already wiped.
        constexpr std::uint64_t ThirtyTwoGb = 32ULL * 1024 * 1024 * 1024;
        return ThirtyTwoGb;
    }
    return std::nullopt;
}

bool WindowsUsbFormatter::format(const application::DiskToFormat &disk, domain::UsbFilesystem fsType,
                                  const std::string &volumeLabel, std::string &errorMessage,
                                  application::FormatState &state, application::ProgressReporter &progress)
{
    auto diskNumber = parseDiskNumber(disk.wholeDiskPath);
    if (!diskNumber) {
        errorMessage = "Internal error: not a recognized Windows physical drive path (" + disk.wholeDiskPath + ")";
        return false;
    }

    progress.start("Formatting disk " + std::to_string(*diskNumber), 0);

    const std::filesystem::path scriptPath = tempFilePath(".ps1");
    const std::filesystem::path resultPath = tempFilePath(".result.txt");
    {
        // Written with a UTF-8 byte order mark so PowerShell reads the label
        // and the result path in it as UTF-8 rather than in the ANSI code
        // page.
        std::ofstream script(scriptPath, std::ios::binary);
        script << "\xEF\xBB\xBF"
               << windowsFormatScript(*diskNumber, disk, fsType, volumeLabel, pathToUtf8(resultPath));
    }

    // The wide call, because the script path is in the parameters.
    const std::wstring parameters = L"-NoProfile -ExecutionPolicy Bypass -File \"" + scriptPath.wstring() + L"\"";

    SHELLEXECUTEINFOW execInfo = {};
    execInfo.cbSize = sizeof(SHELLEXECUTEINFOW);
    execInfo.fMask = SEE_MASK_NOCLOSEPROCESS;
    execInfo.lpVerb = L"runas";  // triggers the real UAC consent prompt -- see this class's own comment
    execInfo.lpFile = L"powershell.exe";
    execInfo.lpParameters = parameters.c_str();
    execInfo.nShow = SW_HIDE;

    std::error_code removeEc;
    if (!::ShellExecuteExW(&execInfo) || execInfo.hProcess == nullptr) {
        DWORD err = ::GetLastError();
        progress.finish();
        std::filesystem::remove(scriptPath, removeEc);
        if (err == ERROR_CANCELLED) {
            errorMessage = "Formatting was cancelled at the Windows permission prompt.";
        } else {
            errorMessage = "Couldn't start the elevated formatting step (Windows error " + std::to_string(err) + ").";
        }
        return false;
    }

    // The elevated script is running: from here on only its own word that it
    // stopped before Clear-Disk says that the disk is as it was.
    state = application::FormatState::Begun;
    ::WaitForSingleObject(execInfo.hProcess, INFINITE);
    DWORD exitCode = 1;
    if (!::GetExitCodeProcess(execInfo.hProcess, &exitCode)) {
        exitCode = 1;
    }
    ::CloseHandle(execInfo.hProcess);
    progress.finish();
    std::filesystem::remove(scriptPath, removeEc);

    std::ifstream resultFile(resultPath);
    std::string result;
    std::getline(resultFile, result);
    resultFile.close();
    std::filesystem::remove(resultPath, removeEc);

    const WindowsFormatOutcome outcome = windowsFormatOutcome(result, exitCode);
    state = outcome.state;
    errorMessage = outcome.errorMessage;
    return outcome.ok;
}

}  // namespace seabass::infrastructure::media
