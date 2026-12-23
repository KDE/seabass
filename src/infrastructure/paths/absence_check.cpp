// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/absence_check.hpp"

#if defined(_WIN32) && defined(__GLIBCXX__)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "infrastructure/long_paths.hpp"
#endif

namespace seabass::infrastructure
{

void absenceAsWindowsSaysIt([[maybe_unused]] const std::filesystem::path &file, [[maybe_unused]] std::error_code &ec)
{
#if defined(_WIN32) && defined(__GLIBCXX__)
    if (ec != std::errc::no_such_file_or_directory) {
        return;
    }
    const std::filesystem::path asked = file.is_absolute() ? longPathSafe(file) : file;
    if (::GetFileAttributesW(asked.c_str()) != INVALID_FILE_ATTRIBUTES) {
        ec = std::make_error_code(std::errc::resource_unavailable_try_again);
        return;
    }
    const DWORD error = ::GetLastError();
    // No file can have an invalid name.
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_INVALID_NAME) {
        return;
    }
    ec = error == ERROR_ACCESS_DENIED ? std::make_error_code(std::errc::permission_denied)
                                      : std::error_code(static_cast<int>(error), std::system_category());
#endif
}

bool existsAsWindowsSaysIt(const std::filesystem::path &file, std::error_code &ec)
{
    const bool there = std::filesystem::exists(file, ec);
#if defined(_WIN32) && defined(__GLIBCXX__)
    if (!there && !ec) {
        std::error_code absent = std::make_error_code(std::errc::no_such_file_or_directory);
        absenceAsWindowsSaysIt(file, absent);
        if (absent == std::errc::resource_unavailable_try_again) {
            return true;  // there after all
        }
        if (absent != std::errc::no_such_file_or_directory) {
            ec = absent;
        }
    }
#endif
    return there;
}

}  // namespace seabass::infrastructure
