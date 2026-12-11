// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/library_file_name.hpp"

#include <cstddef>
#include <initializer_list>
#include <string_view>

#include "application/stick_identity.hpp"
#include "infrastructure/hashing/sha256.hpp"

namespace seabass::application
{

namespace
{

bool isHex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

// `id` is runs of hex digits of exactly these lengths, joined by '-'.
bool isHexGroups(std::string_view id, std::initializer_list<std::size_t> groups)
{
    std::size_t at = 0;
    bool first = true;
    for (std::size_t length : groups) {
        if (!first) {
            if (at >= id.size() || id[at] != '-') {
                return false;
            }
            ++at;
        }
        first = false;
        if (id.size() - at < length) {
            return false;
        }
        for (std::size_t i = 0; i < length; ++i) {
            if (!isHex(id[at + i])) {
                return false;
            }
        }
        at += length;
    }
    return at == id.size();
}

}  // namespace

std::string shortSha256Hex(std::string_view text)
{
    return infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(text)).substr(0, 16);
}

bool isLabelKeyedLibraryId(const std::string &id)
{
    // "<label>-<capacity in bytes>": a non-empty label, a '-', digits.
    const std::size_t dash = id.rfind('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 == id.size()) {
        return false;
    }
    for (std::size_t i = dash + 1; i < id.size(); ++i) {
        if (!isDigit(id[i])) {
            return false;
        }
    }
    // Ids of that shape which are an identity of their own.
    if (id.starts_with("folder-") && isHexGroups(std::string_view(id).substr(7), {16})) {
        return false;
    }
    return !isHexGroups(id, {4, 4}) && !isHexGroups(id, {8, 4, 4, 4, 12});
}

std::string libraryFileStem(const std::string &id)
{
    if (isLabelKeyedLibraryId(id)) {
        return "label-" + shortSha256Hex(id);
    }
    return StickIdentity::sanitizeForFileName(id);
}

std::string legacyLibraryFileStem(const std::string &id)
{
    if (!isLabelKeyedLibraryId(id)) {
        return {};
    }
    return StickIdentity::sanitizeForFileName(id);
}

}  // namespace seabass::application
