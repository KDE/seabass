// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "domain/engine_update_planning.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"

// The tracks the DJ deleted from the stick in Seabass: the companion's d
// lines (rekordbox_baseline_more_file.hpp). rekordbox still has them, so
// its next export puts them back, and Sync after rekordbox Export then
// says so instead of offering each to Engine as a new track.
namespace seabass::infrastructure::local
{

// What the companion's d lines say. A line without a date, artist, title,
// length and path is left out (and stays in the file).
std::vector<domain::DeletedTrack> deletedTracks(const BaselineMoreReading &reading);
// The same, read from the stick; none from a companion that does not read.
std::vector<domain::DeletedTrack> deletedTracks(const std::filesystem::path &stickRoot);

// Whether `a` and `b`, two stick-relative paths, are one file's by their
// letters: not when they differ in how an accent is written (#473).
bool sameDeletedFile(const std::string &a, const std::string &b);

// Notes `tracks` as deleted, each in place of an earlier note of the same
// file. The other lines stay. `beforeWrite` and `error` as for
// writeRekordboxBaselineMoreKind(): false, and nothing written, when the
// companion cannot be read or is a newer Seabass's.
bool noteTracksDeleted(const std::filesystem::path &stickRoot, const std::vector<domain::DeletedTrack> &tracks,
                       const std::function<void(const std::string &)> &beforeWrite, std::string *error);

// The track at `stickRelativePath` is on the stick again because the DJ
// wants it there: its note goes. True without a write when there is none.
bool forgetTrackDeleted(const std::filesystem::path &stickRoot, const std::string &stickRelativePath,
                        const std::function<void(const std::string &)> &beforeWrite, std::string *error);

}  // namespace seabass::infrastructure::local
