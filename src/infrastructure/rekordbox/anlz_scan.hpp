// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "domain/track.hpp"

namespace seabass::infrastructure::rekordbox
{

// What is wrong with one of a track's analysis files (#363).
struct BrokenAnlzFile
{
    enum class State
    {
        Missing,     // a row names the .DAT and it is not there
        Damaged,     // it reads whole and is no sound analysis file
        Unreadable,  // it is there, or may be, and its bytes do not come
    };
    std::string path;  // absolute, UTF-8
    State state = State::Damaged;
    std::string why;   // for the log; empty for Missing and Damaged
};

// One audio file with a broken analysis file, whichever rows name it.
struct TrackWithBrokenAnlz
{
    std::string audioFile;  // as the first row names it
    std::string title;
    std::string artist;
    bool audioThere = false;  // else it cannot be analysed again
    std::vector<BrokenAnlzFile> files;
};

struct AnlzScanResult
{
    std::vector<TrackWithBrokenAnlz> broken;  // in the rows' order
    std::size_t tracks = 0;         // audio files with an analysis file named
    std::size_t tracksChecked = 0;  // fewer when stopped before the end
    std::size_t filesRead = 0;
    bool cancelled = false;
    // The stick was no longer there: `broken` is what was found before.
    bool stickGone = false;
};

// `file` if it is broken. `mayBeMissing`: not there is no fault. Exposed for
// a single file's check (a track's waveform badge, #366); scanAnlzFiles()
// uses the same.
std::optional<BrokenAnlzFile> brokenAnlzFile(const std::filesystem::path &file, bool mayBeMissing,
                                             std::size_t &filesRead);

// One named analysis file (a .DAT path under the stick) with its siblings:
// the broken ones among its .DAT, .EXT and .2EX. An .EXT or .2EX that is
// not there beside its .DAT is none: many exports have none.
std::vector<BrokenAnlzFile> brokenAnlzSiblingsOf(const std::filesystem::path &dat, std::size_t &filesRead);

// Reads every analysis file the rows of `libraries` (those of one stick,
// mounted at `stickRoot`) name, each once, and says which are broken. An
// .EXT or .2EX that is not there beside its .DAT is none: many exports have
// none. A track no row names an analysis file for was never analysed, and is
// not listed. Reads only. `stop`, asked before each track, ends it with what
// was found so far.
// `progress` is called with the tracks checked and their number.
AnlzScanResult scanAnlzFiles(const std::vector<const std::vector<domain::Track> *> &libraries,
                             const std::filesystem::path &stickRoot, const std::function<bool()> &stop,
                             const std::function<void(std::size_t, std::size_t)> &progress = {});

}  // namespace seabass::infrastructure::rekordbox
