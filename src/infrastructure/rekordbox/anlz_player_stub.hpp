// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>

#include <string>
#include <vector>

#include "domain/track.hpp"

namespace seabass::infrastructure::rekordbox
{

// What a .DAT in a track's analysis folder is to a new track going there
// (#550). A player that has to play a track it finds no analysis for
// writes a nearly empty ANLZnnnn.DAT of its own into the folder of the
// track's path (anlzFolderFor()), with no .EXT beside it: the track's
// PPTH, a PVBR, an empty beat grid, the two small waveforms and the two
// legacy cue lists, where the DJ's cues set on the player go. Its header
// and waveform bytes vary between players and are not looked at.
//
// - NotTheTrack: anything else (another track's PPTH, a section such a
//   file does not have, a beat grid with beats and no cues, not an
//   analysis file): never written over. rekordbox's own .DAT has the same
//   sections as a player's file; its beat grid is what tells them apart.
// - Stub: this track's, with the cues its lists hold (none, mostly).
// - StubCuesUnreadable: this track's, but a cue list does not decode:
//   kept, as its cues could not be carried over.
// - KeptWithGrid: this track's, with a beat grid (set on a player, or
//   rekordbox's) and cues, or lists that do not decode: the DJ's, kept
//   as for a clash. Its cues are left out.
//
// Whether a row of a library names the file is the caller's to ask: a
// file a row names is that row's, whatever it holds.
struct PlayerAnlzStub
{
    enum class Kind { NotTheTrack, Stub, StubCuesUnreadable, KeptWithGrid };
    Kind kind = Kind::NotTheTrack;
    std::vector<domain::CuePoint> cues;
};

PlayerAnlzStub playerAnlzStubFor(const std::string &datBytes, const std::string &trackPath);

// What a .DAT with no .EXT or .2EX beside it is to Free Up Space (#550):
// a file a player may have saved a DJ's cues or grid into, when its legacy
// cue lists hold a cue or do not decode, or its beat grid has beats.
// - NotAPlayers: none of that, or not an analysis file at all.
// - ForTrack: such a file, for the track (UTF-8, "/Contents/...") its
//   PPTH names: kept while that track is on the stick.
// - CannotTell: such a file whose PPTH is missing, no UTF-16 (a lone
//   surrogate), or no plain path below the stick's root ("/" alone, a
//   ".." step, a second leading slash, a ":"): kept, as whether its
//   track is there cannot be told.
struct PlayerDat
{
    enum class Kind { NotAPlayers, ForTrack, CannotTell };
    Kind kind = Kind::NotAPlayers;
    std::string trackPath;  // ForTrack only
};
PlayerDat playerDatOf(const std::string &datBytes);

// Whether two lists of cues for one track would take one place: a hot cue
// on the same pad, or any two cues less than domain::CueFallbackToleranceMs
// apart. Two such lists cannot be put together without choosing.
bool cuesClash(const std::vector<domain::CuePoint> &ours, const std::vector<domain::CuePoint> &theirs);

}  // namespace seabass::infrastructure::rekordbox
