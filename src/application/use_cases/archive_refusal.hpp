// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <system_error>

namespace seabass::application
{

// What is about to be done to a full stick backup's archive.
enum class ArchiveAction
{
    Vacuum,
    Compact,
    Update,
    CloneUpdate,  // the update a clone starts with, which takes no other name
    Delete,
    DeleteDamaged,    // Delete, with how to start again after a damaged one
    VacuumOrDelete,   // both in one sentence, for a row that offers both
    Recover,  // roll an unfinished update back; a restore then only reads
    Rename,   // to the name stored in it; skipped without a word
};

// Why `action` is not done to the backup at `archivePath`, as a sentence
// for the person, or empty. Asked before the archive, its journal or its
// lock file is touched, with the path as listed: a resolved path no longer
// shows the link.
//
// - A symlink or a junction: a rewrite ends in a rename that replaces the
//   link with a file, and an update writes into (and re-permissions) a
//   file somewhere else. A backup inside a linked folder is a file of its
//   own, and so are other reparse points (OneDrive, deduplication).
// - A write-protected file: the release rig keeps its reference backups
//   read-only, and a rename or a delete only needs a writable folder, so
//   the protection would not hold on its own.
//   Another user's file says that instead: its protection is not this
//   user's to remove.
// - One where the system could not say: not touched either, and the
//   sentence says that it could not be checked.
//
// Nothing at the path is no refusal: a first backup creates it.
std::string refusalFor(const std::filesystem::path &archivePath, ArchiveAction action);

// Tests only: an error here makes that check act as one the system could
// not answer. Unset in every real run.
enum class ArchiveCheck
{
    Link,
    WriteProtection,
};
extern std::function<std::error_code(const std::filesystem::path &, ArchiveCheck)> archiveCheckErrorForTesting;

}  // namespace seabass::application
