// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/long_paths.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace seabass::infrastructure
{

namespace fs = std::filesystem;

#if defined(_WIN32)

struct DirectoryReader::State
{
    HANDLE find = INVALID_HANDLE_VALUE;
    WIN32_FIND_DATAW data{};
    bool pending = false;  // `data` holds an entry that next() has not returned yet
    fs::path directory;    // already longPathSafe'd; children are joined onto it
};

DirectoryReader::DirectoryReader(const fs::path &directory, std::error_code &ec) : m_state(std::make_unique<State>())
{
    ec.clear();
    m_state->directory = longPathSafe(directory);
    const std::wstring pattern = m_state->directory.native() + L"\\*";
    m_state->find = ::FindFirstFileW(pattern.c_str(), &m_state->data);
    if (m_state->find == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        // An empty directory always has "." and "..", so ERROR_FILE_NOT_FOUND
        // here means the directory itself is not readable, not that it is
        // empty. ERROR_ACCESS_DENIED is left to the caller to report, the
        // way directory_options::skip_permission_denied would.
        ec = std::error_code(static_cast<int>(error), std::system_category());
        return;
    }
    m_state->pending = true;
}

DirectoryReader::~DirectoryReader()
{
    if (m_state && m_state->find != INVALID_HANDLE_VALUE) {
        ::FindClose(m_state->find);
    }
}

bool DirectoryReader::next(fs::path &child, std::error_code &ec)
{
    ec.clear();
    if (m_state->find == INVALID_HANDLE_VALUE) {
        return false;
    }
    for (;;) {
        if (!m_state->pending) {
            if (!::FindNextFileW(m_state->find, &m_state->data)) {
                const DWORD error = ::GetLastError();
                if (error != ERROR_NO_MORE_FILES) {
                    ec = std::error_code(static_cast<int>(error), std::system_category());
                }
                return false;
            }
        }
        m_state->pending = false;
        const std::wstring name = m_state->data.cFileName;
        if (name == L"." || name == L"..") {
            continue;
        }
        child = m_state->directory / name;
        return true;
    }
}

#else

struct DirectoryReader::State
{
    fs::directory_iterator it;
};

DirectoryReader::DirectoryReader(const fs::path &directory, std::error_code &ec) : m_state(std::make_unique<State>())
{
    m_state->it = fs::directory_iterator(directory, fs::directory_options::skip_permission_denied, ec);
}

DirectoryReader::~DirectoryReader() = default;

bool DirectoryReader::next(fs::path &child, std::error_code &ec)
{
    ec.clear();
    if (m_state->it == fs::directory_iterator()) {
        return false;
    }
    child = m_state->it->path();
    m_state->it.increment(ec);
    if (ec) {
        return false;
    }
    return true;
}

#endif

FolderKind folderKind(const fs::path &path, std::error_code &ec) noexcept
{
    ec.clear();
    try {
        // A trailing separator asks about what the name leads to: lstat
        // of "Contents/" follows the link Contents is. The question is
        // about the name, so it goes without one; a root's own separator
        // ("/", "E:\") stays.
        fs::path named = path;
        while (named.has_relative_path() && named.filename().empty()) {
            named = named.parent_path();
        }
#if defined(_WIN32)
        // GetFileAttributesW does not follow a reparse point: it answers
        // for the link itself, dangling or not.
        const fs::path full = longPathSafe(named);
        const DWORD attributes = ::GetFileAttributesW(full.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const DWORD error = ::GetLastError();
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
                return FolderKind::Other;
            }
            ec = std::error_code(static_cast<int>(error), std::system_category());
            return FolderKind::Other;
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            return FolderKind::Link;
        }
        return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? FolderKind::RealFolder : FolderKind::Other;
#else
        const fs::file_status status = fs::symlink_status(named, ec);
        if (ec) {
            if (status.type() == fs::file_type::not_found) {
                ec.clear();
            }
            return FolderKind::Other;
        }
        if (fs::is_symlink(status)) {
            return FolderKind::Link;
        }
        return fs::is_directory(status) ? FolderKind::RealFolder : FolderKind::Other;
#endif
    } catch (...) {
        // A path that could not even be built (out of memory): not known
        // to be a folder, so not one.
        ec = std::make_error_code(std::errc::not_enough_memory);
        return FolderKind::Other;
    }
}

bool isRealFolder(const fs::path &path, std::error_code &ec) noexcept
{
    return folderKind(path, ec) == FolderKind::RealFolder;
}

bool isLink(const fs::path &path, std::error_code &ec) noexcept
{
    return folderKind(path, ec) == FolderKind::Link;
}

bool isSymlinkOrJunction(const fs::path &path, std::error_code &ec) noexcept
{
    ec.clear();
    try {
#if defined(_WIN32)
        // FindFirstFileW does not follow a reparse point either, and for
        // one it hands over the tag in dwReserved0.
        const fs::path full = longPathSafe(path);
        WIN32_FIND_DATAW data{};
        const HANDLE found = ::FindFirstFileW(full.c_str(), &data);
        if (found == INVALID_HANDLE_VALUE) {
            const DWORD error = ::GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
                ec = std::error_code(static_cast<int>(error), std::system_category());
            }
            return false;
        }
        ::FindClose(found);
        return (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
            && (data.dwReserved0 == IO_REPARSE_TAG_SYMLINK || data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
#else
        const fs::file_status status = fs::symlink_status(path, ec);
        if (ec) {
            if (status.type() == fs::file_type::not_found) {
                ec.clear();
            }
            return false;
        }
        return fs::is_symlink(status);
#endif
    } catch (...) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return false;
    }
}

fs::path linkResolved(const fs::path &path, std::error_code &ec) noexcept
{
    ec.clear();
    try {
#if defined(_WIN32)
        const fs::path full = longPathSafe(path);
        const HANDLE handle = ::CreateFileW(full.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            ec = std::error_code(static_cast<int>(::GetLastError()), std::system_category());
            return {};
        }
        std::wstring name(32768, L'\0');
        const DWORD length = ::GetFinalPathNameByHandleW(handle, name.data(), static_cast<DWORD>(name.size()), 0);
        const DWORD error = ::GetLastError();
        ::CloseHandle(handle);
        if (length == 0 || length >= name.size()) {
            ec = std::error_code(static_cast<int>(length == 0 ? error : ERROR_INSUFFICIENT_BUFFER), std::system_category());
            return {};
        }
        name.resize(length);
        return fs::path(name);
#else
        return fs::canonical(path, ec);
#endif
    } catch (...) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return {};
    }
}

bool isWriteProtectedFile(const fs::path &path, std::error_code &ec) noexcept
{
    ec.clear();
    try {
#if defined(_WIN32)
        const fs::path full = longPathSafe(path);
        const DWORD attributes = ::GetFileAttributesW(full.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const DWORD error = ::GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
                ec = std::error_code(static_cast<int>(error), std::system_category());
            }
            return false;
        }
        return (attributes & FILE_ATTRIBUTE_READONLY) != 0;
#else
        if (::access(path.c_str(), W_OK) == 0) {
            return false;
        }
        const int error = errno;
        if (error == EACCES || error == EPERM || error == EROFS) {
            return true;
        }
        if (error != ENOENT && error != ENOTDIR) {
            ec = std::error_code(error, std::generic_category());
        }
        return false;
#endif
    } catch (...) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return false;
    }
}

bool belongsToAnotherUser([[maybe_unused]] const fs::path &path) noexcept
{
#if defined(_WIN32)
    return false;
#else
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && st.st_uid != ::geteuid();
#endif
}

std::uintmax_t removeTreeDeepestFirst(const fs::path &path)
{
    std::error_code ec;
    const fs::path full = longPathSafe(path);
    // Asked of the system (folderKind), not of std::filesystem: MinGW's
    // library sees no junction on Windows and would descend through one
    // into the folder it leads to. A link is removed as the name it is.
    const FolderKind kind = folderKind(full, ec);
    if (ec) {
        return 0;
    }
    const fs::file_status status = fs::symlink_status(full, ec);
    if (ec || !fs::exists(status)) {
        return 0;
    }
    std::uintmax_t removed = 0;
    if (kind == FolderKind::RealFolder) {
        DirectoryReader reader(full, ec);
        if (!ec) {
            fs::path child;
            std::error_code readEc;
            while (reader.next(child, readEc)) {
                removed += removeTreeDeepestFirst(child);
            }
        }
    }
    std::error_code removeEc;
    if (fs::remove(full, removeEc)) {
        ++removed;
    }
    return removed;
}

std::uintmax_t directoryTreeSizeBytes(const fs::path &path)
{
    std::error_code ec;
    const fs::path full = longPathSafe(path);
    const fs::file_status status = fs::symlink_status(full, ec);
    if (ec || !fs::exists(status) || fs::is_symlink(status)) {
        return 0;
    }
    if (fs::is_regular_file(status)) {
        const std::uintmax_t size = fs::file_size(full, ec);
        return ec ? 0 : size;
    }
    if (!fs::is_directory(status)) {
        return 0;
    }
    DirectoryReader reader(full, ec);
    if (ec) {
        return 0;
    }
    std::uintmax_t total = 0;
    fs::path child;
    std::error_code readEc;
    while (reader.next(child, readEc)) {
        total += directoryTreeSizeBytes(child);
    }
    return total;
}

}  // namespace seabass::infrastructure
