// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/stored_name.hpp"

#include <algorithm>
#include <string_view>
#include <system_error>

#include "application/path_key.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#endif

namespace fs = std::filesystem;

namespace seabass::infrastructure
{

std::function<bool(const fs::path &, const fs::path &)> sameEntryForTesting;

bool hasAccent(std::string_view name)
{
    return std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; });
}

bool listsNamesDecomposed(const fs::path &root)
{
    if (sameEntryForTesting) {
        return true;
    }
#if defined(__APPLE__)
    struct statfs info = {};
    if (::statfs(root.c_str(), &info) != 0) {
        return false;
    }
    const std::string_view type(info.f_fstypename);
    return type == "msdos" || type == "exfat";
#else
    static_cast<void>(root);
    return false;
#endif
}

std::string storedName(const fs::path &listedPath, const std::string &listed, bool listedDecomposed)
{
    if (!listedDecomposed || !hasAccent(listed)) {
        return listed;
    }
    // Composed with the table that composes every key, which joins a letter
    // and its marks and never replaces a character by another.
    const std::string composed = application::composedPathSpelling(listed);
    if (composed == listed) {
        return listed;
    }
    const fs::path composedPath = listedPath.parent_path() / pathFromUtf8(composed);
    if (sameEntryForTesting) {
        return sameEntryForTesting(listedPath, composedPath) ? composed : listed;
    }
    std::error_code ec;
    return fs::equivalent(listedPath, composedPath, ec) && !ec ? composed : listed;
}

}  // namespace seabass::infrastructure
