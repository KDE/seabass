// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::testing
{

// While it lives, a read through readWholeFile() of a file `stops` picks
// out stops after the bytes it says, as on a damaged stick (#296); every
// other file reads as it is. Gone with it, so an assert that fires on the
// way never leaves the hook behind for the next case.
class ReadStops
{
public:
    using Pick = std::function<std::optional<std::size_t>(const std::filesystem::path &read)>;

    explicit ReadStops(Pick pick)
    {
        infrastructure::readStopsAtForTesting() = [pick = std::move(pick)](const std::string &read) {
            return pick(pathFromUtf8(read));
        };
    }

    // The read of `path` (the same file, however it is spelled) stops
    // after `bytes`.
    ReadStops(const std::filesystem::path &path, std::size_t bytes)
        : ReadStops([path, bytes](const std::filesystem::path &read) -> std::optional<std::size_t> {
            std::error_code ec;
            if (read == path || std::filesystem::equivalent(read, path, ec)) {
                return bytes;
            }
            return std::nullopt;
        })
    {
    }

    ~ReadStops() { infrastructure::readStopsAtForTesting() = nullptr; }
    ReadStops(const ReadStops &) = delete;
    ReadStops &operator=(const ReadStops &) = delete;
};

}  // namespace seabass::testing
