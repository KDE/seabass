// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <string>

namespace seabass::infrastructure::local
{

// One mark in the side store: the playlist row Seabass made as a folder,
// named by the pair an Engine entity is known by (the library's
// Information.uuid and the row's id) -- a rename and a move keep the row's
// id -- plus the row's title and parentListId as the save left them. The
// title and parent are what make the mark safe against a reused id: a row
// that took the id over later (an Undo or a restored backup went back
// past the row, and SQLite handed the id to a new playlist) does not
// match them, so it is not read as a folder (#360 review, MUST 1).
struct EngineFolderMark
{
    std::string libraryUuid;   // Information.uuid of the library
    std::int64_t playlistId = 0;
    std::int64_t parentListId = 0;
    std::string title;         // the row's title as the save left it

    // The entity UUID spelling: "<libraryUuid>:<playlistId>".
    std::string entityUuid() const;
    bool operator<(const EngineFolderMark &o) const;
    bool operator==(const EngineFolderMark &o) const;
};

// The playlist entity UUID of an Engine playlist row: the library's
// Information.uuid and the row's id, the pair an Engine entity is known
// by (as a track's is its (databaseUuid, id)). A rename and a move keep
// the row's id, so the mark survives both (#360).
std::string enginePlaylistEntityUuid(const std::string &libraryUuid, std::int64_t playlistId);

// <stick>/Seabass/engine-folders/<library-uuid>.tsv (one store per
// Engine library, paths::stickEngineFolderMarksDir): a header line with
// the format version, then one mark per line. Never the Engine
// database: the player must not be told anything, and the mark is
// Seabass's own.
std::filesystem::path engineFolderMarksFile(const std::filesystem::path &stickRoot, const std::string &libraryUuid);

// Why the store cannot be read: the file is there but cannot be read,
// is not in the format this build writes, or is a newer version than this
// build reads. "No file" is not an error: it is an empty set.
class EngineFolderMarksError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// The marks of one library. Empty when there is no file. Throws
// EngineFolderMarksError when the file is there but cannot be read, is
// garbage, or is a newer version: a reader that swallowed that would treat
// a store it could not read as empty, and the next save would overwrite
// it with only the new marks (#360 review, SHOULD 4).
std::set<EngineFolderMark> readEngineFolderMarks(const std::filesystem::path &stickRoot, const std::string &libraryUuid);

// The marks of one library, empty when the store cannot be read as well:
// for the read paths (a scan, a listing), which never write and must not
// fail over a side file. A save reads through readEngineFolderMarks and
// lets the error stop it.
std::set<EngineFolderMark> readEngineFolderMarksOrEmpty(const std::filesystem::path &stickRoot, const std::string &libraryUuid);

// Writes `marks` whole, atomically (a partial name in the same folder
// renamed over, so a crash leaves the old file), and removes the file
// when `marks` is empty (fsync'ing the folder after, so the removal
// itself survives a pull). False when it could not be written (a
// read-only stick says so); the caller's copy of the marks stands either
// way. `whenOpen`: Wait beside a save, Fail on a read path, which never
// waits.
bool writeEngineFolderMarks(const std::filesystem::path &stickRoot, const std::string &libraryUuid,
                            const std::set<EngineFolderMark> &marks, bool waitWhenOpen = true);

}  // namespace seabass::infrastructure::local
