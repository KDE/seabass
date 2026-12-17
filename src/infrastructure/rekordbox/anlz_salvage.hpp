// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "domain/track.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"

namespace seabass::infrastructure::rekordbox
{

// What can be carried over from a damaged analysis file (#362): one that
// AnlzFile::readRaw() refuses, or whose cue lists do not parse.
struct SalvagedAnlz
{
    // A valid file, to be merged with the new analysis as a healthy one is
    // (mergeTrackAnlzFiles()): the header and the path of the new file,
    // every section of the damaged one that is whole and of a kind Seabass
    // knows, its old grid and waveforms among them, and an empty list for each cue list that is
    // not. Without its old grid the merge drops the phrases, which count
    // that grid's beats.
    AnlzFile file;
    // A cue list of the new file's kinds was not found whole: the DJ may
    // have had cues in it. Never set for a list that was found and is empty.
    bool cuesMayBeMissing = false;
    // Those lists, by section and by hot or memory.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> listsLost;
};

// `damaged` is the file's bytes as far as they came, `built` the file
// buildAnlzFiles() made for the track. Past a section that cannot be one,
// the next that can is looked for, so one bad length does not take the cue
// lists behind it along. A cue list counts only when every entry parses.
SalvagedAnlz salvageAnlz(const std::string &damaged, const AnlzFile &built);

// Whether every cue list in `file` parses whole: a file can be a sound
// chain of sections and still hold a broken one.
bool cueListsAreWhole(const AnlzFile &file);

// Whether `file`'s beat grid, if it has one, has room for the beats it
// counts.
bool gridIsWhole(const AnlzFile &file);

// One of a track's analysis files as it was found: sound, damaged (its
// bytes, all of them), or not there (neither).
struct FoundAnlz
{
    std::optional<AnlzFile> sound;
    std::optional<std::string> damaged;
};
// A file's bytes as one or the other.
FoundAnlz foundAnlz(std::string bytes);

// A track's files ready for mergeTrackAnlzFiles(), and what is left of the
// cues in them.
struct MendedTrackAnlz
{
    TrackAnlzFiles files;
    // Made here rather than found sound.
    bool datMade = false;
    bool extMade = false;
    bool twoExMade = false;
    // A cue list of these files is empty now that others of them, or other
    // libraries, may have the cues of.
    bool listsToFill = false;
    // The cues every whole list holds, and the ones no whole list speaks
    // for: pads 1 to 3, pads 4 to 8, the memory cues.
    std::vector<domain::CuePoint> cues;
    bool lowPadsLost = false;
    bool highPadsLost = false;
    bool memoryLost = false;

    bool mended() const { return datMade || extMade || twoExMade; }
    bool cuesLost() const { return lowPadsLost || highPadsLost || memoryLost; }
};

// A damaged file gives what is whole in it (salvageAnlz()). A .DAT that is
// not there is made, and so is an .EXT or .2EX missing beside a .DAT that is
// not sound. Beside a sound one they stay missing, as ever.
MendedTrackAnlz mendTrackAnlzFiles(const FoundAnlz &dat, const FoundAnlz &ext, const FoundAnlz &twoEx,
                                   const std::string &builtDat, const std::string &builtExt,
                                   const std::string &builtTwoEx);

struct RescuedCues
{
    std::vector<domain::CuePoint> cues;
    // Lost, and nothing that could be asked can say whether there were any:
    // no other place of rekordbox's, and no Engine, or memory cues, which
    // Engine does not keep.
    bool mayBeMissing = false;
    // Pads taken from Engine, as no place of rekordbox's could be asked.
    bool fromEngine = false;
    // The first of rekordbox's places says there are none of those that
    // were lost, and they were not taken from where there are: the index
    // of that other place, or Engine. The DJ may have deleted them.
    std::optional<std::size_t> leftInPlace;
    bool leftInEngine = false;
};

// The cues of a mended set: its own, and what it lost from the first of
// `rekordbox` (the track's other analysis files, OneLibrary's cue table:
// each whole), also where that one has none; with no such place (and an
// `engine`: nullopt where it has no row, or one that is damaged) the hot cues of `engine`. Engine's memory cue is its main
// cue, which Engine sets by itself, so it is never taken for the DJ's. An
// own cue that only the legacy lists still hold has no name or exact
// colour there, and gets them from the same cue elsewhere.
RescuedCues rescueCues(const MendedTrackAnlz &set, const std::vector<std::vector<domain::CuePoint>> &rekordbox,
                       const std::optional<std::vector<domain::CuePoint>> &engine);

// Whether an analysis file may be made where a row says it is and it is
// not: a .DAT below /PIONEER/USBANLZ and nowhere else.
bool isUsualAnalysisPath(const std::string &datPath);

}  // namespace seabass::infrastructure::rekordbox
