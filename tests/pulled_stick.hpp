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
// Each function returns why it failed, or nothing. A pull that did not
// happen is a failed check, never something to go on after in silence.

#include <filesystem>
#include <string>
#include <system_error>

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

}  // namespace pulled_stick_detail

// Makes the folder `mount` one that pullStick() can take away, with what
// it holds; an absent one is made, empty. On Windows its contents move to
// "<mount>.real" beside it. Nothing below it may be open yet.
inline std::string makePullable(const std::filesystem::path &mount)
{
    namespace fs = std::filesystem;
    const std::string what = "making " + pathToUtf8(mount) + " pullable: ";
    std::error_code ec;
#if defined(_WIN32)
    fs::path real = mount;
    real += ".real";
    if (fs::exists(real, ec)) {
        return what + pathToUtf8(real) + " is there already";
    }
    if (fs::exists(mount, ec)) {
        fs::rename(mount, real, ec);
    } else {
        fs::create_directories(real, ec);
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
// on MinGW that goes through a junction.
inline std::string removeWithSticks(const std::filesystem::path &folder)
{
    namespace fs = std::filesystem;
    std::error_code ec;
#if defined(_WIN32)
    detail::removeTreeWindows(L"\\\\?\\" + fs::absolute(folder).lexically_normal().native());
    return fs::exists(folder, ec) ? "could not remove " + pathToUtf8(folder) : std::string();
#else
    fs::remove_all(folder, ec);
    return ec ? "could not remove " + pathToUtf8(folder) + ": " + ec.message() : std::string();
#endif
}

}  // namespace seabass::testing
