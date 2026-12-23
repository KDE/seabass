// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "infrastructure/paths/presence.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_file.hpp"

namespace seabass::infrastructure::stick_backup
{

// What an incremental update writes down before it appends its first
// byte: how long the archive was, and where its end-of-central-directory
// record sat. With those two numbers an interrupted update can always be
// undone by truncation, and a finished one can be recognised.
struct JournalRecord
{
    std::uint64_t preLength = 0;      // 0 = there was no archive yet (first backup)
    std::uint64_t preEocdOffset = 0;  // meaningful only when preLength > 0
};

struct JournalState
{
    enum class Kind
    {
        Absent,   // empty file: no update in flight
        Valid,    // a record, CRC intact
        Corrupt,  // bytes present but not a valid record: the journal itself was
                  // being written when the crash hit, i.e. before any append
    };
    Kind kind = Kind::Absent;
    JournalRecord record;
};

// The journal lives in its own small file next to the archive
// (`<archive>.journal`) and is accessed through ArchiveFile so the
// fault-injection tests can crash it in memory together with the
// archive. On disk it is 24 bytes: "SBJ1", preLength, preEocdOffset,
// CRC32 of the preceding 20.
namespace journal
{

// `<archive>.journal`, next to the archive on the same volume.
inline std::filesystem::path journalPathFor(const std::filesystem::path &archivePath)
{
    std::filesystem::path path = archivePath;
    path += ".journal";
    return path;
}

// `<archive>.lock`, next to the archive on the same volume -- what
// infrastructure::backup::StickWriteLock takes to serialize BackupStick,
// RestoreStickBackup and CompactStickBackup against each other on this
// one archive, across threads, processes and the CLI/GUI boundary alike.
inline std::filesystem::path lockPathFor(const std::filesystem::path &archivePath)
{
    std::filesystem::path path = archivePath;
    path += ".lock";
    return path;
}

// Appends the record and issues a barrier. The file must be empty.
void write(ArchiveFile &journalFile, const JournalRecord &record);

JournalState read(const ArchiveFile &journalFile);

// Truncates to empty and issues a barrier.
void clear(ArchiveFile &journalFile);

// `<archive>.damaged`: the names of the entries of a first backup that was
// kept over damaged bytes (recoverOnOpen), one per line, until a backup
// that read them from the stick again has been committed. It outlives the
// journal on purpose: a mending run that is cancelled or crashes leaves
// the backup as it was, and the next run still has to know.
inline std::filesystem::path damagedListPathFor(const std::filesystem::path &archivePath)
{
    std::filesystem::path path = archivePath;
    path += ".damaged";
    return path;
}

// nullopt: the list is there and could not be read, which is not an empty
// one.
inline std::optional<std::vector<std::string>> readDamagedList(const std::filesystem::path &archivePath)
{
    std::vector<std::string> names;
    const std::filesystem::path path = damagedListPathFor(archivePath);
    if (infrastructure::lookAt(path).notThere()) {
        return names;
    }
    const std::optional<std::string> bytes = infrastructure::readWholeFile(path);
    if (!bytes) {
        return std::nullopt;
    }
    std::istringstream in(*bytes);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty()) {
            names.push_back(line);
        }
    }
    return names;
}

// An empty list removes the file. Written the way the project writes a
// file that must still be there after a crash (durable and atomic).
// False: it could not be written, and the caller says so; the list is
// what lets the next backup know which files to read again.
inline bool writeDamagedList(const std::filesystem::path &archivePath, const std::vector<std::string> &names)
{
    const std::filesystem::path path = damagedListPathFor(archivePath);
    std::error_code ec;
    if (names.empty()) {
        std::filesystem::remove(path, ec);
        return true;
    }
    std::string text;
    for (const std::string &name : names) {
        if (name.find('\n') == std::string::npos) {
            text += name;
            text += '\n';
        }
    }
    return infrastructure::writeFileDurablyAtomic(pathToUtf8(path), text);
}

}  // namespace journal

}  // namespace seabass::infrastructure::stick_backup
