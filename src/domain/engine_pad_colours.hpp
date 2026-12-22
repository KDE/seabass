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

// The same, spelled as the Engine reader spells a colour.
inline std::string engineDefaultPadColourHex(int pad)
{
    const PadColour c = engineDefaultPadColour(pad);
    char buf[8];
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", c.r, c.g, c.b);
    return buf;
}

}  // namespace seabass::domain
