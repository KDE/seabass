// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <iostream>

namespace seabass::testing
{

// Puts a link that points at itself where `path` is: every look at it then
// fails (ELOOP), as on a stick that will not answer, with no permissions
// involved. Windows lets only a privileged user make a symbolic link, so
// there this returns false and the caller leaves the case out.
inline bool makeUnlookable(const std::filesystem::path &path)
{
#if defined(_WIN32)
    std::cout << "SKIPPED on Windows (a link loop needs a privilege there): the case with " << path.filename()
              << std::endl;
    return false;
#else
    std::filesystem::remove_all(path);
    std::filesystem::create_symlink(path, path);
    return true;
#endif
}

}  // namespace seabass::testing
