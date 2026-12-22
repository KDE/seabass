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

// Engine's own colour for a pad, for a cue or loop that brings none.
// Measured on WHALESHARK2 (2026-10-02) from the cues Engine OS itself
// labelled "Cue N" / "Loop N": pad 1 yellow, 2 orange, 3 purple, 4 red.
// No sample for pads 5 to 8 on that stick, so those repeat the four:
// visible is what matters here, not which shade.
inline PadColour engineDefaultPadColour(int pad)
{
    static constexpr PadColour palette[4] = {
        {0xF4, 0xD3, 0x38},
        {0xEF, 0x81, 0x30},
        {0xAA, 0x55, 0xC4},
        {0xCE, 0x32, 0x39},
    };
    return palette[((pad - 1) % 4 + 4) % 4];
}

// The player's own default for each pad, from the Cue N / Loop N cues it
// wrote with all eight in one library.
inline PadColour enginePlayerPadColour(int pad)
{
    static constexpr PadColour palette[8] = {
        {0xF4, 0xD3, 0x38}, {0xEF, 0x81, 0x30}, {0xAA, 0x55, 0xC4}, {0xCE, 0x32, 0x39},
        {0x86, 0xC6, 0x4B}, {0x20, 0xC6, 0x70}, {0x00, 0xA8, 0xA9}, {0x15, 0x71, 0xE2},
    };
    return palette[((pad - 1) % 8 + 8) % 8];
}

// Whether `hex`, spelled as the Engine reader spells a colour, is a default
// for the pad: the player's, or what engineDefaultPadColour() writes.
inline bool isEngineDefaultPadColourHex(int pad, const std::string &hex)
{
    const auto spelled = [](const PadColour &c) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", c.r, c.g, c.b);
        return std::string(buf);
    };
    return hex == spelled(enginePlayerPadColour(pad)) || hex == spelled(engineDefaultPadColour(pad));
}

}  // namespace seabass::domain
