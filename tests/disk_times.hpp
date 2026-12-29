// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Whether the disk a test runs on can hold a file time before 1980.

#include <filesystem>
#include <system_error>

// Last, so its macros meet none of the headers above.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace seabass::testing
{

// FAT, FAT32 and exFAT count from 1980, and Windows refuses to set an
// earlier time there. Only for a test run on such a disk on purpose, to say
// which part it leaves out: on any other disk a refused time still fails
// the test. `folder` has to exist.
inline bool diskStartsIn1980(const std::filesystem::path &folder)
{
#if defined(_WIN32)
    std::error_code ec;
    std::filesystem::path real = std::filesystem::canonical(folder, ec);
    if (ec) {
        real = std::filesystem::absolute(folder).make_preferred();
    }
    wchar_t root[MAX_PATH + 1] = {};
    wchar_t name[MAX_PATH + 1] = {};
    if (::GetVolumePathNameW(real.c_str(), root, MAX_PATH + 1) == 0
        || ::GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, name, MAX_PATH + 1) == 0) {
        return false;
    }
    return ::lstrcmpiW(name, L"FAT") == 0 || ::lstrcmpiW(name, L"FAT32") == 0 || ::lstrcmpiW(name, L"exFAT") == 0;
#else
    (void)folder;
    return false;
#endif
}

}  // namespace seabass::testing
