// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <string>

namespace seabass::infrastructure::stick_backup
{

// A restore moves a database's old -wal or -journal aside before it puts the
// restored main file in place (RestoreAsideSuffix), and writes beside it what
// that main file was (RestoreAsideMainSuffix). Both a restore and a backup
// read the record: the restore to put a log back only beside the database it
// belongs to, the backup to know a database that stands without its log
// because a restore stopped (#481).

// The record kept beside a -wal or -journal moved aside (`aside`).
std::filesystem::path asideRecordPath(const std::filesystem::path &aside);

// What a main file is, as far as its log is concerned: size, mtime and the
// SHA-256 of the whole file. Empty when it cannot be read.
std::string mainFileRecord(const std::filesystem::path &main);

// Whether `aside` has its record and `main` is still the file it names.
bool mainMatchesAsideRecord(const std::filesystem::path &main, const std::filesystem::path &aside);

}  // namespace seabass::infrastructure::stick_backup
