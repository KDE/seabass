// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <vector>

#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure
{

using LeftoverRemover = std::function<void(const std::filesystem::path &, std::error_code &)>;

inline void removeWholeTree(const std::filesystem::path &path, std::error_code &ec)
{
    std::filesystem::remove_all(path, ec);
}

// Removes what `isStale` names among the entries of `folder`: leftovers of
// a run that crashed, swept at startup. Never throws, and one entry that
// cannot be looked at or removed (on Windows, a file a virus scanner holds
// open) does not keep the others.
inline void removeStaleEntries(
    const std::filesystem::path &folder,
    const std::function<bool(const std::filesystem::directory_entry &, const std::string &name)> &isStale,
    const LeftoverRemover &remove) noexcept
{
    namespace fs = std::filesystem;
    try {
        // Listed first and removed after, so no removal disturbs the walk.
        std::vector<fs::path> stale;
        std::error_code walkEc;
        for (fs::directory_iterator it(folder, walkEc), end; !walkEc && it != end; it.increment(walkEc)) {
            try {
                if (isStale(*it, pathToUtf8(it->path().filename()))) {
                    stale.push_back(it->path());
                }
            } catch (const std::exception &) {
                // A name that is no valid text is not one of ours.
            }
        }
        for (const fs::path &path : stale) {
            try {
                std::error_code ec;
                remove(path, ec);
            } catch (const std::exception &) {
                // The next start tries again.
            }
        }
    } catch (...) {
        // Out of memory, at worst: the next start sweeps.
    }
}

}  // namespace seabass::infrastructure
