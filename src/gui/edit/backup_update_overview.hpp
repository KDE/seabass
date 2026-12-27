// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <vector>

#include "domain/track.hpp"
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

    // To show and play a track: from the main stick if it is there.
    bool onMain = false;
    std::string artworkPath;
    std::string format;     // a library that has it, and its row there
    std::string sourceId;
    std::string filePath;   // empty when it cannot be played
    std::vector<domain::CuePoint> cues;
    // The covers a playlist's thumbnail is made of, at most four.
    std::vector<std::string> covers;
};

struct BackupUpdateGroup
{
    // In the order shown: a question first, what is only told last.
    // ToldOnly: what an update cannot bring in line yet.
    enum class Kind { Ask, NewTracks, Playlists, Cues, Analysis, Details, Removed, ToldOnly, BackupsOwn };

    Kind kind = Kind::Ask;
    std::vector<BackupUpdateRow> rows;
};

// What nothing is said about, and why.
struct BackupUpdateNote
{
    std::string text;
    // The tracks or playlists it is about, each once, by name; empty for a
    // whole library.
    std::vector<std::string> names;
    bool ofPlaylists = false;
};

// All the notes are about, each once however many of them name it.
struct BackupUpdateNoteCount
{
    std::size_t tracks = 0;
    std::size_t playlists = 0;
    std::size_t libraries = 0;
    // And some of which it is not known how many they are.
    bool more = false;
};

struct BackupUpdateOverview
{
    std::vector<BackupUpdateGroup> groups;  // none without a row
    std::vector<BackupUpdateNote> notCompared;
    BackupUpdateNoteCount notComparedCount;
    // Whether the backup stick knows what both had after the last update.
    bool hasNote = false;
    // It has a note that is not used, and why; empty otherwise.
    std::string noteTrouble;

    // The two are alike in all that could be compared. `notCompared` has
    // what could not.
    bool nothingToDo() const { return groups.empty(); }
};

BackupUpdateOverview backupUpdateOverview(const SticksCompared &compared);

}  // namespace seabass::gui
