// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// A stick made of a folder, pulled and put back by a test: its folder
// takes another name, so nothing is at the mount point any more.
//
// Windows refuses to rename a folder while a file below it is open, which
// is when a pull matters most (a save holds its lock, a backup its
// archive). It does rename a junction then. So there the mount point is a
// junction to a folder beside it, made by makePullable() while nothing
// below it is open, and a pull renames the junction. Elsewhere the folder
// itself is renamed, and makePullable() only makes it.
//
// What a pull by rename does not do, on any platform: a file already open
// stays readable and writable. A test that needs its reads or writes to
// fail makes them fail itself. On Windows, moreover, a path resolved
// before the pull (canonical(), weakly_canonical()) names the folder
// behind the junction and still works after it.
//
// SEABASS_TEST_STICKS_IN, on Windows, names a folder where makePullable()
// puts what is behind the junctions, on a FAT32 or exFAT disk for one: no
// junction can be made on such a disk, but one can lead to it. What the
// stick holds, its files' times in that disk's steps included, is then
// really there, and the pull stays a rename on the disk of the scratch
// folder. With a folder of the stick made pullable, only that folder is
// there. Unset (ctest never sets it), all is as described above.
//
// Each function returns why it failed, or nothing. A pull that did not
// happen is a failed check, never something to go on after in silence.

#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <cstdlib>
#endif

#include "../src/infrastructure/paths/utf8_path.hpp"
#include "folder_link.hpp"
#include "scratch_path.hpp"

namespace seabass::testing
{

namespace pulled_stick_detail
{

inline std::string moveName(const std::filesystem::path &from, const std::filesystem::path &to, const std::string &failed)
{
    namespace fs = std::filesystem;
    const std::string what = failed + " (" + pathToUtf8(from) + " to " + pathToUtf8(to) + "): ";
    std::error_code ec;
    // A rename onto an empty folder would replace it.
    if (fs::exists(to, ec)) {
        return what + "the new name is taken";
    }
    fs::rename(from, to, ec);
    if (ec) {
        return what + ec.message();
    }
    if (fs::exists(from, ec)) {
        return what + "the old name is still there";
    }
    if (!fs::is_directory(to, ec)) {
        return what + "no folder has the new name";
    }
    return {};
}

#if defined(_WIN32)
// The mount points made with SEABASS_TEST_STICKS_IN, each with its folder
// there, for removeWithSticks().
inline std::vector<std::pair<std::filesystem::path, std::filesystem::path>> &sticksElsewhere()
{
    static std::vector<std::pair<std::filesystem::path, std::filesystem::path>> all;
    return all;
}

// Whether `path` is `folder` or below it, by name.
inline bool isWithin(const std::filesystem::path &path, const std::filesystem::path &folder)
{
    const std::filesystem::path from =
        std::filesystem::absolute(path).lexically_normal().lexically_relative(std::filesystem::absolute(folder).lexically_normal());
    return !from.empty() && *from.begin() != "..";
}

// The folder behind the junction at `mount`; `why` says what is wrong with
// SEABASS_TEST_STICKS_IN, if anything. A setting that cannot be followed is
// a failure: the test would say it ran on a disk it did not run on.
inline std::filesystem::path behind(const std::filesystem::path &mount, std::string &why)
{
    namespace fs = std::filesystem;
    const wchar_t *const set = ::_wgetenv(L"SEABASS_TEST_STICKS_IN");
    if (!set || !*set) {
        fs::path real = mount;
        real += ".real";
        return real;
    }
    const fs::path in(set);
    std::error_code ec;
    if (!in.is_absolute() || !fs::is_directory(in, ec)) {
        why = "SEABASS_TEST_STICKS_IN is no folder: " + pathToUtf8(in);
        return {};
    }
    fs::path real = in / ("seabass-stick-" + std::to_string(::GetCurrentProcessId()) + "-"
                          + std::to_string(sticksElsewhere().size()));
    sticksElsewhere().emplace_back(mount, real);
    return real;
}

// Moves the folder `from` to `to`, on another disk too, where a rename
// cannot: its files are then copied, times included.
inline void moveFolder(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code &ec)
{
    namespace fs = std::filesystem;
    // Not fs::rename(): MSVC's lets Windows copy to another disk, which it
    // does for a file only and says of a folder as access denied.
    const auto named = [](const fs::path &path) { return L"\\\\?\\" + fs::absolute(path).lexically_normal().native(); };
    ec.clear();
    if (::MoveFileExW(named(from).c_str(), named(to).c_str(), 0)) {
        return;
    }
    if (const DWORD code = ::GetLastError(); code != ERROR_NOT_SAME_DEVICE) {
        ec = std::error_code(static_cast<int>(code), std::system_category());
        return;
    }
    fs::copy(from, to, fs::copy_options::recursive, ec);
    if (!ec) {
        fs::remove_all(from, ec);
    }
}
#endif

}  // namespace pulled_stick_detail

// Whether SEABASS_TEST_STICKS_IN is set: a test may then put every stick
// there, not only the ones it pulls.
inline bool sticksGoElsewhere()
{
#if defined(_WIN32)
    const wchar_t *const set = ::_wgetenv(L"SEABASS_TEST_STICKS_IN");
    return set && *set;
#else
    return false;
#endif
}

// Which disk the folder `folder` is really on, a junction followed.
struct DiskOf
{
    unsigned long serial = 0;
    std::string fileSystem;  // "FAT32", say; empty where it cannot be told
    bool operator==(const DiskOf &) const = default;
};
inline DiskOf diskOf(const std::filesystem::path &folder)
{
    DiskOf disk;
#if defined(_WIN32)
    const HANDLE handle = ::CreateFileW(folder.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return disk;
    }
    DWORD serial = 0;
    wchar_t name[MAX_PATH + 1] = {};
    if (::GetVolumeInformationByHandleW(handle, nullptr, 0, &serial, nullptr, nullptr, name, MAX_PATH + 1)) {
        disk.serial = serial;
        disk.fileSystem = pathToUtf8(std::filesystem::path(name));
    }
    ::CloseHandle(handle);
#else
    (void)folder;
#endif
    return disk;
}

// With SEABASS_TEST_STICKS_IN, says once on which file system `stick` is.
// Not on the disk that names: why, a failed check. A test that is green
// there without having been there says something it does not know.
inline std::string sayWhichDisk(const std::filesystem::path &stick)
{
#if defined(_WIN32)
    if (sticksGoElsewhere()) {
        const DiskOf wanted = diskOf(std::filesystem::path(::_wgetenv(L"SEABASS_TEST_STICKS_IN")));
        const DiskOf is = diskOf(stick);
        std::cout << "stick " << pathToUtf8(stick.filename()) << " is on " << (is.fileSystem.empty() ? "no known disk" : is.fileSystem)
                  << std::endl;
        if (is.fileSystem.empty() || is != wanted) {
            return pathToUtf8(stick) + " is not on the disk SEABASS_TEST_STICKS_IN names (" + wanted.fileSystem + ")";
        }
    }
#else
    (void)stick;
#endif
    return {};
}

// Makes the folder `mount` one that pullStick() can take away, with what
// it holds; an absent one is made, empty. On Windows its contents move to
// "<mount>.real" beside it, or to SEABASS_TEST_STICKS_IN (above). Nothing
// below it may be open yet.
inline std::string makePullable(const std::filesystem::path &mount)
{
    namespace fs = std::filesystem;
    const std::string what = "making " + pathToUtf8(mount) + " pullable: ";
    std::error_code ec;
#if defined(_WIN32)
    std::string wrong;
    const fs::path real = pulled_stick_detail::behind(mount, wrong);
    if (!wrong.empty()) {
        return what + wrong;
    }
    if (fs::exists(real, ec)) {
        return what + pathToUtf8(real) + " is there already";
    }
    if (fs::exists(mount, ec)) {
        pulled_stick_detail::moveFolder(mount, real, ec);
    } else {
        fs::create_directories(real, ec);
    }
    // On another disk, nothing above has made the junction's parent folder.
    if (!ec && mount.has_parent_path()) {
        fs::create_directories(mount.parent_path(), ec);
    }
    if (ec) {
        return what + ec.message();
    }
    const std::string why = linkFolder(real, mount);
    return why.empty() ? why : what + why;
#else
    fs::create_directories(mount, ec);
    return ec ? what + ec.message() : std::string();
#endif
}

// The stick at `mount` is pulled; its folder is `away` until it is put back.
inline std::string pullStick(const std::filesystem::path &mount, const std::filesystem::path &away)
{
    return pulled_stick_detail::moveName(mount, away, "the pull did not happen");
}

// The stick that is `away` is plugged in at `mount`.
inline std::string putStickBack(const std::filesystem::path &away, const std::filesystem::path &mount)
{
    return pulled_stick_detail::moveName(away, mount, "the stick was not put back");
}

// Removes a scratch folder with pullable sticks in it. Not remove_all():
// on MinGW that goes through a junction. What those sticks hold on another
// disk (SEABASS_TEST_STICKS_IN) goes too.
inline std::string removeWithSticks(const std::filesystem::path &folder)
{
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(_WIN32)
    const auto removed = [&ec](const fs::path &tree) {
        detail::removeTreeWindows(L"\\\\?\\" + fs::absolute(tree).lexically_normal().native());
        return fs::exists(tree, ec) ? "could not remove " + pathToUtf8(tree) : std::string();
    };
    std::string why = removed(folder);
    // The links first: a name may stay in the list, its number is not used again.
    for (const auto &[mount, real] : pulled_stick_detail::sticksElsewhere()) {
        if (why.empty() && fs::exists(real, ec) && pulled_stick_detail::isWithin(mount, folder)) {
            why = removed(real);
        }
    }
    return why;
#else
    fs::remove_all(folder, ec);
    return ec ? "could not remove " + pathToUtf8(folder) + ": " + ec.message() : std::string();
#endif
}

}  // namespace seabass::testing
