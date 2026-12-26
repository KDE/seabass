// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace seabass::infrastructure::backup
{

// The room a save asks of the stick before it writes, for the app
// (SaveContext) and seabass-cli alike.

// A file a save writes: named once for each change that writes it.
struct FileToWrite
{
    std::string file;
    bool created = false;  // it may not be there yet
    std::uint64_t adds = 0;  // bytes it takes on beyond what its kind of file is given (images)
};

// What the stick has to have free before a save writes `toWrite`, so that all
// of it can be put back (#470).
//
// A database can be written in place, which needs room only for its
// journal, but it is put back whole: a copy beside it, then a rename.
// Without this a full stick took the first writes, refused a later one
// and then had no room to take the first back. In that figure:
// - the largest file once, for that copy: they go back one at a time;
// - the largest database once more for what the save adds before that: a
//   -wal or -journal, new pages, a file the change writes beside the old
//   one. A save large enough to fill more goes through a scratch copy,
//   which asks for the same two (hasRoomForWholeFileReplace()). For
//   OneLibrary at least 4.2 MiB, however small it is: its -wal takes the
//   pages of every commit until SQLite folds it;
// - the clusters the files grow by for good (ClusterGrowth), by what a
//   save can add to each kind of file (sizeAfterSave()) and what a change
//   says it adds beyond that (FileToWrite::adds). They are still
//   taken when the putting back begins. A -wal or -journal that is there
//   counts whole: the save removes it, and it goes back too.
//   FilesystemBackupStore::restoreSpaceNeeded() counts clusters the same
//   way, from the sizes in the backup;
// - 1 MiB for the log, the note of the save, its folders and an
//   addition to its backup: small files, of up to 128 KiB a cluster.
// Not in it: the backup, which is on the stick by then, room the save
// itself makes, and new audio files, which an import counts itself.
//
// 0 without a database among them: any other file is replaced as it is
// put back, so one that could be written can go back, and a save that
// only deletes files is how a full stick gets room.
std::uint64_t roomToPutBack(const std::vector<FileToWrite> &toWrite);

// That and a copy of the files at their own size: a backup still to be made,
// or, with that made, the copy an undo later keeps of what it replaces.
std::uint64_t roomToSave(const std::vector<FileToWrite> &toWrite);

// Beside the copy of a file backed up later: for the log, the backup's own
// files and clusters.
inline constexpr std::uint64_t LateBackupReserve = 1024 * 1024;

// The size of the backup of `files`, before it is made: as they are, though
// they are packed. Of one that is not there, nothing.
std::uint64_t bytesOf(const std::vector<std::string> &files);

// The -wal / -journal beside a SQLite database that are there, empty ones
// too: they are backed up with it.
std::vector<std::string> walSidecarsOf(const std::string &file);

// The room a save needs and the room there is. Rounded away from each
// other, so the two never read the same.
std::string roomNeededSentence(std::uint64_t needed, std::uint64_t free);

// The refusal of a save the stick has no room for. `again`: what to do then.
// `unchanged`: what it says was not changed, when that is not everything.
std::string shortOfRoomMessage(std::uint64_t needed, std::uint64_t free, const std::string &again = "save again",
                               const std::string &unchanged = "Nothing was changed");

}  // namespace seabass::infrastructure::backup
