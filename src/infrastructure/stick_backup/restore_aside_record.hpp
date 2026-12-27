// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "infrastructure/hashing/sha256.hpp"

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

// The backup's question, the careful one for it: whether the record beside
// `aside` is whole, not kept in doubt, and names another main file than
// `main`, by size or by SHA-256. The time is left out, as FAT and exFAT times move by whole
// hours between systems. A record that is missing, empty, cut short or
// unreadable, or a main file that cannot be read, names no other file.
bool asideRecordNamesAnotherFile(const std::filesystem::path &main, const std::filesystem::path &aside);

// The last line of the record of a log a restore kept aside in doubt: its
// database could not be placed, and another program may have written the
// one there since, or took the log's name (#511). The record still names
// the database the log was moved from, so the log goes back beside that one
// only; but a database it no longer names is not taken for one a restore
// replaced (asideRecordNamesAnotherFile()): it may lack the log.
inline constexpr std::string_view AsideKeptInDoubtLine = "kept-in-doubt\n";

// `record` with that line, once.
std::string withKeptInDoubtLine(const std::string &record);

// Whether the record beside `aside` has that line.
bool asideKeptInDoubt(const std::filesystem::path &aside);

// How `main` compares with the record beside `aside`, cheapest first: size
// and time, and only when both are the same the SHA-256 of all of it.
enum class AsideRecordAnswer
{
    Same,              // `main` is the file the record names
    Changed,           // another size, time or content
    MainUnreadable,    // `main` could not be looked at or read
    RecordUnreadable,  // no record, or one that is not whole
    RecordEmpty,       // the restore could not read `main` when it moved the log
};
AsideRecordAnswer compareWithAsideRecord(const std::filesystem::path &main, const std::filesystem::path &aside);

// The SHA-256 of `path`'s content, read whole: nothing when it cannot be
// read, or gives another number of bytes than `size`.
std::optional<hashing::Sha256Digest> contentHashOf(const std::filesystem::path &path, std::uintmax_t size);

// For tests only: mainFileRecord() and contentHashOf() read no content of a file this answers
// true for, as of one another program holds open with no sharing; its size
// and time can still be looked at. {} takes it away again.
void setMainFileRecordReadFailsForTests(std::function<bool(const std::filesystem::path &)> fails);

}  // namespace seabass::infrastructure::stick_backup
