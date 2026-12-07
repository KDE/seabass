// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"

// Cues in a track's analysis files as rekordbox writes them, with names,
// colours and loops, for the tests that move them (#239).
namespace seabass::testing
{

namespace rb = infrastructure::rekordbox;

inline const char *const DjName = "Abfahrt \xc3\xbc \xe5\xa4\x9c \xf0\x9f\x8e\xb5";
inline const char *const LoopName = "Schleife \xc3\xa9";
inline const char *const MemoryName = "Pause \xc3\x9f";

inline void putBE(std::string &bytes, std::size_t at, std::uint32_t value, int size = 4)
{
    for (int i = 0; i < size; ++i) {
        bytes[at + static_cast<std::size_t>(i)] = static_cast<char>((value >> (8 * (size - 1 - i))) & 0xff);
    }
}

struct DressedCue
{
    std::uint32_t pad = 0;  // 0: a memory cue
    std::uint32_t timeMs = 0;
    std::uint32_t endMs = 0;  // 0: no loop
    const char *name = "";
    std::uint32_t microseconds = 0;
    std::uint8_t colourId = 0;
    std::uint8_t colourCode = 0;
    std::uint32_t rgb = 0;
};

// A cue as rekordbox 6 and 7 write it in PCO2: the microseconds past the
// millisecond, a loop's length in beats, the name, the colour with its
// palette code and forty bytes after it.
inline std::string asRekordboxWrites(const DressedCue &cue)
{
    std::string out("PCP2", 4);
    out.resize(44, '\0');
    putBE(out, 4, 16);
    putBE(out, 12, cue.pad);
    out[16] = cue.endMs ? 2 : 1;
    putBE(out, 17, 1000, 3);
    putBE(out, 20, cue.timeMs);
    putBE(out, 24, cue.endMs ? cue.endMs : 0xFFFFFFFFu);
    out[28] = static_cast<char>(cue.colourId);
    out[29] = 1;
    putBE(out, 30, cue.microseconds, 2);
    if (cue.endMs) {
        putBE(out, 32, 346, 2);
        putBE(out, 36, 4, 2);
        putBE(out, 38, 1, 2);
    }
    const std::string name = rb::anlzCommentBytes(cue.name);
    putBE(out, 40, static_cast<std::uint32_t>(name.size()));
    out += name;
    // rekordbox 7 writes a memory cue with these bytes too, its RGB 0; one
    // with a colour id is written without them here, as older ones are, so
    // that the id is what reads.
    if (cue.pad || cue.colourId == 0) {
        std::string colour(44, '\0');
        putBE(colour, 0, (std::uint32_t{cue.colourCode} << 24) | cue.rgb);
        out += colour;
    }
    putBE(out, 8, static_cast<std::uint32_t>(out.size()));
    return out;
}

inline std::vector<DressedCue> dressedCues()
{
    return {{1, 1000, 0, DjName, 507, 0, 42, 0x305AFF},
            {2, 2000, 0, "", 0, 0, 9, 0xE0641B},
            {4, 3352, 5007, LoopName, 108, 0, 36, 0x24FF8C},
            {5, 6000, 0, "1.1Bars", 0, 0, 0, 0x000000},
            {0, 4000, 0, MemoryName, 260, 3, 0, 0},
            {0, 7000, 0, "Zur\xc3\xbc" "ck", 431, 0, 0, 0}};
}

// The analysis files given `cues`, the hot lists of .DAT
// and .EXT in ascending order and with the older rekordbox's status and
// end fields, as the six real sections that ascend have them.
inline void dressAnalysisFiles(const std::string &extPath, const std::string &datPath, const std::vector<DressedCue> &cues)
{
    std::string pco2[2];
    std::uint16_t count[2] = {0, 0};
    std::vector<rb::LegacyCueEntry> legacy[3];  // memory, pads 1-3, pads 4-8
    for (const DressedCue &cue : cues) {
        const std::size_t list = cue.pad ? 1 : 0;
        pco2[list] += asRekordboxWrites(cue);
        ++count[list];
        rb::LegacyCueEntry entry;
        entry.hotCueNumber = cue.pad;
        entry.timeMs = cue.timeMs;
        entry.isLoop = cue.endMs != 0;
        entry.loopEndMs = cue.endMs;
        entry = rb::AnlzLegacyCueCodec::decodeCues(rb::AnlzLegacyCueCodec::encodeCues({entry}, cue.pad ? 1 : 0)).front();
        putBE(entry.rawBytes, 16, 1);
        putBE(entry.rawBytes, 20, 0);
        if (!entry.isLoop) {
            putBE(entry.rawBytes, 36, 0);
        }
        legacy[cue.pad == 0 ? 0 : cue.pad <= 3 ? 1 : 2].push_back(entry);
    }
    for (const bool ext : {true, false}) {
        const std::string &path = ext ? extPath : datPath;
        rb::AnlzFile file = rb::AnlzFile::readRaw(path);
        std::erase_if(file.sections, [](const rb::AnlzRawSection &s) {
            return s.fourcc == 0x50434F32u || s.fourcc == 0x50434F42u;
        });
        file.sections.push_back({0x50434F42u, rb::AnlzLegacyCueCodec::encodeCues(legacy[ext ? 2 : 1], rb::CueListTypeHot)});
        file.sections.push_back(
            {0x50434F42u, rb::AnlzLegacyCueCodec::encodeCues(ext ? std::vector<rb::LegacyCueEntry>{} : legacy[0],
                                                              rb::CueListTypeMemory)});
        for (const std::uint32_t list : {1u, 0u}) {
            if (ext) {
                std::string section("PCO2", 4);
                section.resize(20, '\0');
                putBE(section, 4, 20);
                putBE(section, 8, static_cast<std::uint32_t>(20 + pco2[list].size()));
                putBE(section, 12, list);
                putBE(section, 16, count[list], 2);
                file.sections.push_back({0x50434F32u, section + pco2[list]});
            }
        }
        file.writeRaw(path);
    }
}

// The .EXT's cues as the builds before #239 left cues they moved: encoded
// afresh, with no name and no colour id.
inline void loseNames(const std::string &path, const std::vector<DressedCue> &cues)
{
    rb::AnlzFile file = rb::AnlzFile::readRaw(path);
    for (rb::AnlzRawSection &section : file.sections) {
        for (const std::uint32_t list : {0u, 1u}) {
            if (section.fourcc == 0x50434F32u && section.rawBytes[15] == static_cast<char>(list)) {
                std::vector<rb::RawHotCueEntry> entries;
                for (const DressedCue &cue : cues) {
                    if ((cue.pad != 0) == (list == 1)) {
                        rb::RawHotCueEntry entry;
                        entry.hotCueNumber = cue.pad;
                        entry.timeMs = cue.timeMs;
                        entry.isLoop = cue.endMs != 0;
                        entry.loopEndMs = cue.endMs;
                        if (cue.pad) {
                            entry.color = std::make_tuple(static_cast<std::uint8_t>(cue.rgb >> 16),
                                                          static_cast<std::uint8_t>(cue.rgb >> 8),
                                                          static_cast<std::uint8_t>(cue.rgb));
                        }
                        entries.push_back(entry);
                    }
                }
                section.rawBytes = rb::AnlzCueCodec::encodeHotCues(entries, list);
            }
        }
    }
    file.writeRaw(path);
}

}  // namespace seabass::testing
