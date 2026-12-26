// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// For a test that a text does NOT hold a folder's path.

#include <filesystem>
#include <string>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace seabass::testing
{

// Every slash the same way round, and one where several stand together: a
// JSON text writes each backslash twice.
inline std::string withPlainSlashes(const std::string &text)
{
    std::string plain;
    for (const char c : text) {
        const char slash = c == '\\' ? '/' : c;
        if (slash != '/' || plain.empty() || plain.back() != '/') {
            plain += slash;
        }
    }
    return plain;
}

// Whether the text names the path, however it writes the slashes. Asked in
// one spelling only, "it is not there" is true on Windows of a text that
// holds the path in the other.
inline bool namesPath(const std::string &text, const std::filesystem::path &path)
{
    return withPlainSlashes(text).find(withPlainSlashes(pathToUtf8(path))) != std::string::npos;
}

}  // namespace seabass::testing
