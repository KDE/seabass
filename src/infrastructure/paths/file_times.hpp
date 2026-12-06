// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <system_error>

namespace seabass::infrastructure
{

// A file's modification time, as fine as the filesystem keeps it, for
// every "has it changed since" question.
//
// std::filesystem::last_write_time() is that everywhere but in one build:
// libstdc++ on Windows (the MinGW build) stats through _wstat and gives
// whole seconds, while NTFS, exFAT and FAT keep 100 ns, 10 ms and 2 s. So
// there a file rewritten within the same second, at the same size, read
// as unchanged: a stick database's read copy was kept after a save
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

}  // namespace seabass::infrastructure
