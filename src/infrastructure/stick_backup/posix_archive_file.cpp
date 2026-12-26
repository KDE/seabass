// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/posix_archive_file.hpp"

#include <cerrno>
#include <algorithm>
#include <cstring>
#include <string>

#include "infrastructure/paths/utf8_path.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace seabass::infrastructure::stick_backup
{

namespace
{

[[noreturn]] void throwIo(const std::string &what, const std::filesystem::path &path)
{
#if defined(_WIN32)
    const DWORD code = GetLastError();
    const std::string message = what + " " + seabass::pathToUtf8(path) + " (error " + std::to_string(code) + ")";
    if (code == ERROR_DISK_FULL || code == ERROR_HANDLE_DISK_FULL) {
        throw ArchiveDiskFullError(message);
    }
    throw ArchiveIoError(message);
#else
    if (errno == ENOSPC || errno == EDQUOT) {
        throw ArchiveDiskFullError(what + " " + seabass::pathToUtf8(path) + ": " + std::strerror(errno));
    }
    throw ArchiveIoError(what + " " + seabass::pathToUtf8(path) + ": " + std::strerror(errno));
#endif
}

}  // namespace

#if defined(_WIN32)

PosixArchiveFile::PosixArchiveFile(const std::filesystem::path &path, OpenMode mode) : m_path(path), m_mode(mode)
{
    DWORD access = mode == OpenMode::ReadOnly ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
    DWORD disposition = mode == OpenMode::ReadWrite ? OPEN_ALWAYS : OPEN_EXISTING;
    // Share mode has to emulate POSIX open() semantics, which is what
    // every caller of this class was written against -- a POSIX fd puts
    // no restriction on anyone else opening, writing, or unlinking the
    // same file, whereas CreateFileW's default (0) excludes all of that
    // and FILE_SHARE_READ alone still excludes writers and deleters.
    // Each omission caused a real, separate Windows-only failure:
    //
    //   - without FILE_SHARE_WRITE, a second open for writing fails with
    //     ERROR_SHARING_VIOLATION (32). BackupStick's cancel/keep/resume
    //     path hit this and threw ArchiveIoError.
    //   - without FILE_SHARE_DELETE, fs::remove() on a still-open handle
    //     silently fails. RestoreStickBackup removes its .seabass-restore-tmp
    //     file from inside the scope that still holds it open (see
    //     writeEntry()'s checksum-mismatch branch, which discards the
    //     error code), so a damaged entry left its temp file behind
    //     instead of cleaning up.
    HANDLE h = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throwIo("could not open", path);
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size)) {
        CloseHandle(h);
        throwIo("could not stat", path);
    }
    m_handle = h;
    m_size = static_cast<std::uint64_t>(size.QuadPart);
}

PosixArchiveFile::~PosixArchiveFile()
{
    if (m_handle != nullptr) {
        CloseHandle(static_cast<HANDLE>(m_handle));
    }
}

void PosixArchiveFile::append(std::span<const std::byte> bytes)
{
    if (m_mode == OpenMode::ReadOnly) {
        throw ArchiveIoError("append on read-only archive " + seabass::pathToUtf8(m_path));
    }
    // Same guard as the POSIX build below: never write into a hole. If
    // something shortened the file behind us, a write at the length we
    // remember lands past the real end, NTFS zero-fills the gap, and the
    // archive keeps its expected length with nothing inside.
    LARGE_INTEGER current{};
    if (!GetFileSizeEx(static_cast<HANDLE>(m_handle), &current)) {
        throwIo("could not stat", m_path);
    }
    if (static_cast<std::uint64_t>(current.QuadPart) < m_size) {
        throw ArchiveIoError("archive " + seabass::pathToUtf8(m_path) + " shrank underneath us: expected at least "
                             + std::to_string(m_size) + " bytes, found " + std::to_string(current.QuadPart)
                             + " (something else wrote to it while a backup was running)");
    }
    const char *p = reinterpret_cast<const char *>(bytes.data());
    std::size_t remaining = bytes.size();
    std::uint64_t offset = m_size;
    while (remaining > 0) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(offset & 0xffffffffu);
        ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 1u << 30));
        DWORD written = 0;
        if (!WriteFile(static_cast<HANDLE>(m_handle), p, chunk, &written, &ov) || written == 0) {
            throwIo("write failed on", m_path);
        }
        p += written;
        remaining -= written;
        offset += written;
    }
    m_size = offset;
}

void PosixArchiveFile::readAt(std::uint64_t offset, std::span<std::byte> out) const
{
    if (offset + out.size() > m_size) {
        throw ArchiveIoError("read past end of " + seabass::pathToUtf8(m_path));
    }
    char *p = reinterpret_cast<char *>(out.data());
    std::size_t remaining = out.size();
    while (remaining > 0) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(offset & 0xffffffffu);
        ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 1u << 30));
        DWORD got = 0;
        if (!ReadFile(static_cast<HANDLE>(m_handle), p, chunk, &got, &ov) || got == 0) {
            throwIo("short read on", m_path);
        }
        p += got;
        remaining -= got;
        offset += got;
    }
}

void PosixArchiveFile::truncate(std::uint64_t newSize)
{
    if (m_mode == OpenMode::ReadOnly) {
        throw ArchiveIoError("truncate on read-only archive " + seabass::pathToUtf8(m_path));
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(newSize);
    if (!SetFilePointerEx(static_cast<HANDLE>(m_handle), pos, nullptr, FILE_BEGIN)
        || !SetEndOfFile(static_cast<HANDLE>(m_handle))) {
        throwIo("truncate failed on", m_path);
    }
    m_size = newSize;
}

void PosixArchiveFile::barrier()
{
    if (m_mode == OpenMode::ReadOnly) {
        return;
    }
    if (!FlushFileBuffers(static_cast<HANDLE>(m_handle))) {
        throwIo("FlushFileBuffers failed on", m_path);
    }
    if (const auto &hook = archiveBarrierHookForTesting()) {
        hook(m_path);
    }
}

void PosixArchiveFile::settle()
{
    if (m_mode == OpenMode::ReadOnly) {
        return;
    }
    if (const auto &fails = archiveSettleFailsForTesting()) {
        if (const int error = fails()) {
            errno = error;
            throwIo("write failed on", m_path);
        }
    }
}

#else

PosixArchiveFile::PosixArchiveFile(const std::filesystem::path &path, OpenMode mode) : m_path(path), m_mode(mode)
{
    int flags = mode == OpenMode::ReadOnly ? O_RDONLY : (mode == OpenMode::ReadWrite ? (O_RDWR | O_CREAT) : O_RDWR);
#if defined(O_CLOEXEC)
    flags |= O_CLOEXEC;
#endif
    int fd = ::open(path.c_str(), flags, 0755);
    if (fd < 0) {
        throwIo("could not open", path);
    }
    // Asked for explicitly, because the mode above is only a REQUEST:
    // open() masks it with the process umask, so a umask of 077 would
    // land 0700 and the archive would be unreadable to anyone but this
    // user. fchmod is not masked.
    //
    // Only when we may write. Opening an archive read-only must not
    // re-permission it: the release rig deliberately holds its reference
    // archive at 444 for the length of a round so that nothing can damage
    // the one artifact a round must not touch, and restoring FROM that
    // archive opens it read-only. Changing its mode from under the rig
    // would quietly remove that protection.
    //
    // Best-effort, and deliberately not an error. A backup can be written
    // to the stick itself, and FAT and exFAT have no POSIX modes at all,
    // so this fails there by nature. A backup that copied every byte must
    // not be failed over the permission bits of the file holding it.
    if (mode == OpenMode::ReadWrite) {
        ::fchmod(fd, 0755);
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        throwIo("could not stat", path);
    }
    m_fd = fd;
    m_size = static_cast<std::uint64_t>(st.st_size);
}

PosixArchiveFile::~PosixArchiveFile()
{
    if (m_fd >= 0) {
        ::close(m_fd);
    }
}

int PosixArchiveFile::releaseFd()
{
    const int fd = m_fd;
    m_fd = -1;
    return fd;
}

void PosixArchiveFile::append(std::span<const std::byte> bytes)
{
    if (m_mode == OpenMode::ReadOnly) {
        throw ArchiveIoError("append on read-only archive " + seabass::pathToUtf8(m_path));
    }
    // Appending means writing at the length we believe the file has. If
    // something else shortened it behind our back, that write lands past
    // the real end and the kernel fills the gap with a hole of zeros --
    // producing a file of exactly the expected length containing nothing.
    // A 12 GB backup was lost that way (a listing pass recovered a
    // journal mid-write and truncated the archive). Never write into a
    // hole: stop, and let the caller report it.
    struct stat before{};
    if (::fstat(m_fd, &before) != 0) {
        throwIo("could not stat", m_path);
    }
    if (static_cast<std::uint64_t>(before.st_size) < m_size) {
        throw ArchiveIoError("archive " + seabass::pathToUtf8(m_path) + " shrank underneath us: expected at least "
                             + std::to_string(m_size) + " bytes, found " + std::to_string(before.st_size)
                             + " (something else wrote to it while a backup was running)");
    }
    const char *p = reinterpret_cast<const char *>(bytes.data());
    std::size_t remaining = bytes.size();
    std::uint64_t offset = m_size;
    while (remaining > 0) {
        ssize_t n = ::pwrite(m_fd, p, remaining, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            throwIo("write failed on", m_path);
        }
        p += n;
        remaining -= static_cast<std::size_t>(n);
        offset += static_cast<std::uint64_t>(n);
    }
    m_size = offset;
}

void PosixArchiveFile::readAt(std::uint64_t offset, std::span<std::byte> out) const
{
    if (offset + out.size() > m_size) {
        throw ArchiveIoError("read past end of " + seabass::pathToUtf8(m_path));
    }
    char *p = reinterpret_cast<char *>(out.data());
    std::size_t remaining = out.size();
    while (remaining > 0) {
        ssize_t n = ::pread(m_fd, p, remaining, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            throwIo("short read on", m_path);
        }
        p += n;
        remaining -= static_cast<std::size_t>(n);
        offset += static_cast<std::uint64_t>(n);
    }
}

void PosixArchiveFile::truncate(std::uint64_t newSize)
{
    if (m_mode == OpenMode::ReadOnly) {
        throw ArchiveIoError("truncate on read-only archive " + seabass::pathToUtf8(m_path));
    }
    if (::ftruncate(m_fd, static_cast<off_t>(newSize)) != 0) {
        throwIo("truncate failed on", m_path);
    }
    m_size = newSize;
}

void PosixArchiveFile::barrier()
{
    if (m_mode == OpenMode::ReadOnly) {
        return;
    }
#if defined(__APPLE__)
    // fsync() on macOS only pushes data to the drive, not through its
    // write cache; F_FULLFSYNC is the call that actually waits for the
    // medium. Fall back to fsync on filesystems that reject it.
    const bool flushed = ::fcntl(m_fd, F_FULLFSYNC) == 0;
#else
    const bool flushed = false;
#endif
    if (!flushed && ::fsync(m_fd) != 0) {
        throwIo("fsync failed on", m_path);
    }
    if (const auto &hook = archiveBarrierHookForTesting()) {
        hook(m_path);
    }
}

void PosixArchiveFile::settle()
{
    if (m_mode == OpenMode::ReadOnly) {
        return;
    }
    if (const auto &fails = archiveSettleFailsForTesting()) {
        if (const int error = fails()) {
            errno = error;
            throwIo("write failed on", m_path);
        }
    }
#if defined(__linux__)
    // Cut back since: nothing past the end is waited for.
    m_settled = std::min(m_settled, m_size);
    m_sent = std::min(m_sent, m_size);
    // What the last call sent, waited for; then the rest sent. One stretch
    // stays in flight while the caller reads the next, so the stick never
    // waits for the copy, and the copy never runs more than two stretches
    // ahead of the stick.
    if (m_sent > m_settled) {
        if (::sync_file_range(m_fd, static_cast<off_t>(m_settled), static_cast<off_t>(m_sent - m_settled),
                              SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER)
            != 0) {
            throwIo("write failed on", m_path);
        }
        m_settled = m_sent;
        if (const auto &hook = archiveSettledHookForTesting()) {
            hook(m_settled);
        }
    }
    if (m_size > m_sent) {
        if (::sync_file_range(m_fd, static_cast<off_t>(m_sent), static_cast<off_t>(m_size - m_sent),
                              SYNC_FILE_RANGE_WRITE)
            != 0) {
            throwIo("write failed on", m_path);
        }
        m_sent = m_size;
    }
#elif defined(__APPLE__)
    // No range to send on its way there: fsync() takes what was appended to
    // the drive (not through its cache, which is F_FULLFSYNC's, at the
    // barrier), and so keeps the copy at the stick's pace, one stretch at a
    // time.
    if (m_size > m_settled) {
        if (::fsync(m_fd) != 0) {
            throwIo("write failed on", m_path);
        }
        m_settled = m_sent = m_size;
        if (const auto &hook = archiveSettledHookForTesting()) {
            hook(m_settled);
        }
    }
#endif
}

#endif

std::function<void(std::uint64_t settledTo)> &archiveSettledHookForTesting()
{
    static std::function<void(std::uint64_t)> hook;
    return hook;
}

std::function<void(const std::filesystem::path &file)> &archiveBarrierHookForTesting()
{
    static std::function<void(const std::filesystem::path &file)> hook;
    return hook;
}

std::function<int()> &archiveSettleFailsForTesting()
{
    static std::function<int()> hook;
    return hook;
}

}  // namespace seabass::infrastructure::stick_backup
