// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/online_only.hpp"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/stat.h>
#endif

#include "infrastructure/long_paths.hpp"

namespace seabass::infrastructure
{

bool isOnlineOnly(const std::filesystem::path &file)
{
#if defined(_WIN32)
    // By number: older headers do not have the last two.
    constexpr DWORD Offline = 0x00001000;             // FILE_ATTRIBUTE_OFFLINE
    constexpr DWORD RecallOnOpen = 0x00040000;        // FILE_ATTRIBUTE_RECALL_ON_OPEN
    constexpr DWORD RecallOnDataAccess = 0x00400000;  // FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
    const DWORD attributes = ::GetFileAttributesW(longPathSafe(file).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & (Offline | RecallOnOpen | RecallOnDataAccess)) != 0;
#elif defined(__APPLE__)
    constexpr unsigned int Dataless = 0x40000000;  // SF_DATALESS
    struct stat status = {};
    return ::lstat(file.c_str(), &status) == 0 && (status.st_flags & Dataless) != 0;
#else
    static_cast<void>(file);
    return false;
#endif
}

}  // namespace seabass::infrastructure
