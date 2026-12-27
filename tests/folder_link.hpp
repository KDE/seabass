// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// A link to a folder, made and taken away by a test, on every platform
// the tests run on: a symbolic link where anyone may make one, a
// directory junction on Windows, where a symbolic link needs a right CI
// cannot count on and a junction needs none. A test that needs a link
// and skips without one counts as failed, so there is no "cannot make
// links here" way out, except on a disk that holds none (diskHoldsNoLinks()).

#include <filesystem>
#include <string>

#include "../src/infrastructure/paths/utf8_path.hpp"

// Last, so its macros meet none of the headers above.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

#include <cstddef>
#include <cstring>
#include <vector>
#endif

namespace seabass::testing
{

namespace folder_link_detail
{

#if defined(_WIN32)
// `code` taken from GetLastError() before anything else is called, which
// could change it.
inline std::string windowsError(const std::string &what, DWORD code)
{
    return what + " failed, Windows error " + std::to_string(code);
}

// The head of a mount-point REPARSE_DATA_BUFFER, as documented for
// FSCTL_SET_REPARSE_POINT. The SDK's own struct is in the driver kit's
// ntifs.h, which a MinGW or MSVC user-mode build cannot count on. The two
// names follow it in PathBuffer, each ended by a NUL the lengths leave out.
struct MountPointHead
{
    DWORD reparseTag;
    WORD reparseDataLength;
    WORD reserved;
    WORD substituteNameOffset;
    WORD substituteNameLength;
    WORD printNameOffset;
    WORD printNameLength;
};
static_assert(sizeof(MountPointHead) == 16 && offsetof(MountPointHead, substituteNameOffset) == 8,
              "the documented mount-point layout");
// The part of the head reparseDataLength does not count.
constexpr std::size_t ReparseHeaderBytes = 8;
#endif

}  // namespace folder_link_detail

// Whether the disk `folder` is on, a junction followed, can hold no link of
// any kind: FAT32 and exFAT on Windows. Only for a test run on such a disk
// on purpose, to say which case it leaves out. Any other reason a link cannot be made is not
// this one, and still fails the test.
inline bool diskHoldsNoLinks(const std::filesystem::path &folder)
{
#if defined(_WIN32)
    std::error_code ec;
    std::filesystem::path real = std::filesystem::canonical(folder, ec);
    if (ec) {
        real = std::filesystem::absolute(folder).make_preferred();
    }
    wchar_t root[MAX_PATH + 1] = {};
    DWORD flags = 0;
    return ::GetVolumePathNameW(real.c_str(), root, MAX_PATH + 1) != 0
        && ::GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, &flags, nullptr, 0) != 0
        && (flags & FILE_SUPPORTS_REPARSE_POINTS) == 0;
#else
    (void)folder;
    return false;
#endif
}

// Makes `link` a link to the folder `target`: a symbolic link where the
// system lets anyone make one, a directory junction on Windows, which
// makes a symbolic link only for a user with a right CI cannot count on
// and a junction for anyone. Returns why it could not, or nothing.
inline std::string linkFolder(const std::filesystem::path &target, const std::filesystem::path &link)
{
    namespace fs = std::filesystem;
#if defined(_WIN32)
    using namespace folder_link_detail;
    // The target as the system names it: absolute, backslashes, no
    // "\\?\" (the "\??\" below takes its place) and no trailing separator
    // unless it is a drive's root, which needs it.
    std::wstring plain = fs::absolute(target).make_preferred().wstring();
    if (plain.rfind(L"\\\\?\\", 0) == 0) {
        plain.erase(0, 4);
    }
    while (plain.size() > 3 && plain.back() == L'\\') {
        plain.pop_back();
    }
    const std::wstring substitute = L"\\??\\" + plain;
    const std::size_t substituteBytes = substitute.size() * sizeof(wchar_t);
    const std::size_t printBytes = plain.size() * sizeof(wchar_t);
    // Both names and their NULs after the four offset and length fields.
    const std::size_t dataBytes = 4 * sizeof(WORD) + substituteBytes + sizeof(wchar_t) + printBytes + sizeof(wchar_t);
    if (ReparseHeaderBytes + dataBytes > MAXIMUM_REPARSE_DATA_BUFFER_SIZE) {
        return "the junction's target is too long for its reparse data";
    }
    MountPointHead head{};
    head.reparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    head.reparseDataLength = static_cast<WORD>(dataBytes);
    head.substituteNameOffset = 0;
    head.substituteNameLength = static_cast<WORD>(substituteBytes);
    head.printNameOffset = static_cast<WORD>(substituteBytes + sizeof(wchar_t));
    head.printNameLength = static_cast<WORD>(printBytes);
    std::vector<unsigned char> buffer(ReparseHeaderBytes + dataBytes, 0);
    std::memcpy(buffer.data(), &head, sizeof head);
    std::memcpy(buffer.data() + sizeof head, substitute.c_str(), substituteBytes);
    std::memcpy(buffer.data() + sizeof head + head.printNameOffset, plain.c_str(), printBytes);

    std::error_code ec;
    if (!fs::create_directory(link, ec) || ec) {
        return "making the junction's folder " + pathToUtf8(link) + ": " + (ec ? ec.message() : "it is there already");
    }
    const HANDLE folder = ::CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (folder == INVALID_HANDLE_VALUE) {
        const DWORD code = ::GetLastError();
        const std::string why = windowsError("opening the junction's folder", code);
        ::RemoveDirectoryW(link.c_str());
        return why;
    }
    DWORD returned = 0;
    const BOOL set = ::DeviceIoControl(folder, FSCTL_SET_REPARSE_POINT, buffer.data(), static_cast<DWORD>(buffer.size()),
                                       nullptr, 0, &returned, nullptr);
    const DWORD code = set ? 0 : ::GetLastError();
    const std::string why = set ? std::string() : windowsError("FSCTL_SET_REPARSE_POINT", code);
    ::CloseHandle(folder);
    if (!set) {
        ::RemoveDirectoryW(link.c_str());
    }
    return why;
#else
    std::error_code ec;
    fs::create_directory_symlink(target, link, ec);
    return ec ? "making the link " + pathToUtf8(link) + ": " + ec.message() : std::string();
#endif
}

// Makes `link` a symbolic link to the file `target` (absolute, or
// relative to the link's folder, as the system reads a link). A junction
// names only a folder, so on Windows this is a real symbolic link, made by
// CreateSymbolicLinkW itself on every toolchain: MinGW's libstdc++ does
// not make symlinks on Windows at all (std::filesystem::create_symlink
// answers ENOSYS there). Windows makes one for a user in Developer Mode,
// or with the symbolic link right; anywhere else anyone can. Returns why
// it could not, or nothing: a failure is a failed check, not a skip.
inline std::string linkFile(const std::filesystem::path &target, const std::filesystem::path &link)
{
#if defined(_WIN32)
#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif
    const std::wstring to = std::filesystem::path(target).make_preferred().wstring();
    if (::CreateSymbolicLinkW(link.c_str(), to.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        return {};
    }
    const DWORD code = ::GetLastError();
    return folder_link_detail::windowsError("CreateSymbolicLinkW for " + pathToUtf8(link)
                                                + " (Developer Mode or the symbolic link right is needed)",
                                            code);
#else
    std::error_code ec;
    std::filesystem::create_symlink(target, link, ec);
    return ec ? "making the link " + pathToUtf8(link) + ": " + ec.message() : std::string();
#endif
}

// What linkFileOrFolder() made, and why it did not make a file link.
struct MadeLink
{
    // "file symlink", "junction" (Windows) or "folder symlink"; empty when
    // nothing was made, and `error` says why.
    std::string kind;
    // Why the file link was not made, or empty when it was.
    std::string fileLinkRefused;
    std::string error;
};

// Makes `link` a link a test can prove a refusal with: a symbolic link to
// the file `fileTarget` (linkFile()), or, where Windows refuses that (no
// Developer Mode, no symbolic link right), a directory junction to the
// folder `folderTarget` (linkFolder()), which needs no privilege. So
// every Windows run makes a real link, never a skip. Elsewhere anyone may
// make a symbolic link, so a refused one is an error, not a fallback.
// `refuseFileLinkForTesting` makes the file-link call act as refused, so
// the fallback runs on every platform without switching off Developer
// Mode (its stand-in elsewhere: a folder symlink, from linkFolder()).
inline MadeLink linkFileOrFolder(const std::filesystem::path &fileTarget, const std::filesystem::path &folderTarget,
                                 const std::filesystem::path &link, bool refuseFileLinkForTesting = false)
{
    MadeLink made;
    made.fileLinkRefused = refuseFileLinkForTesting ? std::string("refused by the test (refuseFileLinkForTesting)")
                                                    : linkFile(fileTarget, link);
    if (made.fileLinkRefused.empty()) {
        made.kind = "file symlink";
        return made;
    }
#if !defined(_WIN32)
    if (!refuseFileLinkForTesting) {
        made.error = made.fileLinkRefused;
        return made;
    }
#endif
    made.error = linkFolder(folderTarget, link);
    if (made.error.empty()) {
#if defined(_WIN32)
        made.kind = "junction";
#else
        made.kind = "folder symlink";
#endif
    }
    return made;
}

// Takes away the link itself, never what it points at. A junction is
// removed as the empty folder it is to RemoveDirectoryW; std::filesystem
// is not asked, because libstdc++ on Windows does not know a junction for
// a link and a recursive remove would go through it into the stick.
inline std::string unlinkFolder(const std::filesystem::path &link)
{
#if defined(_WIN32)
    using folder_link_detail::windowsError;
    if (::RemoveDirectoryW(link.c_str())) {
        return {};
    }
    const DWORD code = ::GetLastError();
    return windowsError("removing the junction " + pathToUtf8(link), code);
#else
    std::error_code ec;
    std::filesystem::remove(link, ec);
    return ec ? "removing the link " + pathToUtf8(link) + ": " + ec.message() : std::string();
#endif
}

}  // namespace seabass::testing
