// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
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

// Reads every analysis file the rows of `libraries` (those of one stick,
// mounted at `stickRoot`) name, each once, and says which are broken. An
// .EXT or .2EX that is not there beside its .DAT is none: many exports have
// none. A track no row names an analysis file for was never analysed, and is
// not listed. Reads only. A cancel ends it with what was found so far.
// `progress` is called with the tracks checked and their number.
AnlzScanResult scanAnlzFiles(const std::vector<const std::vector<domain::Track> *> &libraries,
                             const std::filesystem::path &stickRoot, const application::CancellationToken &cancel,
                             const std::function<void(std::size_t, std::size_t)> &progress = {});

}  // namespace seabass::infrastructure::rekordbox
