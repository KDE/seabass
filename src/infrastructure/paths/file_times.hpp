// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <system_error>

namespace seabass::infrastructure
{

// A file's modification time, as fine as the filesystem keeps it, for
// every "has it changed since" question.
//
// std::filesystem::last_write_time() is that everywhere but in one build:
// libstdc++ on Windows (the MinGW build) stats through _wstat and gives
// whole seconds, while NTFS keeps 100 ns (FAT, and exFAT under Windows,
// 2 s). So there a file rewritten within the same second, at the same
// size, read as unchanged: a stick database's read copy was kept after a save
// changed the database, and the next read saw the row as it was before
// (#218, measured: four writes 120 ms apart, one time). Under libstdc++
// on Windows the time comes from Windows' own FILETIME instead, through a
// link to what it names, as last_write_time() goes. Everywhere else these
// are last_write_time() itself, byte for byte, errors included.
std::filesystem::file_time_type lastWriteTime(const std::filesystem::path &file, std::error_code &ec);
std::filesystem::file_time_type lastWriteTime(const std::filesystem::path &file);

// Sets it, as fine as lastWriteTime() reads it: last_write_time(file,
// time) under libstdc++ on Windows sets whole seconds and cannot set a
// folder's at all ("Permission denied"). Through a link to what it names.
void setLastWriteTime(const std::filesystem::path &file, std::filesystem::file_time_type time, std::error_code &ec);
void setLastWriteTime(const std::filesystem::path &file, std::filesystem::file_time_type time);

// Whether another write to a file last written at `modified` could leave
// that very time (#492), so that only its content tells: FAT, and exFAT
// under Windows, keep times in steps of two seconds, HFS+ of one. That is a
// time of a whole second the clock is not yet well past, and any time ahead
// of the clock: Windows rounds up, and a stick's local time is an hour
// ahead after a change of zone or summer time. A time in finer steps, or an
// older one, changes with every write from now on.
bool timeMayHideAWrite(std::filesystem::file_time_type modified);
// Whether `modified` is so far ahead of the clock that a write now gets
// another time (#517): by more than the two steps above.
bool timeIsWellAhead(std::filesystem::file_time_type modified);

// Tests: the time lastWriteTime() answers for a file instead of `real`, and
// the clock the two above go by. Set before any thread reads.
struct FileTimeHooks
{
    std::function<std::filesystem::file_time_type(const std::filesystem::path &file, std::filesystem::file_time_type real)> time;
    std::function<std::filesystem::file_time_type()> clock;
};
FileTimeHooks &fileTimeHooksForTesting();

}  // namespace seabass::infrastructure
