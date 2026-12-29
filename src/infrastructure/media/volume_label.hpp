// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cctype>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "domain/import_field_checks.hpp"

namespace seabass::infrastructure::media
{

// The label the volume mounted at `root` carries itself. The mount folder
// is not always named after it: of two sticks with one name, the second is
// mounted as NAME1 (Linux) or "NAME 1" (macOS). Nothing when `root` is not
// the root of a volume (a folder on the computer), when the volume has no
// label, or when the system does not say. Asks the system, never the stick's
// own files: one call per read of a library.
std::optional<std::string> mountedVolumeLabel(const std::string &root);

// udev's ID_FS_LABEL_ENC as the label it stands for: "\x20" is a space.
inline std::string decodedUdevLabel(std::string_view encoded)
{
    const auto digit = [](char c) {
        return c <= '9' ? c - '0' : std::tolower(static_cast<unsigned char>(c)) - 'a' + 10;
    };
    std::string label;
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '\\' && i + 3 < encoded.size() && encoded[i + 1] == 'x'
            && std::isxdigit(static_cast<unsigned char>(encoded[i + 2])) != 0
            && std::isxdigit(static_cast<unsigned char>(encoded[i + 3])) != 0) {
            label += static_cast<char>(digit(encoded[i + 2]) * 16 + digit(encoded[i + 3]));
            i += 3;
        } else {
            label += encoded[i];
        }
    }
    return label;
}

// How many bytes the character at `at` has, 0 when it is no UTF-8.
inline std::size_t utf8CharacterAt(std::string_view text, std::size_t at)
{
    for (std::size_t length = 1; length <= 4 && at + length <= text.size(); ++length) {
        if (domain::isWellFormedUtf8(text.substr(at, length))) {
            return length;
        }
    }
    return 0;
}

inline bool isLabelBlank(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

inline std::string_view withoutBlanksAround(std::string_view label)
{
    while (!label.empty() && isLabelBlank(label.front())) {
        label.remove_prefix(1);
    }
    while (!label.empty() && isLabelBlank(label.back())) {
        label.remove_suffix(1);
    }
    return label;
}

// A volume's name from the two that udev gives. `encoded` (ID_FS_LABEL_ENC)
// has every character; `plain` (ID_FS_LABEL) has "_" for a space, and is
// only the answer when there is no other. A FAT name with accents can be in
// an old code page, and which one is not known: such a byte is "_" here too.
inline std::string labelFromUdev(std::string_view encoded, std::string_view plain)
{
    const std::string decoded = decodedUdevLabel(encoded);
    const std::string_view text = withoutBlanksAround(decoded);
    std::string label;
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t length = utf8CharacterAt(text, i);
        if (length == 0 || static_cast<unsigned char>(text[i]) < 0x20 || text[i] == 0x7f) {
            label += '_';
            ++i;
        } else {
            label += text.substr(i, length);
            i += length;
        }
    }
    return label.empty() ? std::string(plain) : label;
}

// The name in the identifier of a stick without a volume number, which is
// its label and size: udev's own spelling, as it always was, so that what is
// kept under it is still found. `label` itself when it is not the volume's
// (a folder's, a model's) or udev says nothing.
inline std::string labelForIdentifier(const std::string &label, std::string_view encoded, std::string_view plain)
{
    return !plain.empty() && label == labelFromUdev(encoded, plain) ? std::string(plain) : label;
}

// Whether `recorded`, a stick's name as Seabass wrote it down, can be that
// of a stick called `name`. On Linux it was udev's ID_FS_LABEL until #660:
// one "_" for every run of blanks, and for a character that is no UTF-8.
// Only for a name recorded that long ago (a backup's, a row's): of two
// sticks here now, "MY_STICK" and "MY STICK" are two names. `anyCase`: as
// players compare the name in a cover link.
inline bool recordedLabelMayBe(std::string_view recorded, std::string_view name, bool anyCase = false)
{
    recorded = withoutBlanksAround(recorded);
    name = withoutBlanksAround(name);
    std::size_t r = 0;
    std::size_t n = 0;
    while (r < recorded.size() && n < name.size()) {
        const auto wanted = static_cast<unsigned char>(recorded[r]);
        const auto got = static_cast<unsigned char>(name[n]);
        if (wanted == got || (anyCase && std::tolower(wanted) == std::tolower(got))) {
            ++r;
            ++n;
        } else if (wanted != '_') {
            return false;
        } else if (isLabelBlank(name[n])) {
            ++r;
            while (n < name.size() && isLabelBlank(name[n])) {
                ++n;
            }
        } else if (got >= 0x80 || got < 0x20 || got == 0x7f) {
            ++r;
            const std::size_t length = utf8CharacterAt(name, n);
            n += length == 0 ? 1 : length;
        } else {
            return false;
        }
    }
    return r == recorded.size() && n == name.size() && !recorded.empty();
}

// Test hook: asked before the system, for a folder that stands in for a
// stick. Nothing answered: the system is asked as always.
inline std::function<std::optional<std::string>(const std::string &root)> volumeLabelForTesting;

}  // namespace seabass::infrastructure::media
