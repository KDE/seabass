// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <vector>

#include "gui/edit/sticks_compared.hpp"

namespace seabass::gui
{

// What Update Backup Stick (#348) shows of a comparison: one row for each
// track or playlist and what is otherwise about it, however many libraries
// say so. Nothing here decides: the verdicts are the comparison's.
struct BackupUpdateRow
{
    enum class About { Track, Details, Cues, Analysis, Playlist };

    About about = About::Track;
    std::string title;  // of the track, or the playlist with its folders
    std::string artist;
    // What is otherwise, a line each.
    std::vector<std::string> lines;
    // By format, in the order DeviceLibrary, OneLibrary, Engine.
    std::vector<std::string> libraries;
    // StickDifference::key of everything this row stands for.
    std::vector<std::string> keys;
    bool ticked = false;
    // The DJ said no to it the last time.
    bool declinedBefore = false;
};

struct BackupUpdateGroup
{
    // In the order shown: a question first, what is only told last.
    enum class Kind { Ask, NewTracks, Playlists, Cues, Analysis, Details, Removed, BackupsOwn };

    Kind kind = Kind::Ask;
    std::vector<BackupUpdateRow> rows;
};

// What nothing is said about, and why.
struct BackupUpdateNote
{
    std::string text;
    // The tracks or playlists it is about; empty for a whole library.
    std::vector<std::string> names;
};

struct BackupUpdateOverview
{
    std::vector<BackupUpdateGroup> groups;  // none without a row
    std::vector<BackupUpdateNote> notCompared;
    // Whether the backup stick knows what both had after the last update.
    bool hasNote = false;
    // It has a note that is not used, and why; empty otherwise.
    std::string noteTrouble;

    // The two are alike in all that could be compared.
    bool nothingToDo() const { return groups.empty(); }
};

BackupUpdateOverview backupUpdateOverview(const SticksCompared &compared);

}  // namespace seabass::gui
