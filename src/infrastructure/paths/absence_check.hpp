// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <system_error>

namespace seabass::infrastructure
{

// A "no such file" from std::filesystem, checked before it is believed.
//
// A file deleted while somebody still has it open keeps its name until
// the last handle closes, and Windows refuses every stat of it with
// access denied meanwhile. That is classic delete disposition, what
// FAT32 and exFAT do, so sticks; NTFS since Windows 10 1709 deletes the
// POSIX way and the name goes at once. MSVC's library answers that stat
// with permission_denied. libstdc++ on Windows (the MinGW build) stats
// through _wstat, which answers "no such file", so a SQLite journal on
// its way out, still the writer's, read as gone (#217).
//
// Under libstdc++ on Windows a no_such_file_or_directory in `ec` is put
// to Windows itself:
//   - the file or its folder not found: still no_such_file_or_directory;
//   - access denied: permission_denied, as MSVC's library answers;
//   - the file there after all (made again between the two looks, as a
//     journal is by the next transaction): resource_unavailable_try_again,
//     an answer to ask again, not an absence;
//   - anything else: that Windows error, not an absence either.
// Elsewhere `ec` is left as it is.
void absenceAsWindowsSaysIt(const std::filesystem::path &file, std::error_code &ec);

// std::filesystem::exists(file, ec) with its "not there" checked the same
// way (exists() reports an absence with `ec` clear): a file Windows sees
// after all is there; one it refuses is false with permission_denied.
bool existsAsWindowsSaysIt(const std::filesystem::path &file, std::error_code &ec);

}  // namespace seabass::infrastructure
