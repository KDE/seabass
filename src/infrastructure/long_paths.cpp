// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/long_paths.hpp"

#include "infrastructure/paths/utf8_path.hpp"

#include <algorithm>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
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

std::function<bool(const fs::path &path)> &cloudEntriesForTesting()
{
    static std::function<bool(const fs::path &path)> entries;
    return entries;
}

FolderKind folderKind(const fs::path &path, std::error_code &ec) noexcept
{
    ec.clear();
    try {
        if (cloudEntriesForTesting() && cloudEntriesForTesting()(path)) {
            return FolderKind::Link;
        }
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

namespace
{

// Removes one name: a file, an empty folder, or a link as the name it is.
// On Windows the system is asked directly and std::filesystem is not: on
// MinGW its stat follows a link, so a dangling junction looks absent and
// remove() would not take it, and it cannot clear a read-only attribute.
// True when the name is gone afterwards and was there before.
bool removeOneName(const fs::path &full, std::error_code &ec) noexcept
{
    ec.clear();
#if defined(_WIN32)
    DWORD attributes = ::GetFileAttributesW(full.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = ::GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
            ec = std::error_code(static_cast<int>(error), std::system_category());
        }
        return false;
    }
    if ((attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        // DeleteFileW and RemoveDirectoryW refuse a read-only name.
        if (!::SetFileAttributesW(full.c_str(), attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY))) {
            // Without the clear the delete cannot work: say why, not "access denied" alone.
            ec = std::error_code(static_cast<int>(::GetLastError()), std::system_category());
            return false;
        }
    }
    const BOOL done = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? ::RemoveDirectoryW(full.c_str())
                                                                    : ::DeleteFileW(full.c_str());
    if (!done) {
        ec = std::error_code(static_cast<int>(::GetLastError()), std::system_category());
        return false;
    }
    return true;
#else
    return fs::remove(full, ec);
#endif
}

std::function<void(const fs::path &, TreeGap)> &treeRemovalGap()
{
    static std::function<void(const fs::path &, TreeGap)> hook;
    return hook;
}

void removeTreeInto(const fs::path &path, TreeRemoval &result)
{
    const auto fail = [&result](const std::error_code &ec, const fs::path &at) {
        if (!result.error) {
            result.error = ec;
            result.failedAt = at;
        }
    };
    std::error_code ec;
    const fs::path full = longPathSafe(path);
    // Asked of the system (folderKind), not of std::filesystem: MinGW's
    // library sees no junction on Windows and would descend through one
    // into the folder it leads to. A link is removed as the name it is.
    const FolderKind kind = folderKind(full, ec);
    if (ec) {
        fail(ec, path);
        return;
    }
    if (kind == FolderKind::RealFolder) {
        if (const auto &gap = treeRemovalGap()) {
            gap(path, TreeGap::BeforeListing);
        }
        DirectoryReader reader(full, ec);
        if (ec) {
            fail(ec, path);
        } else {
            fs::path child;
            std::error_code readEc;
            while (reader.next(child, readEc)) {
                removeTreeInto(child, result);
            }
            if (readEc) {
                fail(readEc, path);
            }
        }
    }
    std::error_code removeEc;
    if (removeOneName(full, removeEc)) {
        ++result.removed;
    } else if (removeEc) {
        fail(removeEc, path);
    }
}

#if !defined(_WIN32)
// How a folder that is only passed through is opened: for search alone where the system has it (O_PATH on
// Linux, O_SEARCH on macOS), so a folder this user may enter but not read still works, as it did when the
// removal went by path. Only a folder that is listed needs to be read. O_PATH with O_NOFOLLOW on a link
// gives ENOTDIR with O_DIRECTORY, which the callers take for a swap, as they take ELOOP.
#if defined(O_PATH)
constexpr int PassThrough = O_PATH;
#elif defined(O_SEARCH)
constexpr int PassThrough = O_SEARCH;
#else
constexpr int PassThrough = O_RDONLY;
#endif

// Opens the folder `name` in `parentFd` (AT_FDCWD: `name` is a path) to pass through it, for search alone
// where the system has that, and for reading where it does not (EINVAL: an older macOS knows no O_SEARCH).
int openToPassThrough(int parentFd, const char *name, int extraFlags)
{
    const int flags = O_DIRECTORY | O_CLOEXEC | extraFlags;
    int fd = ::openat(parentFd, name, PassThrough | flags);
    if (fd < 0 && errno == EINVAL && PassThrough != O_RDONLY) {
        fd = ::openat(parentFd, name, O_RDONLY | flags);
    }
    return fd;
}

// A file descriptor that closes with its owner.
class Fd
{
public:
    Fd() = default;
    explicit Fd(int fd) : m_fd(fd) {}
    ~Fd() { reset(); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    Fd(Fd &&other) noexcept : m_fd(other.release()) {}
    Fd &operator=(Fd &&other) noexcept
    {
        if (this != &other) {
            reset();
            m_fd = other.release();
        }
        return *this;
    }
    int get() const { return m_fd; }
    int release()
    {
        const int fd = m_fd;
        m_fd = -1;
        return fd;
    }
    void reset()
    {
        if (m_fd >= 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }

private:
    int m_fd = -1;
};

// Removes the name `name` in the folder open as `parentFd`, and what is under it, reaching every folder by
// the descriptor of the one above it and never by a path (#186): a folder swapped for a link after it was
// looked at is opened with O_NOFOLLOW, fails with ELOOP and is removed as the name it now is, and what it
// leads to is never reached. `shown` is the path as spelled, for the failures told.
void removeNameAt(int parentFd, const std::string &name, const fs::path &shown, TreeRemoval &result)
{
    const auto fail = [&result](int error, const fs::path &at) {
        if (!result.error) {
            result.error = std::error_code(error, std::generic_category());
            result.failedAt = at;
        }
    };
    const auto unlinkName = [&](int flags) {
        if (::unlinkat(parentFd, name.c_str(), flags) == 0) {
            ++result.removed;
        } else if (errno != ENOENT) {
            fail(errno, shown);
        }
    };
    struct stat info;
    if (::fstatat(parentFd, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT) {
            fail(errno, shown);
        }
        return;
    }
    if (!S_ISDIR(info.st_mode)) {
        unlinkName(0);  // a file, or a link of any kind: removed as the name it is
        return;
    }
    if (const auto &gap = treeRemovalGap()) {
        gap(shown, TreeGap::BeforeListing);
    }
    Fd folder(::openat(parentFd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (folder.get() < 0) {
        if (errno == ELOOP || errno == ENOTDIR) {
            unlinkName(0);  // swapped for a link or a file since it was looked at
            return;
        }
        fail(errno, shown);
        return;  // not listed, so not empty: nothing more to try
    } else {
        DIR *dir = ::fdopendir(folder.get());
        if (dir == nullptr) {
            fail(errno, shown);
        } else {
            folder.release();  // the DIR owns it now
            std::vector<std::string> names;
            errno = 0;
            while (const dirent *entry = ::readdir(dir)) {
                const std::string child = entry->d_name;
                if (child != "." && child != "..") {
                    names.push_back(child);
                }
                errno = 0;
            }
            if (errno != 0) {
                fail(errno, shown);
            }
            for (const std::string &child : names) {
                removeNameAt(::dirfd(dir), child, shown / child, result);
            }
            ::closedir(dir);
        }
    }
    unlinkName(AT_REMOVEDIR);
}
#endif

} // namespace

TreeRemoval removeTree(const fs::path &path)
{
    TreeRemoval result;
    try {
        removeTreeInto(path, result);
    } catch (...) {
        if (!result.error) {
            result.error = std::make_error_code(std::errc::not_enough_memory);
            result.failedAt = path;
        }
    }
    return result;
}

std::uintmax_t removeTreeBestEffort(const fs::path &path)
{
    return removeTree(path).removed;
}

namespace
{

class TreeRemovalCategory final : public std::error_category
{
public:
    const char *name() const noexcept override { return "seabass.tree-removal"; }
    std::string message(int value) const override
    {
        switch (static_cast<TreeRemovalRefusal>(value)) {
        case TreeRemovalRefusal::ThroughLink:
            return "a folder on the way to it is a link, and Seabass never deletes through a link";
        case TreeRemovalRefusal::OutsideRoot:
            return "it is not inside the folder it may be removed from";
        case TreeRemovalRefusal::NameWindowsAlters:
            return "a folder on the way to it has a name Windows would change (a dot or a space at the end, or a colon)";
        }
        return "the removal was refused";
    }
};

} // namespace

void setTreeRemovalGapForTesting(std::function<void(const fs::path &, TreeGap)> hook)
{
    treeRemovalGap() = std::move(hook);
}

const std::error_category &treeRemovalCategory() noexcept
{
    static const TreeRemovalCategory category;
    return category;
}

std::error_code make_error_code(TreeRemovalRefusal refusal) noexcept
{
    return {static_cast<int>(refusal), treeRemovalCategory()};
}

std::string TreeRemoval::why() const
{
    if (!error) {
        return {};
    }
    const std::string where = pathToUtf8(failedAt);
    if (error == TreeRemovalRefusal::ThroughLink) {
        return where + " is a link to another place, and Seabass never deletes anything reached through a link; "
                       "nothing was removed";
    }
    if (error == TreeRemovalRefusal::OutsideRoot) {
        return where + " is not inside the folder it may be removed from; nothing was removed";
    }
    return error.message() + " (" + where + ")";
}

TreeRemoval removeTree(const fs::path &path, const fs::path &root)
{
    TreeRemoval result;
    const auto refuse = [&result](TreeRemovalRefusal why, const fs::path &at) {
        result.error = why;
        result.failedAt = at;
        return result;
    };
    try {
        // Counted, not compared by key, the way cleanup::foldersOnTheWay()
        // does it: the path's first names must be the root's, as spelled,
        // and every name after them but the last is a folder the system
        // steps through, so each is looked at. A trailing separator ends
        // in an empty name and is dropped, so the last name is removed as
        // the name it is (lstat follows "link/").
        std::vector<fs::path> parts(path.begin(), path.end());
        std::vector<fs::path> rootParts(root.begin(), root.end());
        while (!parts.empty() && parts.back().empty()) {
            parts.pop_back();
        }
        while (!rootParts.empty() && rootParts.back().empty()) {
            rootParts.pop_back();
        }
        if (rootParts.empty() || parts.size() <= rootParts.size()
            || !std::equal(rootParts.begin(), rootParts.end(), parts.begin())) {
            return refuse(TreeRemovalRefusal::OutsideRoot, path);
        }
        fs::path at;
        for (std::size_t i = 0; i < rootParts.size(); ++i) {
            at /= parts[i];
        }
        for (std::size_t i = rootParts.size(); i < parts.size(); ++i) {
            const fs::path::string_type &name = parts[i].native();
            // ".." after a link resolves from the link's target, and "."
            // or an empty name means the spelling is not one callers build.
            if (name.empty() || parts[i] == "." || parts[i] == "..") {
                return refuse(TreeRemovalRefusal::OutsideRoot, path);
            }
#if defined(_WIN32)
            // The system drops a trailing dot or space from a path without
            // the \\?\ prefix, and longPathSafe() adds it by length: the
            // folder checked and the folder removed could differ.
            if (i + 1 < parts.size()
                && (name.back() == L'.' || name.back() == L' ' || name.find(L':') != fs::path::string_type::npos)) {
                return refuse(TreeRemovalRefusal::NameWindowsAlters, at / parts[i]);
            }
#endif
        }
#if defined(_WIN32)
        // From the top down, so the refusal names the first link.
        for (std::size_t i = rootParts.size(); i + 1 < parts.size(); ++i) {
            at /= parts[i];
            std::error_code ec;
            const FolderKind kind = folderKind(longPathSafe(at), ec);
            if (ec) {
                result.error = ec;
                result.failedAt = at;
                return result;
            }
            if (kind == FolderKind::Link) {
                return refuse(TreeRemovalRefusal::ThroughLink, at);
            }
            if (kind != FolderKind::RealFolder) {
                return result;  // nothing there, so nothing under it to remove
            }
        }
        // Windows has no openat: the check above and the removal are two steps, and a program that swaps a
        // folder for a junction between them is not guarded against.
        if (const auto &gap = treeRemovalGap()) {
            gap(at, TreeGap::BeforeRemoval);
        }
        removeTreeInto(at / parts.back(), result);
#else
        // By descriptors, from the root down (#186): each folder on the way is opened with O_NOFOLLOW
        // relative to the one above it, and kept open, so a folder swapped for a link after it was looked
        // at is not the one removed from. The root itself may be a link (open() follows it): it is the place
        // the caller chose.
        Fd folder(openToPassThrough(AT_FDCWD, root.c_str(), 0));
        if (folder.get() < 0) {
            if (errno != ENOENT && errno != ENOTDIR) {
                result.error = std::error_code(errno, std::generic_category());
                result.failedAt = root;
            }
            return result;  // no root, so nothing under it to remove
        }
        for (std::size_t i = rootParts.size(); i + 1 < parts.size(); ++i) {
            at /= parts[i];
            const std::string &name = parts[i].native();  // POSIX: bytes, no code page
            struct stat info;
            if (::fstatat(folder.get(), name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno != ENOENT) {
                    result.error = std::error_code(errno, std::generic_category());
                    result.failedAt = at;
                }
                return result;  // nothing there, so nothing under it to remove
            }
            if (S_ISLNK(info.st_mode)) {
                return refuse(TreeRemovalRefusal::ThroughLink, at);
            }
            if (!S_ISDIR(info.st_mode)) {
                return result;
            }
            if (const auto &gap = treeRemovalGap()) {
                gap(at, TreeGap::OnTheWay);
            }
            Fd next(openToPassThrough(folder.get(), name.c_str(), O_NOFOLLOW));
            if (next.get() < 0) {
                // It was a folder a moment ago: a link (ELOOP, or ENOTDIR with O_PATH) or a file now is a swap,
                // and the path no longer leads where it did.
                if (errno == ELOOP || errno == ENOTDIR) {
                    return refuse(TreeRemovalRefusal::ThroughLink, at);
                }
                if (errno != ENOENT) {
                    result.error = std::error_code(errno, std::generic_category());
                    result.failedAt = at;
                }
                return result;
            }
            folder = std::move(next);
        }
        if (const auto &gap = treeRemovalGap()) {
            gap(at, TreeGap::BeforeRemoval);
        }
        removeNameAt(folder.get(), parts.back().native(), at / parts.back(), result);
#endif
    } catch (...) {
        if (!result.error) {
            result.error = std::make_error_code(std::errc::not_enough_memory);
            result.failedAt = path;
        }
    }
    return result;
}

std::uintmax_t removeTreeBestEffort(const fs::path &path, const fs::path &root)
{
    return removeTree(path, root).removed;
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
