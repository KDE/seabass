// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <system_error>

namespace seabass::infrastructure
{

// Answers "is something at this path that is not an empty file". It is the
// one place that settles what a folder, or anything else that is not a
// regular file, counts as for the guards of the form "exists and has a
// size". Those guards used to call file_size() on whatever was there:
// libstdc++ fails for a folder (and the unchecked error code made it read
// as a huge size), MSVC gives a folder a size of 0 without an error. The
// same folder then counted as present on Linux and as absent on Windows.
//
// The Linux reading is the safe one and is kept on both: only a missing
// entry and a regular file of size 0 are "nothing". A folder, a device, a
// file that cannot be sized and a path that cannot be looked at all count
// as something, so a guard refuses rather than treats them as free.
inline bool entryHoldsBytes(const std::filesystem::path &path)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::file_status status = fs::status(path, ec);
    if (status.type() == fs::file_type::not_found) {
        return false;
    }
    if (ec || status.type() != fs::file_type::regular) {
        return true;
    }
    const std::uintmax_t size = fs::file_size(path, ec);
    return ec || size != 0;
}

}  // namespace seabass::infrastructure
