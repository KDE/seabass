// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "application/ports/cancellation_token.hpp"

namespace seabass::infrastructure::stick_backup
{

struct TreeEntry
{
    std::string relativePath;  // forward slashes, no leading or trailing slash
    bool isDirectory = false;
    std::uint64_t size = 0;
    std::int64_t mtimeUnix = 0;
};

struct TreeWalk
{
    std::vector<TreeEntry> entries;    // sorted by relativePath, so a parent precedes its children
    std::vector<std::string> skipped;  // "<path>: <reason>" -- symlinks, unreadable entries
    std::uint64_t totalFileBytes = 0;
    bool cancelled = false;
    // Set when the stick itself could not be read: its root would not open,
    // or was gone once the walk was over. `entries` then says nothing about
    // what is on the stick.
    std::string rootError;
    // The root did not list to the end: `entries` is on the stick, and
    // nothing is known about the rest.
    bool rootListedInPart = false;
    // Where the walk could not look, so a path missing from `entries` there
    // is not known to be gone: "Contents/Album/" for what is below a folder,
    // "Contents/a.mp3" for that entry and what is below it.
    std::vector<std::string> unreadable;
    // Whether `relativePath` is in one of those places.
    bool couldNotLookAt(std::string_view relativePath) const;
};

// Names that are never part of a stick's library and are often not even
// readable: OS metadata directories at the root, SQLite's regenerable
// -shm files anywhere, and Seabass's own write lock.
bool isExcludedFromBackup(std::string_view relativePath, bool isDirectory);

// Whether not being able to read `place` (a TreeWalk::unreadable entry) takes
// nothing from a backup: what no backup takes, and the system's own folders
// that a healthy stick may not let anyone read.
bool isUnreadableOnAHealthyStick(std::string_view place);

// One stat-only pass over the stick: what is there, how big, when last
// written. Never opens a file. Symlinks are skipped and reported (a
// backup stores files, never links); errors on individual entries are
// reported and skipped rather than aborting the walk (a stick pulled
// mid-walk or a permission-denied entry should not take the whole run
// down). Checks `cancel` periodically.
//
// An entry that is gone by the time it is looked at is gone; one that
// cannot be looked at for any other reason is in TreeWalk::unreadable.
TreeWalk walkStickTree(const std::filesystem::path &root, application::CancellationToken cancel);

// Whether the stick's root can be listed. Unlike DirectoryReader, which
// takes a folder without read permission for an empty one.
bool stickRootReadable(const std::filesystem::path &root, std::error_code &ec);

// Test seam, unset in the app: an error to meet at this point of the walk,
// where a real folder cannot be made to fail on every system. Called with
// "" for the root.
enum class WalkStep { Open, List, Look };
extern std::function<std::error_code(WalkStep step, const std::string &relativePath)> walkErrorForTesting;

// Unix seconds from a std::filesystem timestamp, truncated toward zero.
std::int64_t toUnixSeconds(std::filesystem::file_time_type time);
std::filesystem::file_time_type fromUnixSeconds(std::int64_t seconds);

// A path as an archive entry name or a manifest key: UTF-8 with forward
// slashes on every platform, so a key written on Windows matches one
// read on a Mac. This is the one definition of that spelling; every
// archive entry and every manifest key goes through it. It is
// deliberately not called pathToUtf8: that name, tree-wide, means the
// native form (src/infrastructure/paths/utf8_path.hpp), and a same-named
// function that answered with slashes would hide it inside this
// namespace. The way back is seabass::pathFromUtf8, which reads either
// separator.
std::string archiveNameOf(const std::filesystem::path &path);

}  // namespace seabass::infrastructure::stick_backup
