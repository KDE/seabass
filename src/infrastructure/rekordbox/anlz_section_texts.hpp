// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_anlz.h"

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
    if (section[section.size() - 2] != '\0' || section.back() != '\0') {
        return std::nullopt;  // no closing NUL: the path was longer
    }
    return AnlzTextSpan{HeaderSize, lenPath};
}

// The texts in a PCO2 section.
struct AnlzCueTexts
{
    // One for each cue that has a comment.
    std::vector<AnlzTextSpan> comments;
    // Behind the colour of a cue, where rekordbox has nothing to say: 40
    // bytes, enough for a comment whose length was set to 0. Zeroed in an
    // export. A few real files have a stray byte there, so it is no damage.
    std::vector<AnlzTextSpan> unused;
};

// Of a PCO2 section (all of its bytes, from the tag on). The entries have to
// fill it, and each comment with what rekordbox puts behind it, its entry.
inline std::optional<AnlzCueTexts> cueCommentTextsOf(const std::string &section)
{
    constexpr std::size_t FirstEntry = 20;
    // Up to and with len_comment; the comment follows.
    constexpr std::size_t EntryFixedSize = 44;
    // Behind the comment: nothing, the colour, or the colour and 40 bytes.
    // Anything else, and len_comment is wrong.
    constexpr std::size_t ColourSize = 4;
    constexpr std::size_t LongTail = 44;
    if (section.size() < FirstEntry) {
        return std::nullopt;
    }
    AnlzCueTexts texts;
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
        if (lenComment % 2 != 0 || lenComment > room) {
            return std::nullopt;
        }
        const std::size_t tail = room - lenComment;
        if (tail != 0 && tail != ColourSize && tail != LongTail) {
            return std::nullopt;
        }
        const std::size_t tailStart = offset + EntryFixedSize + lenComment;
        if (lenComment > 0) {
            if (section[tailStart - 2] != '\0' || section[tailStart - 1] != '\0') {
                return std::nullopt;  // no closing NUL: the comment goes on
            }
            texts.comments.push_back({offset + EntryFixedSize, lenComment});
        }
        if (tail == LongTail) {
            texts.unused.push_back({tailStart + ColourSize, LongTail - ColourSize});
        }
        offset += lenEntry;
    }
    if (offset != section.size()) {
        return std::nullopt;
    }
    return texts;
}

// The sections rekordbox is known to write. In one with another tag nobody
// knows what is text: it may be a path section whose tag is damaged.
inline bool isKnownAnlzSection(std::uint32_t tag)
{
    using Anlz = rekordbox_anlz_t;
    constexpr std::uint32_t Known[] = {
        Anlz::SECTION_TAGS_PATH, Anlz::SECTION_TAGS_CUES, Anlz::SECTION_TAGS_CUES_2, Anlz::SECTION_TAGS_BEAT_GRID,
        Anlz::SECTION_TAGS_SONG_STRUCTURE, Anlz::SECTION_TAGS_VBR, Anlz::SECTION_TAGS_WAVE_PREVIEW,
        Anlz::SECTION_TAGS_WAVE_TINY, Anlz::SECTION_TAGS_WAVE_SCROLL, Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW,
        Anlz::SECTION_TAGS_WAVE_COLOR_SCROLL, Anlz::SECTION_TAGS_WAVE_3BAND_PREVIEW,
        Anlz::SECTION_TAGS_WAVE_3BAND_SCROLL,
        0x50515432,  // PQT2
        0x50564232,  // PVB2
        0x50564449,  // PVDI
        0x50575643,  // PWVC
    };
    return std::find(std::begin(Known), std::end(Known), tag) != std::end(Known);
}

// The large waveforms, which only stay in an export when asked for.
inline bool isWaveformSection(std::uint32_t tag)
{
    using Anlz = rekordbox_anlz_t;
    constexpr std::uint32_t Waveforms[] = {
        Anlz::SECTION_TAGS_WAVE_SCROLL, Anlz::SECTION_TAGS_WAVE_COLOR_PREVIEW, Anlz::SECTION_TAGS_WAVE_COLOR_SCROLL,
        Anlz::SECTION_TAGS_WAVE_3BAND_PREVIEW, Anlz::SECTION_TAGS_WAVE_3BAND_SCROLL,
    };
    return std::find(std::begin(Waveforms), std::end(Waveforms), tag) != std::end(Waveforms);
}

// Why it can't be told where all texts in `file` are, or nullptr when it can:
// then they are what the two functions above find. A fixed text, for it is
// shown in reports.
//
// A damaged length can also hide one section in another, or in the file's
// header, so these are checked too (#613).
inline const char *whyAnlzTextsAreUncertain(const AnlzFile &file)
{
    using Anlz = rekordbox_anlz_t;
    constexpr std::size_t FileHeaderSize = 28;
    constexpr std::size_t CueListHeaderSize = 24;
    constexpr std::size_t CueListEntrySize = 56;
    if (file.headerBytes.size() != FileHeaderSize) {
        return "the length of its header is not right";
    }
    int paths = 0;
    for (const AnlzRawSection &section : file.sections) {
        const std::string &bytes = section.rawBytes;
        if (!isKnownAnlzSection(section.fourcc)) {
            return "it has a section of an unknown kind";
        }
        if (section.fourcc == static_cast<std::uint32_t>(Anlz::SECTION_TAGS_PATH)) {
            ++paths;
            if (!pathTextOf(bytes)) {
                return "the lengths in its path section do not add up";
            }
        } else if (section.fourcc == static_cast<std::uint32_t>(Anlz::SECTION_TAGS_CUES_2)) {
            if (!cueCommentTextsOf(bytes)) {
                return "the lengths in its list of cue comments do not add up";
            }
        } else if (section.fourcc == static_cast<std::uint32_t>(Anlz::SECTION_TAGS_CUES)) {
            if (bytes.size() < CueListHeaderSize
                || bytes.size() != CueListHeaderSize + CueListEntrySize * readU16BE(bytes, 18)) {
                return "the length of its cue list does not add up";
            }
        } else if (isWaveformSection(section.fourcc)) {
            // One entry size and one number of entries behind the lengths.
            const std::size_t header =
                section.fourcc == static_cast<std::uint32_t>(Anlz::SECTION_TAGS_WAVE_3BAND_PREVIEW) ? 20 : 24;
            if (bytes.size() < header || readU32BE(bytes, 4) != header
                || bytes.size() - header != std::uint64_t(readU32BE(bytes, 12)) * readU32BE(bytes, 16)) {
                return "the length of a waveform does not add up";
            }
        }
    }
    if (paths != 1) {
        return "it does not have exactly one path section";
    }
    return nullptr;
}

}  // namespace seabass::infrastructure::rekordbox
