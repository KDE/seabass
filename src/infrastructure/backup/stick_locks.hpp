// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

// The on-stick names every write path shares, and the one way to take
// the per-stick write lock for a set of directories. Qt-free so the CLI
// can use the exact same helpers as the GUI.
namespace seabass::infrastructure::backup
{

inline constexpr const char *WriteLockName = ".write.lock";

// A catalog path is the "PIONEER" or "Engine Library" folder; the stick
// root is its parent.
inline std::string stickRootForCatalogPath(const std::string &catalogPath)
{
    return paths::stickRootForCatalogPath(catalogPath);
}

inline std::string backupDirForStickRoot(const std::string &stickRoot)
{
    return pathToUtf8(paths::stickBackupsDir(pathFromUtf8(stickRoot)));
}

// The stick root of a backups folder spelled as backupDirForStickRoot() makes it, "<root>/Seabass/backups"
// (trailing separators allowed); empty for any other spelling (then it is not known to be on a stick). A
// backup that carries its stick root (UndoableBackup::stickRoot) does not need this.
inline std::string stickRootForBackupDir(const std::string &backupDir)
{
    std::filesystem::path dir = pathFromUtf8(backupDir);
    // "<root>/Seabass/backups/" has an empty last name: the folder is the one before it.
    while (!dir.empty() && dir.filename().empty() && dir.has_relative_path()) {
        dir = dir.parent_path();
    }
    const std::filesystem::path seabass = dir.parent_path();
    if (dir.filename() != "backups" || seabass.filename() != "Seabass") {
        return {};
    }
    return pathToUtf8(seabass.parent_path());
}

inline std::string backupDirForCatalogPath(const std::string &catalogPath)
{
    return backupDirForStickRoot(stickRootForCatalogPath(catalogPath));
}

inline std::string operationLogForStickRoot(const std::string &stickRoot)
{
    return pathToUtf8(paths::stickOperationLog(pathFromUtf8(stickRoot)));
}

inline std::string writeLockPathForBackupDir(const std::string &backupDir)
{
    return pathToUtf8(pathFromUtf8(backupDir) / WriteLockName);
}

// Acquires one StickWriteLock per distinct directory (sorted first so two
// concurrent multi-lock callers always acquire in the same order, and
// deduped so locking the same directory twice, e.g. rekordbox and
// OneLibrary sharing one stick root's Seabass/backups, never self-
// deadlocks). Held for the caller's whole scope via RAII. Throws
// StickBusyError if any of them is held elsewhere.
inline std::vector<std::unique_ptr<StickWriteLock>> acquireStickLocks(std::vector<std::string> backupDirs)
{
    std::sort(backupDirs.begin(), backupDirs.end());
    backupDirs.erase(std::unique(backupDirs.begin(), backupDirs.end()), backupDirs.end());
    std::vector<std::unique_ptr<StickWriteLock>> locks;
    locks.reserve(backupDirs.size());
    for (const auto &dir : backupDirs) {
        locks.push_back(std::make_unique<StickWriteLock>(pathFromUtf8(writeLockPathForBackupDir(dir))));
    }
    return locks;
}

}  // namespace seabass::infrastructure::backup
