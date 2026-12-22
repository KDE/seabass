// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace seabass::domain
{

struct PadColour {
    std::uint8_t r, g, b;
};

// The player's own default for each pad, from the Cue N / Loop N cues it
// wrote with all eight in one library. The writer gives it to a cue or loop
// that brings no colour.
inline PadColour engineDefaultPadColour(int pad)
{
    static constexpr PadColour palette[8] = {
        {0xF4, 0xD3, 0x38}, {0xEF, 0x81, 0x30}, {0xAA, 0x55, 0xC4}, {0xCE, 0x32, 0x39},
        {0x86, 0xC6, 0x4B}, {0x20, 0xC6, 0x70}, {0x00, 0xA8, 0xA9}, {0x15, 0x71, 0xE2},
    };
    return palette[((pad - 1) % 8 + 8) % 8];
}

// Whether `hex`, spelled as the Engine reader spells a colour, is a default
// for the pad. Pads 1 to 4 over again on 5 to 8 count too: Seabass used to
// write those, and they are on sticks.
inline bool isEngineDefaultPadColourHex(int pad, const std::string &hex)
{
    const auto spelled = [](const PadColour &c) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", c.r, c.g, c.b);
        return std::string(buf);
    };
    return hex == spelled(engineDefaultPadColour(pad))
        || hex == spelled(engineDefaultPadColour(((pad - 1) % 4 + 4) % 4 + 1));
}

// The shade Engine's rekordbox import gives rekordbox's palette colour
// `paletteCode`; empty for a code nobody has measured. 08, 13, 15, 17, 20,
// 26, 2B and 3C were matched in the anonymized_library fixture; 09, 16, 21,
// 22, 2A, 34 and 38, which the fixture does not have, in real libraries.
inline std::string engineShadeOfPaletteColour(std::uint8_t paletteCode)
{
    switch (paletteCode) {
    case 0x08:
        return "#07C5FF";
    case 0x09:
        return "#08E1FF";
    case 0x13:
        return "#12FF3F";
    case 0x15:
        return "#14FF14";
    case 0x16:
        return "#2DFF15";
    case 0x17:
        return "#45FF16";
    case 0x20:
        return "#FFEA1F";
    case 0x21:
        return "#FFD620";
    case 0x22:
        return "#FFC321";
    case 0x26:
        return "#FF7525";
    case 0x2A:
        return "#FF2929";
    case 0x2B:
        return "#FF2A3E";
    case 0x34:
        return "#FF33EB";
    case 0x38:
        return "#C337FF";
    case 0x3C:
        return "#763BFF";
    default:
        return {};
    }
}

}  // namespace seabass::domain
