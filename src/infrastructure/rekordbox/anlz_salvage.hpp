// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>

#include "infrastructure/rekordbox/anlz_file.hpp"

namespace seabass::infrastructure::rekordbox
{

// What can be carried over from a damaged analysis file (#362): one that
// AnlzFile::readRaw() refuses, or whose cue lists do not parse.
struct SalvagedAnlz
{
    // A valid file, to be merged with the new analysis as a healthy one is
    // (mergeTrackAnlzFiles()): the header and the path of the new file,
    // every section of the damaged one that is whole, its old grid and
    // waveforms among them, and an empty list for each cue list that is
    // not. Without its old grid the merge drops the phrases, which count
    // that grid's beats.
    AnlzFile file;
    // A cue list of the new file's kinds was not found whole: the DJ may
    // have had cues in it. Never set for a list that was found and is empty.
    bool cuesMayBeMissing = false;
};

// `damaged` is the file's bytes as far as they came, `built` the file
// buildAnlzFiles() made for the track. Past a section that cannot be one,
// the next that can is looked for, so one bad length does not take the cue
// lists behind it along. A cue list counts only when every entry parses.
SalvagedAnlz salvageAnlz(const std::string &damaged, const AnlzFile &built);

// Whether every cue list in `file` parses whole: a file can be a sound
// chain of sections and still hold a broken one.
bool cueListsAreWhole(const AnlzFile &file);

}  // namespace seabass::infrastructure::rekordbox
