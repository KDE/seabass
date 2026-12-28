// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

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
//   file does not have, not an analysis file): never written over.
// - Stub: this track's, with the cues its lists hold (none, mostly).
// - StubCuesUnreadable: this track's, but a cue list does not decode:
//   kept, as its cues could not be carried over.
//
// Whether a row of a library names the file is the caller's to ask: a
// file a row names is that row's, whatever it holds.
struct PlayerAnlzStub
{
    enum class Kind { NotTheTrack, Stub, StubCuesUnreadable };
    Kind kind = Kind::NotTheTrack;
    std::vector<domain::CuePoint> cues;
};

PlayerAnlzStub playerAnlzStubFor(const std::string &datBytes, const std::string &trackPath);

// Whether two lists of cues for one track would take one place: a hot cue
// on the same pad, or any two cues less than domain::CueFallbackToleranceMs
// apart. Two such lists cannot be put together without choosing.
bool cuesClash(const std::vector<domain::CuePoint> &ours, const std::vector<domain::CuePoint> &theirs);

}  // namespace seabass::infrastructure::rekordbox
