// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "infrastructure/rekordbox/big_endian.hpp"

namespace seabass::infrastructure::rekordbox
{

// Where the texts in an analysis file's sections are, for the anonymizer,
// which overwrites them, and for the check of a finished export. Both only
// know the text a section declares, so a wrong length leaves text that
// neither looks at (#613). Hence one strict rule for both: every length has
// to add up exactly, or the answer is "can't tell" (nullopt) and the file
// must not be in an export. Every analysis file in tests/fixtures passes.

// A UTF-16BE text with its closing NUL: `bytes` is even and at least 2.
struct AnlzTextSpan
{
    std::size_t offset = 0;
    std::size_t bytes = 0;
};

// The path in a PPTH section (all of its bytes, from the tag on): behind a
// header of 16 bytes, and up to the section's end.
inline std::optional<AnlzTextSpan> pathTextOf(const std::string &section)
{
    constexpr std::size_t HeaderSize = 16;
    if (section.size() < HeaderSize || readU32BE(section, 4) != HeaderSize) {
        return std::nullopt;
    }
    const std::uint32_t lenPath = readU32BE(section, 12);
    if (lenPath < 4 || lenPath % 2 != 0 || lenPath != section.size() - HeaderSize) {
        return std::nullopt;
    }
    return AnlzTextSpan{HeaderSize, lenPath};
}

// The comments in a PCO2 section (all of its bytes, from the tag on). The
// entries have to fill it, and each comment has to fit in its entry. An
// entry without a comment has no span.
inline std::optional<std::vector<AnlzTextSpan>> cueCommentTextsOf(const std::string &section)
{
    constexpr std::size_t FirstEntry = 20;
    // Up to and with len_comment; the comment follows.
    constexpr std::size_t EntryFixedSize = 44;
    // What rekordbox puts behind a comment, the colour first: 0, 4 or 44
    // bytes. With more than that, len_comment is too short and the rest of
    // the comment is in there.
    constexpr std::size_t LargestTail = 44;
    if (section.size() < FirstEntry) {
        return std::nullopt;
    }
    std::vector<AnlzTextSpan> texts;
    std::size_t offset = FirstEntry;
    const std::uint16_t numCues = readU16BE(section, 16);
    for (std::uint16_t i = 0; i < numCues; ++i) {
        // By subtraction throughout: a sum with a length out of the file
        // wraps where size_t is 32 bits.
        const std::size_t left = section.size() - offset;
        if (left < EntryFixedSize) {
            return std::nullopt;
        }
        const std::uint32_t lenEntry = readU32BE(section, offset + 8);
        if (lenEntry < EntryFixedSize || lenEntry > left) {
            return std::nullopt;
        }
        const std::uint32_t lenComment = readU32BE(section, offset + EntryFixedSize - 4);
        const std::size_t room = lenEntry - EntryFixedSize;
        if (lenComment % 2 != 0 || lenComment > room || room - lenComment > LargestTail) {
            return std::nullopt;
        }
        if (lenComment > 0) {
            texts.push_back({offset + EntryFixedSize, lenComment});
        }
        offset += lenEntry;
    }
    if (offset != section.size()) {
        return std::nullopt;
    }
    return texts;
}

}  // namespace seabass::infrastructure::rekordbox
