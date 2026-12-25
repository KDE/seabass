// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>

#include "domain/track.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::gui
{

// What the user did to one hot cue pad of a track.
struct PadEdit
{
    enum class Kind
    {
        Set,    // a new cue, over whatever cue the pad had
        Move,   // the pad's cue to another place
        Clear,
        Label,  // the pad's cue in another name or colour, each library's place kept
    };
    Kind kind = Kind::Set;
    int pad = 1;  // 1 to 8
    // On rekordbox's timeline, as every position a page shows (Set, Move).
    double positionMs = 0.0;
    // Empty is none, and nothing at all is what the cue has already (Move,
    // Label) or none (Set). A cue without a colour gets the pad's own in
    // Engine, which shows none for one without.
    std::optional<std::string> name;
    std::optional<std::string> color;
};

// What the pad held in each library when the edit was made, on
// rekordbox's timeline; nothing for a free pad or a library without the track.
// DeviceLibrary and OneLibrary have it twice, for newer players and for older
// ones (hotCuePadOf()), and an export can have the two at different places.
struct PadHeld
{
    infrastructure::rekordbox::PadInLists rekordbox;
    infrastructure::rekordbox::PadInLists oneLibrary;
    std::optional<domain::CuePoint> engine;

    bool any() const { return rekordbox.any() || oneLibrary.any() || engine; }
};

// Engine's own colour for a pad, "#RRGGBB".
std::string enginePadColour(int pad);

// A name as hot cue pad `pad` gets it: one line, and none for "Cue 3" on pad
// 3, which is how Engine spells a cue without a name.
std::string cuePadName(int pad, const std::string &name);

// The edit with its name so, and no colour for black, which is how a cue
// without one reads.
PadEdit asWritten(PadEdit edit);

}  // namespace seabass::gui
