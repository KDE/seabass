// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <system_error>

#include "infrastructure/stick_backup/posix_archive_file.hpp"

namespace seabass::infrastructure
{

// Writes one new file of a stick from its first byte to its last, as a
// restore, a clone and an import do for thousands of them: the one place
// that knows how a stick wants that done.
//
//   - A large file is sent on to the stick every SettleBytes, at the stick's
//     pace (PosixArchiveFile::settle()): held back by the cache and sent at
//     once it took twice as long on a FAT32 stick, with a bar that stood
//     still. A file below that is never sent on by itself: on macOS that is
//     an fsync(), and there are thousands of small ones.
//   - The close comes later, on another thread (closeLater()): on a FAT stick
//     mounted with "flush" each close waits a tenth of a second.
//
// It flushes nothing by itself: whoever writes the files flushes them
// together, with a LateCloses that names those whose close failed. Not for
// a database and its logs, nor for a file that must be whole at its name after a pull:
// those go through the durable writes.
class StickFileWriter
{
public:
    static constexpr std::uint64_t SettleBytes = std::uint64_t{1} << 20;

    // Opens `file` for writing, made if missing and emptied if not. Every
    // call here throws what PosixArchiveFile throws when the stick refuses.
    // `name` is the one the file ends up with, when `file` is a temporary
    // one renamed afterwards: closeLater() closes a database at once by it.
    StickFileWriter(const std::filesystem::path &file, std::string name);
    // Without finish() the file is closed here and now, so that it can be
    // taken away.
    ~StickFileWriter() = default;
    StickFileWriter(const StickFileWriter &) = delete;
    StickFileWriter &operator=(const StickFileWriter &) = delete;

    void append(std::span<const std::byte> bytes);
    // Everything so far on the medium before this returns, for a file that
    // no flush of several files follows.
    void barrier() { m_file->barrier(); }
    // Everything is written: hands the file over to be closed. It can be
    // read, renamed and given its time right after. On Windows, where an
    // open file cannot be renamed, it is closed on return.
    void finish();

private:
    std::unique_ptr<stick_backup::PosixArchiveFile> m_file;
    std::string m_name;
    std::string m_firstBytes;  // what closeLater() is told the file starts with
    std::uint64_t m_sinceSettled = 0;
};

// Whether `temp` still is the file a StickFileWriter wrote there with `size`
// bytes: by its kind and size, as the id of a file on a FAT stick can change
// on Linux while nobody touches it. False with an `error` where it could not
// be looked at, no_such_file_or_directory where nothing is there.
bool isStillAsWritten(const std::filesystem::path &temp, std::uint64_t size, std::error_code &error);

enum class WrittenFilePlaced
{
    Yes,
    NotOurs,  // something else is at the temporary name: nothing was renamed
    Gone,     // nothing is there, as on a stick that was pulled; `error` says so
    Refused,  // the look or the rename failed, `error` says why: a stick that
              // was pulled can give this too, with an error of its own
};

// Gives `temp`, which a StickFileWriter wrote with `size` bytes, its name,
// over a file that is there. Asks isStillAsWritten() right before the
// rename: Windows renames a folder over a file, and every system renames one
// to a free name, so the name would hold an empty folder.
WrittenFilePlaced placeWrittenFile(const std::filesystem::path &temp, const std::filesystem::path &name,
                                   std::uint64_t size, std::error_code &error);

// For tests only: called with `temp` before isStillAsWritten() looks at it.
inline std::function<void(const std::filesystem::path &)> beforePlacingWrittenFileForTesting;

}  // namespace seabass::infrastructure
