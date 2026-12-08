// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "domain/track.hpp"

namespace seabass::infrastructure::engine
{

// The label Engine stores for a cue or a loop: the comment without its
// trailing NULs (every reader and writer of a cue comment takes those
// off), cut to the 255 bytes the blobs give the label's length. Both
// quick_cues_blob and loops_blob encode that length in a single byte, so
// a longer name would wrap it and corrupt the whole blob on read, taking
// every cue of the track with it. The cut lands on a UTF-8 code point
// boundary, so the stored label stays valid text.
inline std::string engineCueLabel(const std::string &comment)
{
    std::string label = domain::withoutTrailingNuls(comment);
    constexpr std::size_t MaxBytes = 255;
    if (label.size() <= MaxBytes) {
        return label;
    }
    std::size_t cut = MaxBytes;
    while (cut > 0 && (static_cast<std::uint8_t>(label[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    return label.substr(0, cut);
}

// "Cue 3" or "Loop 3" on pad 3: what Engine OS calls a cue nobody named
// (the cue-offsets fixture, WHALESHARK2). No name to give rekordbox.
inline bool isEngineDefaultLabel(const domain::CuePoint &cue)
{
    const std::string pad = std::to_string(cue.hotCueNumber);
    const std::string name = domain::withoutTrailingNuls(cue.comment);
    return cue.kind == domain::CuePoint::Kind::Hot && (name == "Cue " + pad || name == "Loop " + pad);
}

}  // namespace seabass::infrastructure::engine
