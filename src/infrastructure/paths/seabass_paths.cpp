// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <cstdlib>
#include <cstring>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace seabass::infrastructure::paths
{

namespace
{
constexpr const char *StickDirName = "Seabass";
constexpr const char *BackupsSubdir = "backups";
constexpr const char *CachesSubdir = "caches";
constexpr const char *OrphanedSubdir = "orphaned";
constexpr const char *MetadataSubdir = "metadata";
constexpr const char *FullSubdir = "full";

// An environment variable as a path, or empty when unset or blank. On
// Windows the narrow environment is in the ANSI code page, so a profile
// directory named for an account outside it (a Japanese user name) would
// not survive std::getenv(). _wgetenv() is no better in a process that
// starts through main(): the CRT builds its wide environment lazily by
// converting the narrow one, code page and all. GetEnvironmentVariableW
// reads the OS's own Unicode block. The variable names are ASCII.
fs::path envPath(const char *name)
{
#if defined(_WIN32)
    const std::wstring wideName(name, name + std::strlen(name));
    std::wstring value(MAX_PATH, L'\0');
    DWORD length = ::GetEnvironmentVariableW(wideName.c_str(), value.data(), static_cast<DWORD>(value.size()));
    if (length >= value.size()) {
        value.resize(length);
        length = ::GetEnvironmentVariableW(wideName.c_str(), value.data(), static_cast<DWORD>(value.size()));
    }
    if (length > 0 && length < value.size()) {
        value.resize(length);
        return fs::path(value);
    }
#else
    const char *value = std::getenv(name);
    if (value != nullptr && *value != '\0') {
        return fs::path(value);
    }
#endif
    return {};
}

fs::path homeDirectory()
{
#if defined(_WIN32)
    if (const fs::path profile = envPath("USERPROFILE"); !profile.empty()) {
        return profile;
    }
    const fs::path drive = envPath("HOMEDRIVE");
    const fs::path path = envPath("HOMEPATH");
    if (!drive.empty() && !path.empty()) {
        // "C:" + "\Users\x": concatenation, not operator/, which would
        // put a separator after the drive letter's colon.
        fs::path home = drive;
        home += path;
        return home;
    }
#else
    if (const fs::path home = envPath("HOME"); !home.empty()) {
        return home;
    }
#endif
    // No home is not a situation to invent a path for -- returning "."
    // would scatter Seabass data through whatever directory the process
    // happened to start in.
    return fs::path(".");
}
}  // namespace

FolderIdentity folderIdentityOf(const fs::path &folder) noexcept
{
    FolderIdentity identity;
#if defined(_WIN32)
    HANDLE handle = ::CreateFileW(infrastructure::longPathSafe(folder).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info;
        if (::GetFileInformationByHandle(handle, &info)) {
            identity.device = info.dwVolumeSerialNumber;
            identity.node = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
            identity.known = true;
        }
        ::CloseHandle(handle);
    }
#else
    struct stat info;
    if (::stat(folder.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
        identity.device = static_cast<std::uint64_t>(info.st_dev);
        identity.node = static_cast<std::uint64_t>(info.st_ino);
        identity.known = true;
    }
#endif
    return identity;
}

std::string stickRootForCatalogPath(const std::string &catalogPath)
{
    return pathToUtf8(pathFromUtf8(catalogPath).parent_path());
}

std::string normalStickRoot(const std::string &stickRoot)
{
    fs::path root = pathFromUtf8(stickRoot).lexically_normal();
    // A trailing separator survives lexically_normal() as an empty last
    // element. A bare root has no relative part, and its separator stays.
    if (!root.has_filename() && root.has_relative_path()) {
        root = root.parent_path();
    }
    return pathToUtf8(root);
}

std::string normalStickRootForCatalogPath(const std::string &catalogPath)
{
    return normalStickRoot(pathToUtf8(pathFromUtf8(normalStickRoot(catalogPath)).parent_path()));
}

fs::path stickDir(const fs::path &stickRoot)
{
    return stickRoot / StickDirName;
}

fs::path stickBackupsDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / BackupsSubdir;
}

fs::path stickCachesDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / CachesSubdir;
}

fs::path stickOrphanedDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / OrphanedSubdir;
}

fs::path stickOperationLog(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "seabass.log";
}

fs::path stickPendingDeletions(const fs::path &stickRoot)
{
    return stickOrphanedDir(stickRoot) / "pending-deletions.jsonl";
}

fs::path stickMetadataCache(const fs::path &stickRoot)
{
    return stickCachesDir(stickRoot) / "metadata.jsonl";
}

fs::path stickRekordboxBaseline(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "rekordbox-baseline.tsv.gz";
}

fs::path stickDurationCache(const fs::path &stickRoot)
{
    return stickCachesDir(stickRoot) / "durations.jsonl";
}

fs::path stickSilenceCache(const fs::path &stickRoot)
{
    return stickCachesDir(stickRoot) / "silence.jsonl";
}

namespace
{
fs::path &localRootOverride()
{
    static fs::path value;
    return value;
}
}  // namespace

void setLocalRootOverride(const fs::path &root)
{
    localRootOverride() = root;
}

fs::path localRoot()
{
    if (!localRootOverride().empty()) {
        return localRootOverride();
    }
    // Read every call rather than cached: a test sets it after this
    // translation unit is already loaded.
    if (const fs::path fromEnv = envPath("SEABASS_HOME"); !fromEnv.empty()) {
        return fromEnv;
    }
    return homeDirectory() / "Seabass";
}

fs::path localBackupsDir()
{
    return localRoot() / BackupsSubdir;
}

fs::path localFullBackupsDir()
{
    return localBackupsDir() / FullSubdir;
}

fs::path localMetadataDir()
{
    return localRoot() / MetadataSubdir;
}

fs::path localBrowsedBackupsDir()
{
    return localMetadataDir() / "browsed-backups";
}

fs::path localEngineArtworkDir()
{
    return localMetadataDir() / "engine-artwork";
}

}  // namespace seabass::infrastructure::paths
