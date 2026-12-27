// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "domain/matching_policy.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/track_rows.hpp"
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
        // A pad that holds a hot cue and a loop in the rekordbox libraries
        // (#516): the loop to pad `toPad`, the first free one in every
        // library, or only one of the two kept. Engine's loop on the pad goes
        // along, and its hot cue goes for KeepLoop.
        MoveLoop,
        KeepHot,
        KeepLoop,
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
    int toPad = 0;  // MoveLoop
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
    // Engine's hot loop on the pad, which is not the pad's cue there.
    std::optional<domain::CuePoint> engineLoop;
    // OneLibrary's cue table has a row on the pad, for any of its rows of the
    // track, whatever its analysis file holds.
    bool inOneLibraryTable = false;
    // Whether MP3 cue timing was corrected between the libraries (Preferences)
    // when this was read. The place of an edit was chosen under the same
    // setting: padEditRefusal() refuses it under the other.
    bool mp3TimesCorrected = domain::MatchingPolicy::correctMp3CueTiming();

    bool any() const { return rekordbox.any() || oneLibrary.any() || engine; }
    // Nothing on the pad in any library: neither an Engine loop nor a row in
    // OneLibrary's cue table, which the bar does not show.
    bool isFree() const { return !any() && !engineLoop && !inOneLibraryTable; }
};

// Whether a PadEdit splits a pad that holds a hot cue and a loop (#516).
bool splitsPad(PadEdit::Kind kind);

// What a pad holds where it holds a hot cue and a loop in a rekordbox
// library (#516): each as the first library has it, newer players' list
// first. Nothing unless every rekordbox library that has anything on the pad
// has the two and nothing else (PadInLists::cueAndLoop()), each list at one
// place for each (a loop's end too), and newer players' list among them: a
// pair only in the older list is not split there, as the cue reader keeps one
// of its entries per pad. Engine is not asked here: padEditRefusal() does.
struct CueAndLoop
{
    domain::CuePoint hot;
    domain::CuePoint loop;
};
std::optional<CueAndLoop> cueAndLoopOn(const PadHeld &held);

// The pad a loop of pad `pad` can go to: the first that is free in every
// library (PadHeld::isFree()), and not in `taken`; 0 for none
// (domain::firstFreePad()).
int firstFreePad(const std::array<PadHeld, 8> &held, int pad, const std::vector<int> &taken = {});

// Whether the setting for MP3 cue timing changed since `held` was read, for a
// track it matters to: Engine's cue would be up to some 51 ms from the place
// chosen, and rekordbox's not.
bool mp3TimingChangedSince(const PadHeld &held, const TrackRows &rows);

// Engine's own colour for a pad, "#RRGGBB".
std::string enginePadColour(int pad);

// A name as hot cue pad `pad` gets it: one line, and none for "Cue 3" on pad
// 3, which is how Engine spells a cue without a name.
std::string cuePadName(int pad, const std::string &name);

// The edit with its name so, and no colour for black, which is how a cue
// without one reads.
PadEdit asWritten(PadEdit edit);

// An edit of a pad with what it was made on: where the libraries list the
// track, and what they had on the pad.
struct StagedPad
{
    PadEdit edit;
    TrackRows rows;
    PadHeld held;
};

// What to stage when `then` follows `staged`, an edit of the same pad of the
// same track that is not saved yet; nothing when the pad is then as the stick
// has it, and what was staged goes.
//
// `rows` and `held` stay the first edit's: with the second's, a stick changed
// between the two would be taken for what the user had seen.
//
// A cleared pad stays cleared when a Move or a Label follows: it shows as
// free, with no cue to move or name.
//
// A cue the libraries have at different places has no one place to go back
// to: a Move to either of them stays staged.
std::optional<StagedPad> mergePadEdits(const std::optional<StagedPad> &staged, const StagedPad &then);

}  // namespace seabass::gui
