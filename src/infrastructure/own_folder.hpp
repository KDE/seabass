// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>

#include "infrastructure/system/process_liveness.hpp"

namespace seabass::infrastructure
{

// "<prefix><pid>-<start id>-", what the names of this process's own
// folders and files begin with; a serial number follows.
inline std::string ownNameStart(const std::string &prefix)
{
    return prefix + std::to_string(system::currentPid()) + "-" + std::to_string(system::currentProcessStartId()) + "-";
}

// Whether `name` is exactly "<prefix><pid>-<start id>-<serial>" and that
// process is gone.
inline bool ownerIsGone(const std::string &name, const std::string &prefix)
{
    if (!name.starts_with(prefix)) {
        return false;
    }
    std::uint64_t numbers[3] = {};
    std::size_t at = prefix.size();
    for (int i = 0; i < 3; ++i) {
        const std::size_t end = i < 2 ? name.find('-', at) : name.size();
        if (end == std::string::npos || end == at || name.find_first_not_of("0123456789", at) < end) {
            return false;
        }
        try {
            numbers[i] = std::stoull(name.substr(at, end - at));
        } catch (const std::exception &) {
            return false;
        }
        at = end + 1;
    }
    return !system::isProcessAlive(static_cast<std::int64_t>(numbers[0]), numbers[1]);
}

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
    const std::string owned = ownNameStart(prefix);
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
