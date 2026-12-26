// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>

#include "infrastructure/stick_backup/archive_file.hpp"

namespace seabass::infrastructure::stick_backup
{

// ArchiveFile over a real file. "Posix" in the name is the primary
// implementation; the Win32 branch (CreateFileW/ReadFile/WriteFile/
// FlushFileBuffers) lives in the same translation unit under _WIN32 so
// the MinGW cross-build keeps working.
//
// Not movable or copyable -- hold it in a std::unique_ptr. size() is
// tracked in memory after the initial fstat; nothing else is expected to
// write the file while it is open (the journal + StickWriteLock-style
// exclusivity is the caller's business).
class PosixArchiveFile final : public ArchiveFile
{
public:
    enum class OpenMode
    {
        ReadOnly,   // must exist
        ReadWrite,  // created if missing, never truncated on open
        // Must exist; opened for writing and never created or truncated,
        // its permissions left as they are. For flushing a file that was
        // written by someone else: a missing file is an error here, not a
        // new empty one.
        ReadWriteExisting,
    };

    PosixArchiveFile(const std::filesystem::path &path, OpenMode mode);
    ~PosixArchiveFile() override;

    PosixArchiveFile(const PosixArchiveFile &) = delete;
    PosixArchiveFile &operator=(const PosixArchiveFile &) = delete;

    const std::filesystem::path &path() const { return m_path; }

    std::uint64_t size() const override { return m_size; }
    void append(std::span<const std::byte> bytes) override;
    void readAt(std::uint64_t offset, std::span<std::byte> out) const override;
    void truncate(std::uint64_t newSize) override;
    void barrier() override;
    // Sends what was appended so far on its way to the medium, and waits
    // for what the call before sent: no durability (that is barrier()'s),
    // only pace. A copy onto a USB stick lands in the page cache at memory
    // speed, and the barrier at its end then waits for all of it at the
    // stick's speed, a minute for a few hundred MB, with a bar that says
    // the copy is done standing still. Called every few MB, it keeps the
    // copy at most two calls ahead of the stick, so a bar ticked after it
    // moves at the stick's pace and the barrier has little left to wait
    // for. Throws ArchiveIoError when the medium refuses the write. On
    // Linux by sync_file_range(), on macOS by fsync(); on Windows it does
    // nothing (Windows writes to a removable drive through, by its default
    // policy).
    void settle();

#if !defined(_WIN32)
    // Lets go of the descriptor without closing it, for a caller that
    // closes it somewhere else (closeLater() in durable_file_write.hpp).
    // The object holds nothing afterwards; any further call on it throws.
    int releaseFd();
#endif

private:
    std::filesystem::path m_path;
    OpenMode m_mode;
    std::uint64_t m_size = 0;
    // settle(): up to where the medium has the bytes, and up to where
    // they were sent on their way.
    std::uint64_t m_settled = 0;
    std::uint64_t m_sent = 0;
#if defined(_WIN32)
    void *m_handle = nullptr;  // HANDLE, kept as void* so <windows.h> stays out of this header
#else
    int m_fd = -1;
#endif
};

// Told the offset up to which settle() has waited for the medium, each
// time it waited; for tests that check a copy is put on the medium as it
// goes and not only at the end.
std::function<void(std::uint64_t settledTo)> &archiveSettledHookForTesting();
// For tests: an errno settle() fails with, as a stick that refuses the
// write would make it; 0 for none.
std::function<int()> &archiveSettleFailsForTesting();
// Told the file each time a barrier() on it has returned from the medium;
// for tests that check a rewritten archive is there before it takes the
// old one's place.
std::function<void(const std::filesystem::path &file)> &archiveBarrierHookForTesting();

}  // namespace seabass::infrastructure::stick_backup
