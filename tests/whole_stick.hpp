// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <tuple>
#include <utility>

#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::testing
{

// Every file and folder under `root`, by name, with its size, time and
// contents: equal before and after what must write nothing.
using WholeStick = std::map<std::string, std::tuple<std::uintmax_t, std::filesystem::file_time_type, std::string>>;

inline WholeStick wholeStick(const std::filesystem::path &root)
{
    namespace fs = std::filesystem;
    WholeStick found;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        std::string contents = "a folder";
        std::uintmax_t size = 0;
        if (entry.is_regular_file()) {
            std::ifstream in(entry.path(), std::ios::binary);
            contents.assign(std::istreambuf_iterator<char>(in), {});
            size = fs::file_size(entry.path());
        }
        found[pathToUtf8(entry.path())] = {size, fs::last_write_time(entry.path()), std::move(contents)};
    }
    return found;
}

}  // namespace seabass::testing
