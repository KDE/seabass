// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "../src/infrastructure/paths/seabass_paths.hpp"
#include "../src/infrastructure/paths/utf8_path.hpp"

#if defined(QT_CORE_LIB)
#include <QString>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace seabass::testing
{

namespace detail
{

inline std::filesystem::path &scratchToRemove()
{
    static std::filesystem::path root;
    return root;
}

inline long long &scratchOwner()
{
    static long long pid = 0;
    return pid;
}

#if defined(_WIN32)
// Removes a tree the way Windows itself reaches it: \?\ prefix, one
// FindFirstFileW per directory, links removed as the name they are and never
// followed. std::filesystem on MinGW spins forever over a path longer than
// MAX_PATH (recursive_directory_iterator and remove_all both), which hung
// save_context_archive_test at exit (its tree holds paths of 332 characters).
// Header-only because 269 tests include this file and most do not link
// infrastructure; infrastructure::removeTreeBestEffort is the same idea.
inline void removeTreeWindows(const std::wstring &dir)
{
    WIN32_FIND_DATAW found;
    HANDLE handle = FindFirstFileW((dir + L"\\*").c_str(), &found);
    if (handle != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = found.cFileName;
            if (name == L"." || name == L"..") {
                continue;
            }
            const std::wstring full = dir + L"\\" + name;
            SetFileAttributesW(full.c_str(), found.dwFileAttributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
            const bool link = (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                if (!link) {
                    removeTreeWindows(full);
                }
                RemoveDirectoryW(full.c_str());
            } else {
                DeleteFileW(full.c_str());
            }
        } while (FindNextFileW(handle, &found) != 0);
        FindClose(handle);
    }
    RemoveDirectoryW(dir.c_str());
}
#endif

inline void removeScratch()
{
#if defined(_WIN32)
    const auto pid = static_cast<long long>(_getpid());
#else
    const auto pid = static_cast<long long>(::getpid());
#endif
    // A forked child inherits the handler; the tree is its parent's.
    if (pid != scratchOwner() || scratchToRemove().empty()) {
        return;
    }
#if defined(_WIN32)
    removeTreeWindows(L"\\\\?\\" +std::filesystem::absolute(scratchToRemove()).lexically_normal().native());
#else
    namespace fs = std::filesystem;
    std::error_code ec;
    // Some tests lock a directory on purpose; unlocked first, or
    // remove_all stops at it.
    for (auto it = fs::recursive_directory_iterator(scratchToRemove(), ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code permEc;
        if (it->is_directory(permEc)) {
            fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, permEc);
        }
    }
    fs::remove_all(scratchToRemove(), ec);
#endif
}

// An environment variable that holds a path. On Windows the process
// environment is wide, and _putenv_s narrows through the ANSI code page,
// so the value goes in through _wputenv_s as the path's own wchar_t.
// Elsewhere the environment is bytes, and a path's are UTF-8.
inline void setPathEnv(const char *name, const std::filesystem::path &value)
{
#if defined(_WIN32)
    const std::wstring wideName(name, name + std::char_traits<char>::length(name));
    _wputenv_s(wideName.c_str(), value.c_str());
#else
    setenv(name, pathToUtf8(value).c_str(), 1);
#endif
}

}  // namespace detail

// Removes the scratch tree when the process exits normally (main returns
// or exit() is called), so a suite run no longer leaves ~190 of them
// behind. A test that fails on an assert or a crash never gets here, and
// its tree stays for the post-mortem; one that reports failure by
// returning non-zero does clean up, so its output has to say enough.
inline void removeOnCleanExit(const std::filesystem::path &root, long long pid)
{
    if (!detail::scratchToRemove().empty()) {
        return;
    }
    detail::scratchToRemove() = root;
    detail::scratchOwner() = pid;
    std::atexit(detail::removeScratch);
}

// The temp directory this test process owns, and nobody else does.
//
// Every test in the tree builds its scratch path from
// fs::temp_directory_path() plus a name derived from the test, which is
// fine until two suites run on one machine at once -- which happens
// routinely here, because more than one working copy of Seabass is
// often being built and tested at the same time. Then both processes
// pick the same directory, one calls remove_all() on it while the other
// is walking it, and the second dies with
//
//     cannot increment recursive directory iterator: No such file or
//     directory
//
// which reads exactly like a bug in whatever was being tested. It cost
// two sessions an evening between them before anyone spotted that the
// failing test changed run to run and the common factor was the clock.
//
// The pid is enough: a scratch tree only has to outlive the process that
// made it. Tests keep their own descriptive names underneath, so a
// leftover directory still says which test left it.
//
// This does not cover $HOME. SEABASS_HOME (set per test by the top-level
// CMakeLists) already sandboxes that side.
inline std::filesystem::path scratchRoot()
{
#if defined(_WIN32)
    const auto pid = static_cast<long long>(_getpid());
#else
    const auto pid = static_cast<long long>(::getpid());
#endif
    std::filesystem::path root = std::filesystem::temp_directory_path() / ("seabass-test-" + std::to_string(pid));
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    removeOnCleanExit(root, pid);
    // Canonical, because production code canonicalises the paths it is
    // handed and tests compare against what they passed in: macOS's temp
    // directory lives under /var, a symlink to /private/var.
    auto canonical = std::filesystem::canonical(root, ec);
    return ec ? root : canonical;
}

// Points SEABASS_HOME at a directory under the test's scratch tree unless
// ctest has already sandboxed it, so a test run by hand can never write
// into the real ~/Seabass. Read every call by seabass_paths, so this
// takes effect immediately.
// An empty SEABASS_HOME for this process, where ctest gave one (<build>/test-home/<test>, emptied once per ctest
// session by the seabass_test_home_reset fixture): a second run in the same session found what the first left
// (stick-trouble-history.tsv made stick_write_errors_test see a worn stick; the metadata store of the first run
// filled the second's). For the tests that need to start from nothing and seed it themselves; not for a binary
// that seeds before it sandboxes (qml_test_main). A home someone gave by hand (not under test-home) is not ours
// to empty.
inline void freshSeabassHome()
{
    if (const char *given = std::getenv("SEABASS_HOME"); given != nullptr) {
        const std::filesystem::path home(given);
        if (home.parent_path().filename() == "test-home") {
            std::error_code ec;
            std::filesystem::remove_all(home, ec);
            std::filesystem::create_directories(home, ec);
        }
    }
}

inline void sandboxSeabassHome(const std::filesystem::path &home)
{
    if (std::getenv("SEABASS_HOME") != nullptr) {
        return;
    }
    detail::setPathEnv("SEABASS_HOME", home);
}

// The settings store. Under SEABASS_HOME, gui/seabass_settings.hpp keeps
// it in config/seabass.ini there, on every platform, and ctest sets
// SEABASS_HOME for every test (#201). What follows is the second belt, for
// a QSettings made some other way, and for a run by hand with no
// SEABASS_HOME set.
//
// QSettings("seabass", "seabass") resolves through the platform's own
// config location, so a test that merely constructs a controller writes
// into the developer's real ~/.config/seabass/seabass.conf. open_folder
// _test did exactly that, four rows a run, for long enough to leave 232
// dead folder rows in one -- every one of them showing up as a card on
// the app's first page, pointing at a /tmp path that no longer existed.
//
// QSettings::setPath(IniFormat, ...) plus setDefaultFormat(IniFormat) is
// what that test had, and on Linux it demonstrably does not redirect:
// straced, the test opens ~/.config/seabass/seabass.conf O_RDWR and
// never opens the scratch path at all. (Why Qt resolves it that way is
// not established here; the trace is.) Moving the environment variable
// the platform itself reads is what does work, and it covers every
// QSettings in the process rather than one format.
//
// It is NOT enough on its own on Windows, where the native store is the
// registry and reads neither variable, so the caller should ALSO force
// IniFormat and a path -- see open_folder_test.cpp. Both belts, because
// each one alone leaves a platform uncovered.
//
// Must be called before the first QSettings is constructed -- Qt caches
// the resolved location per format+scope.
inline void sandboxSettings(const std::filesystem::path &configHome)
{
    std::error_code ec;
    std::filesystem::create_directories(configHome, ec);
#if defined(_WIN32)
    // Only bites once the caller has asked for IniFormat: the Windows
    // native store is the registry, which ignores this entirely.
    detail::setPathEnv("APPDATA", configHome);
#else
    detail::setPathEnv("XDG_CONFIG_HOME", configHome);
#endif
}

// Whether the settings file openSeabassSettings() resolved to is a sandbox
// of this process: config/seabass.ini under SEABASS_HOME when that is set
// (where ctest's per-test home puts it), or under the configHome the test
// handed sandboxSettings(). `fileName` as QSettings::fileName() gives it,
// forward slashes on every platform, so compare with the generic form.
// UTF-8 throughout (utf8_path.hpp): on Windows generic_string() and a path
// made from a narrow char* go through the ANSI code page, as does
// std::getenv(), so the variable is read through Qt where Qt is linked.
inline bool settingsFileIsSandboxed(const std::string &fileName, const std::filesystem::path &configHome)
{
    if (fileName.rfind(seabass::pathToGenericUtf8(configHome), 0) == 0) {
        return true;
    }
#if defined(QT_CORE_LIB)
    const std::string home = qEnvironmentVariable("SEABASS_HOME").toStdString();
#else
    const char *raw = std::getenv("SEABASS_HOME");
    const std::string home = raw != nullptr ? raw : "";
#endif
    if (home.empty()) {
        return false;
    }
    return fileName == seabass::pathToGenericUtf8(seabass::pathFromUtf8(home) / "config" / "seabass.ini");
}

// Bytes Deflate cannot shrink, for tests that need an archive really as
// large as its input: a run of one byte deflates to almost nothing.
// Seeded, so two buffers can differ.
inline std::string incompressible(std::size_t size, std::uint64_t seed = 0x243F6A8885A308D3ull)
{
    std::string out(size, '\0');
    std::uint64_t x = seed;
    for (std::size_t i = 0; i < size; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        out[i] = static_cast<char>(x & 0xff);
    }
    return out;
}


// Fake sticks made of bare folders in the scratch area count as sticks for the writers that make folders
// only on a stick's root (paths::makeFolderOnStick, #308): a test that builds many of them calls this once.
// Not for a test of the rule itself, nor of what happens where a stick was.
inline void everyScratchFolderIsAStick()
{
    seabass::infrastructure::paths::setStickRootRuleForTesting([](const std::filesystem::path &root) {
        std::error_code ec;
        const std::filesystem::path relative = std::filesystem::relative(root, scratchRoot(), ec);
        return !ec && !relative.empty() && *relative.begin() != "..";
    });
}

}  // namespace seabass::testing
