// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "stick_write_lock.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

#include <filesystem>
#include <mutex>
#include <set>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#if defined(__linux__) || defined(__APPLE__)
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace seabass::infrastructure::backup
{

namespace fs = std::filesystem;

#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
namespace
{

// The locks held now, for dropHeldLocksForTesting(). Never destroyed: a
// lock released while the process exits still finds them.
std::mutex &heldMutex()
{
    static auto *mutex = new std::mutex;
    return *mutex;
}

std::set<StickWriteLock *> &held()
{
    static auto *locks = new std::set<StickWriteLock *>;
    return *locks;
}

// Cannot fail a constructor that already holds the OS lock: the
// destructor would not run, and the stick would read as busy until the
// process ended. A lock that could not be noted is only one the test
// seam does not reach.
void noteHeld(StickWriteLock *lock) noexcept
{
    try {
        const std::lock_guard<std::mutex> guard(heldMutex());
        held().insert(lock);
    } catch (...) {
    }
}

void noteReleased(StickWriteLock *lock) noexcept
{
    try {
        const std::lock_guard<std::mutex> guard(heldMutex());
        held().erase(lock);
    } catch (...) {
    }
}

}  // namespace
#endif

bool windowsLockOpenErrorMeansBusy(unsigned long windowsError)
{
    return windowsError == kWindowsErrorSharingViolation || windowsError == kWindowsErrorLockViolation;
}

namespace
{
// The folder of the lock. A lock for a backups folder on a stick (<root>/Seabass/backups) is not made again
// at a stick that is gone: with the root not there (a pulled stick, a folder that went with it), the folders
// above would be made on the computer's own disk (#308). A stick that went and left an empty mount point is
// the callers' to find out (the CLI checks that the library folder is there; a session checks the stick). The
// lock is shared with the local backups folder (~/Seabass/backups), which is made as ever.
void makeLockFolder(const fs::path &lockFilePath)
{
    const fs::path folder = lockFilePath.parent_path();
    if (folder.filename() == "backups" && folder.parent_path().filename() == "Seabass" && folder != paths::localBackupsDir()) {
        const fs::path root = folder.parent_path().parent_path();
        std::error_code ec;
        if (!root.empty() && !fs::is_directory(root, ec)) {
            throw StickGoneError("Could not open stick lock file: the stick is no longer there (" + pathToUtf8(root) + ")");
        }
    }
    fs::create_directories(folder);
}
}  // namespace

#if defined(__linux__) || defined(__APPLE__)

StickWriteLock::StickWriteLock(const fs::path &lockFilePath) : m_fd(-1), m_path(lockFilePath)
{
    makeLockFolder(lockFilePath);
    m_fd = ::open(lockFilePath.c_str(), O_CREAT | O_RDWR, 0644);
    if (m_fd < 0) {
        throw std::runtime_error("Could not open stick lock file: " + pathToUtf8(lockFilePath));
    }
    if (::flock(m_fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(m_fd);
        m_fd = -1;
        throw StickBusyError(pathToUtf8(lockFilePath));
    }
    // The file locked must still be the one at the path. A holder removing
    // its lock file (releaseAndRemoveFile) unlinks it while it still holds
    // the lock; opening it just before that and locking it just after would
    // otherwise hold a lock on a deleted file that excludes nobody who opens
    // the path next. Busy, not an error: the holder that removed it was
    // there a moment ago.
    struct stat held {};
    struct stat named {};
    if (::fstat(m_fd, &held) != 0 || ::stat(lockFilePath.c_str(), &named) != 0 || held.st_ino != named.st_ino
        || held.st_dev != named.st_dev) {
        ::flock(m_fd, LOCK_UN);
        ::close(m_fd);
        m_fd = -1;
        throw StickBusyError(pathToUtf8(lockFilePath));
    }
    noteHeld(this);
}

StickWriteLock::~StickWriteLock()
{
    // Every file the holder wrote is closed before the next one may write
    // or unmount the stick: a durable write closes later and elsewhere
    // (closeLater() in durable_file_write.hpp), and an open file keeps
    // the stick from being unmounted.
    drainDeferredCloses();
    noteReleased(this);
    if (m_fd >= 0) {
        ::flock(m_fd, LOCK_UN);
        ::close(m_fd);
    }
}

void StickWriteLock::releaseAndRemoveFile()
{
    drainDeferredCloses();
    noteReleased(this);
    if (m_fd < 0) {
        return;
    }
    ::unlink(m_path.c_str());
    ::flock(m_fd, LOCK_UN);
    ::close(m_fd);
    m_fd = -1;
}

bool stickWriteLockIsHeld(const fs::path &lockFilePath)
{
    const int fd = ::open(lockFilePath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool held = ::flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    ::close(fd);  // and the shared lock with it
    return held;
}

std::size_t StickWriteLock::dropHeldLocksForTesting()
{
    const std::lock_guard<std::mutex> guard(heldMutex());
    std::size_t dropped = 0;
    for (StickWriteLock *lock : held()) {
        if (lock->m_fd >= 0) {
            ::flock(lock->m_fd, LOCK_UN);
            ::close(lock->m_fd);
            lock->m_fd = -1;
            ++dropped;
        }
    }
    held().clear();
    return dropped;
}

#elif defined(_WIN32)

static_assert(kWindowsErrorSharingViolation == ERROR_SHARING_VIOLATION);
static_assert(kWindowsErrorLockViolation == ERROR_LOCK_VIOLATION);

// LockFileEx locks are scoped to the HANDLE (closing it releases the
// lock), same as flock()'s open-file-description scoping above -- two
// independent CreateFileW calls on the same path, even from the same
// process, correctly contend for the same lock.
StickWriteLock::StickWriteLock(const fs::path &lockFilePath) : m_handle(nullptr), m_path(lockFilePath)
{
    makeLockFolder(lockFilePath);
    HANDLE handle = ::CreateFileW(lockFilePath.c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        // Read before anything else can overwrite it.
        const DWORD error = ::GetLastError();
        if (windowsLockOpenErrorMeansBusy(error)) {
            throw StickBusyError(pathToUtf8(lockFilePath));
        }
        throw std::runtime_error("Could not open stick lock file: " + pathToUtf8(lockFilePath));
    }
    OVERLAPPED overlapped = {};
    if (!::LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD,
                       &overlapped)) {
        ::CloseHandle(handle);
        throw StickBusyError(pathToUtf8(lockFilePath));
    }
    m_handle = handle;
    noteHeld(this);
}

StickWriteLock::~StickWriteLock()
{
    noteReleased(this);
    if (m_handle != nullptr) {
        HANDLE handle = static_cast<HANDLE>(m_handle);
        OVERLAPPED overlapped = {};
        ::UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &overlapped);
        ::CloseHandle(handle);
    }
}

void StickWriteLock::releaseAndRemoveFile()
{
    noteReleased(this);
    if (m_handle == nullptr) {
        return;
    }
    HANDLE handle = static_cast<HANDLE>(m_handle);
    OVERLAPPED overlapped = {};
    ::UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &overlapped);
    ::CloseHandle(handle);
    m_handle = nullptr;
    // Fails, harmlessly, when another holder has the file open: it is theirs now.
    ::DeleteFileW(m_path.c_str());
}

bool stickWriteLockIsHeld(const fs::path &lockFilePath)
{
    HANDLE handle = ::CreateFileW(lockFilePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return windowsLockOpenErrorMeansBusy(::GetLastError());
    }
    OVERLAPPED overlapped = {};
    const bool held = !::LockFileEx(handle, LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlapped)
        && ::GetLastError() == ERROR_LOCK_VIOLATION;
    if (!held) {
        OVERLAPPED whole = {};
        ::UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &whole);
    }
    ::CloseHandle(handle);
    return held;
}

std::size_t StickWriteLock::dropHeldLocksForTesting()
{
    const std::lock_guard<std::mutex> guard(heldMutex());
    std::size_t dropped = 0;
    for (StickWriteLock *lock : held()) {
        if (lock->m_handle != nullptr) {
            HANDLE handle = static_cast<HANDLE>(lock->m_handle);
            OVERLAPPED overlapped = {};
            ::UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &overlapped);
            ::CloseHandle(handle);
            lock->m_handle = nullptr;
            ++dropped;
        }
    }
    held().clear();
    return dropped;
}

#else

// No advisory-lock implementation for this platform yet. This
// constructor always succeeds, so it currently provides no actual
// cross-process protection outside Linux/macOS/Windows -- don't remove
// this comment when that changes, callers rely on real exclusion where
// it's implemented.
StickWriteLock::StickWriteLock(const fs::path &lockFilePath) : m_fd(-1), m_path(lockFilePath) {}
StickWriteLock::~StickWriteLock() = default;
void StickWriteLock::releaseAndRemoveFile() {}
bool stickWriteLockIsHeld(const fs::path &)
{
    return false;
}

std::size_t StickWriteLock::dropHeldLocksForTesting()
{
    return 0;
}

#endif

}  // namespace seabass::infrastructure::backup
