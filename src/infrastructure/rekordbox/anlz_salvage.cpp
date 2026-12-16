// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/anlz_salvage.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <optional>
#include <utility>
#include <vector>

#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/cue_list_check.hpp"

namespace seabass::infrastructure::rekordbox
{

namespace
{

constexpr std::uint32_t Pmai = 0x504d4149;
constexpr std::uint32_t Ppth = 0x50505448;
constexpr std::uint32_t Pcob = 0x50434f42;
// rekordbox's file header, where the damaged file's own does not say.
constexpr std::size_t UsualHeader = 28;
constexpr std::size_t SectionStart = 12;

// The section that starts at `at`, if one can: a name as rekordbox gives
// them ("P" and three capitals or digits) and lengths that fit.
std::optional<AnlzRawSection> sectionAt(const std::string &bytes, std::size_t at)
{
    if (at > bytes.size() || bytes.size() - at < SectionStart || bytes[at] != 'P') {
        return std::nullopt;
    }
    for (std::size_t i = 1; i < 4; ++i) {
        const char c = bytes[at + i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
            return std::nullopt;
        }
    }
    const std::uint32_t lenHeader = readU32BE(bytes, at + 4);
    const std::uint32_t lenTag = readU32BE(bytes, at + 8);
    if (lenHeader < SectionStart || lenHeader > lenTag || lenTag > bytes.size() - at) {
        return std::nullopt;
    }
    return AnlzRawSection{readU32BE(bytes, at), bytes.substr(at, lenTag)};
}

// Hot or memory: the field both kinds of cue list have after the lengths.
std::uint32_t listTypeOf(const AnlzRawSection &section)
{
    return section.rawBytes.size() >= 16 ? readU32BE(section.rawBytes, 12) : 0xFFFFFFFFu;
}

bool cueListIsWhole(const AnlzRawSection &section)
{
    const std::string &bytes = section.rawBytes;
    const std::uint32_t type = listTypeOf(section);
    if (type != CueListTypeHot && type != CueListTypeMemory) {
        return false;
    }
    try {
        if (section.fourcc == Pcob) {
            // The list an older Seabass or a player left with a wrong
            // header or links (#33) holds all its cues.
            if (type == CueListTypeMemory && auditLegacyMemoryList(bytes).repairable()) {
                return true;
            }
            AnlzLegacyCueCodec::checkSection(bytes);
            return true;
        }
        // decodeHotCues() answers a list it cannot make out with an empty
        // one: the count and the length are held against what it read.
        constexpr std::size_t ListHeader = 20;
        if (bytes.size() < ListHeader
            || AnlzCueCodec::decodeHotCues(bytes, type).size() != readU16BE(bytes, 16)) {
            return false;
        }
        std::size_t end = ListHeader;
        for (std::uint16_t i = 0; i < readU16BE(bytes, 16); ++i) {
            end += readU32BE(bytes, end + 8);
        }
        return end == bytes.size();
    } catch (const std::exception &) {
        return false;
    }
}

}  // namespace

bool cueListsAreWhole(const AnlzFile &file)
{
    return std::all_of(file.sections.begin(), file.sections.end(), [](const AnlzRawSection &section) {
        return !isCueListSection(section.fourcc) || cueListIsWhole(section);
    });
}

SalvagedAnlz salvageAnlz(const std::string &damaged, const AnlzFile &built)
{
    std::size_t at = UsualHeader;
    if (damaged.size() >= SectionStart && readU32BE(damaged, 0) == Pmai) {
        const std::size_t own = readU32BE(damaged, 4);
        if (sectionAt(damaged, own)) {
            at = own;
        }
    }
    std::vector<AnlzRawSection> found;
    while (at < damaged.size()) {
        if (auto section = sectionAt(damaged, at)) {
            // A cue list that does not parse may have a wrong length: what
            // lies inside it is looked at too.
            if (!isCueListSection(section->fourcc) || cueListIsWhole(*section)) {
                at += section->rawBytes.size();
                found.push_back(std::move(*section));
                continue;
            }
        }
        at = damaged.find('P', at + 1);
        if (at == std::string::npos) {
            break;
        }
    }

    SalvagedAnlz salvaged;
    salvaged.file = built;
    std::erase_if(salvaged.file.sections,
                  [](const AnlzRawSection &section) { return isReplacedAnalysisSection(section.fourcc); });
    // Every cue list in its place in the new file, by kind and by hot or
    // memory; the first found, as a second would be a leftover.
    for (AnlzRawSection &section : salvaged.file.sections) {
        if (!isCueListSection(section.fourcc)) {
            continue;
        }
        const auto same = std::find_if(found.begin(), found.end(), [&](const AnlzRawSection &one) {
            return one.fourcc == section.fourcc && listTypeOf(one) == listTypeOf(section);
        });
        if (same == found.end()) {
            salvaged.cuesMayBeMissing = true;
        } else {
            section.rawBytes = same->rawBytes;
        }
    }
    // The old grid and waveforms, the phrases, and sections nobody knows.
    for (AnlzRawSection &section : found) {
        const bool there = std::any_of(salvaged.file.sections.begin(), salvaged.file.sections.end(),
                                       [&](const AnlzRawSection &one) { return one.fourcc == section.fourcc; });
        if (!there && section.fourcc != Ppth && !isCueListSection(section.fourcc)) {
            salvaged.file.sections.push_back(std::move(section));
        }
    }
    return salvaged;
}

}  // namespace seabass::infrastructure::rekordbox
