// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

/// \file
/// \brief The library's version numbers and what made a result: Revisions, version(), versionNumber(), revisions().

#pragma once

#include "musicanalyze/export.hpp"

/// The library's version: what its interface is. The only place it is
/// written down; the build reads it from these three lines.
///
/// Binary compatibility (docs/binary-compatibility.md in the library's
/// source tree): before 1.0 the SOVERSION follows the minor version, so
/// every minor version may break the binary interface and a patch version
/// never does; from 1.0 on it is the major version. The result structs (Analysis, BeatGridAnalysis, KeyAnalysis,
/// Waveform and the others) are plain value structs: adding, removing or
/// reordering a member, or changing its type, breaks the binary interface
/// and raises SOVERSION. Enums may grow at the end, flag enums by the next
/// bit; neither is a break.
/// The major version.
#define MUSICANALYZE_VERSION_MAJOR 0
/// The minor version.
#define MUSICANALYZE_VERSION_MINOR 13
/// The patch version.
#define MUSICANALYZE_VERSION_PATCH 0
/// A version as one number, to compare with MUSICANALYZE_VERSION:
/// `#if MUSICANALYZE_VERSION >= MUSICANALYZE_VERSION_CHECK(0, 9, 0)`.
#define MUSICANALYZE_VERSION_CHECK(major, minor, patch) (((major) << 16) | ((minor) << 8) | (patch))
/// The version of the headers as one number (MUSICANALYZE_VERSION_CHECK).
#define MUSICANALYZE_VERSION                                                                                                        \
    MUSICANALYZE_VERSION_CHECK(MUSICANALYZE_VERSION_MAJOR, MUSICANALYZE_VERSION_MINOR, MUSICANALYZE_VERSION_PATCH)

namespace musicanalyze
{

/// What made a result, one number a part: it goes up with every change
/// after which the same audio can give another result, and with no other
/// (a faster analyzer that finds the same beats keeps its number). Kept
/// beside a stored result, it says whether an analysis of today would
/// still give it, and which code a report of a wrong grid is about.
/// \details
/// Raising one: tests/results.txt holds what each part makes of generated
/// audio under the numbers it was written with, and the library's test
/// fails when a result has changed and the number has not. Raise the
/// number here, then write the file again (musicanalyze_test --write).
/// That is a reminder and not a proof: it sees a change on the audio the
/// test makes, and music has more in it than that.
/// Grid 2: the audio is listened to in blocks (the same grid on 2,828 of
/// 2,831 tracks, see grid.cpp), and no grid is looked for under 8 kHz.
/// Grid 3: a straight grid is set on the click of its hits (by up to
/// 5 ms, see HitBeforeTheClickMs in grid.cpp).
/// Grid 4: the tempo curve reads the onset function with every rise
/// spread over some 10 ms either way (CurveHearsWithinMs in grid.cpp):
/// other followed grids, other tracks followed, and another confidence
/// where a rhythm is found in more of a track.
/// Grid 5: a window of the tempo curve takes its period from the onsets
/// as they are where those repeat too (measuredSharply() in grid.cpp):
/// other followed grids, by a few ms on most and by much where a grid was
/// carried through a passage with nothing to correct it by.
/// Grid 6: a track whose tempo holds (the tempo curve wanders by three
/// thousandths at most) is followed only where the followed grid sits
/// tighter on the hits than the straight one, or the track goes on
/// without the straight grid's hits: a few tracks that were followed get
/// a straight grid.
/// Grid 7: a followed grid holds a tempo for a stretch where it had one a
/// beat (calmed() in grid.cpp).
/// Grid 8: a track that steps to another tempo for its first or last
/// tenth or more is followed (stepsToAnotherTempo() in grid.cpp), where
/// it kept the straight grid of the longer part: a few tracks.
inline constexpr int GridRevision = 8;
/// The key part's revision, under the same rule as GridRevision.
/// Key 2: the pitch picture is read from the harmonic part of the audio
/// (Separator in key.cpp), and the tuning is a circular mean over
/// fifteenths of a semitone (pictureOf() in key.cpp): another key on
/// some tracks, another margin on most. Exact on 65.2 percent of the
/// held-back GiantSteps clips (302) and 64.7 of the held-back GiantSteps
/// MTG clips with sure keys (575), against 63.9 and 57.2 with Key 1.
/// Key 3: the 24 keys are scored again (keyScores() in key.cpp) from Key
/// 2's scores of the whole track and of how it starts and ends, the bass,
/// the triads held and the changes between them, and a small network's
/// reading of the spectrum (networkOf() in key.cpp): another key on about
/// one track in five, another margin on all, on another scale. Exact on
/// 67.2, 65.0 and 68.6 percent of the held-back clips of GiantSteps,
/// GiantSteps MTG and FMAK (2,745 songs of 17 genres), against 65.2, 64.7
/// and 62.9 with Key 2: clear on FMAK only (5.8 points, 95 percent range
/// 4.3 to 7.2), within chance on the two GiantSteps sets, as is the drop
/// on their major keys.
inline constexpr int KeyRevision = 3;
/// The waveform part's revision, under the same rule as GridRevision.
inline constexpr int WaveformRevision = 1;

/// What made a result: one revision number a part (GridRevision,
/// KeyRevision, WaveformRevision), to be kept beside a stored result.
struct MUSICANALYZE_EXPORT Revisions
{
    /// The grid's revision (GridRevision).
    int grid = 0;
    /// The key's revision (KeyRevision).
    int key = 0;
    /// The waveform's revision (WaveformRevision).
    int waveform = 0;
    /// \brief Whether two sets of revisions are the same.
    /// \param other The revisions to compare with.
    /// \return True where every part's revision is equal.
    /// \since 0.12 (defaulted in the header before)
    bool operator==(const Revisions &other) const;
};

/// \brief The version of the library that is linked.
/// \return The version as a string, "MAJOR.MINOR.PATCH" (for example "0.12.0"),
/// where the lines above are those of the headers a caller was built with.
/// \since 0.1
MUSICANALYZE_EXPORT const char *version();
/// \brief The version of the library that is linked, as one number.
/// \return MUSICANALYZE_VERSION as the library was built: compare it with
/// MUSICANALYZE_VERSION_CHECK(), not the text of version().
/// \since 0.9
MUSICANALYZE_EXPORT int versionNumber();
/// \brief The revisions of the library that is linked.
/// \return One revision number a part, of the library that is linked:
/// the same as GridRevision, KeyRevision and WaveformRevision in the
/// headers a caller was built with where those match the library. A
/// caller that stores results compares them with this, not with the
/// header's numbers. The experimental mix measures have their own,
/// experimental::mixRevision() in experimental/mix.hpp.
/// \since 0.1
MUSICANALYZE_EXPORT Revisions revisions();

}  // namespace musicanalyze
