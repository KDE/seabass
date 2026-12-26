// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <system_error>

#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/absence_check.hpp"

namespace seabass::infrastructure
{

// Three answers, not two. A read error is not "there is nothing there":
// only a clean "not found" is NotThere. Nothing is deleted, overwritten or
// reported as gone on CannotTell.
enum class Presence {
    There,
    NotThere,
    CannotTell,
};

struct Looked
{
    Presence presence = Presence::CannotTell;
    std::filesystem::file_type type = std::filesystem::file_type::none;
    std::error_code error;  // why, when CannotTell

    bool isFile() const
    {
        return presence == Presence::There && type == std::filesystem::file_type::regular;
    }
    bool isFolder() const
    {
        return presence == Presence::There && type == std::filesystem::file_type::directory;
    }
    bool notThere() const
    {
        return presence == Presence::NotThere;
    }
    bool cannotTell() const
    {
        return presence == Presence::CannotTell;
    }
};

// What is at `path`, following links.
inline Looked lookAt(const std::filesystem::path &path)
{
    namespace fs = std::filesystem;
    Looked looked;
    const fs::file_status status = fs::status(path.is_absolute() ? longPathSafe(path) : path, looked.error);
    if (status.type() == fs::file_type::not_found) {
        std::error_code absent = std::make_error_code(std::errc::no_such_file_or_directory);
        absenceAsWindowsSaysIt(path, absent);
        if (absent == std::errc::no_such_file_or_directory) {
            looked.presence = Presence::NotThere;
            looked.type = fs::file_type::not_found;
            looked.error.clear();
        } else {
            looked.error = absent;
        }
        return looked;
    }
    if (!looked.error && status.type() != fs::file_type::none && status.type() != fs::file_type::unknown) {
        looked.presence = Presence::There;
        looked.type = status.type();
    } else if (!looked.error) {
        looked.error = std::make_error_code(std::errc::io_error);
    }
    return looked;
}

}  // namespace seabass::infrastructure
