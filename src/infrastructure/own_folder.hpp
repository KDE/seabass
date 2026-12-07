// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

#include "infrastructure/system/process_liveness.hpp"

namespace seabass::infrastructure
{

// Makes a new folder in `parent`, which must exist, that nobody else has:
// "<prefix><pid>-<start id>-<serial>", the serial counted for the whole
// process. The folder is really made by this call; a name already taken,
// by whatever it is, is passed over. A name from the clock alone was shared
// by two saves that read the same time, each then overwriting the copies
// the other would roll back to (#244). Throws when it cannot be made.
inline std::filesystem::path makeOwnFolder(const std::filesystem::path &parent, const std::string &prefix)
{
    namespace fs = std::filesystem;
    static std::atomic<std::uint64_t> serial{0};
    const std::string owned = prefix + std::to_string(system::currentPid()) + "-"
        + std::to_string(system::currentProcessStartId()) + "-";
    for (;;) {
        const fs::path folder = parent / (owned + std::to_string(serial++));
        std::error_code ec;
        if (fs::create_directory(folder, ec)) {
            return folder;
        }
        std::error_code lookEc;
        if (ec && !fs::exists(fs::symlink_status(folder, lookEc))) {
            throw fs::filesystem_error("could not make a folder", folder, ec);
        }
    }
}

}  // namespace seabass::infrastructure
