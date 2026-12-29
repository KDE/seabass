// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/manage_stick_backups.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/media/volume_label.hpp"

namespace seabass::application
{

// This stick's backup in `directory`, whatever the file is called.
//
// The Back Up page builds its archive path from the stick's LABEL. A
// backup that was given a name is renamed to that name, so the page went
// looking for <label>.zip, found nothing, and reported "no backup of this
// stick yet". The obvious next action then writes a SECOND full archive
// under the label while the named one sits beside it, invisible to the
// page that made it. On a 30 GB stick that is half an hour and 30 GB to
// produce a copy of something that was already there.
//
// Matched on the stick IDENTIFIER, because the name is the thing that has
// changed and the label is what a second stick can share. And only on a
// volume's own identifier, not on label and size, because the caller updates
// what this returns, and an update with another stick drops that stick's
// files from its backup (#243).
//
// `possible`, when given, gets a backup that may be this stick's or that of
// another one with its label, for the page to name and leave alone: one
// recorded under this stick's label and size or its legacyStickIdentifier
// (StickHardwareInfo), or else one with this label and no identifier. The
// first of each. Empty when this stick's own was found.
//
// `undecided`, when given, gets every backup the library has to decide
// about, those in `possible` first: see findByLibrary().
//
// Returns an empty path when nothing matches, which is the ordinary case
// for a stick that has never been backed up.
//
// Opens every archive in the folder to read its manifest, so callers use
// it off the GUI thread and only when the archive at the expected path is
// absent or not certainly this stick's.
inline std::filesystem::path findStickArchive(const std::filesystem::path &directory,
                                                const std::string &stickIdentifier,
                                                const std::string &stickLabel,
                                                const std::string &legacyStickIdentifier = {},
                                                std::filesystem::path *possible = nullptr,
                                                std::vector<std::filesystem::path> *undecided = nullptr)
{
    if (possible != nullptr) {
        possible->clear();
    }
    if (undecided != nullptr) {
        undecided->clear();
    }
    if (directory.empty()) {
        return {};
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) {
        return {};
    }
    BackupStickOptions stick;
    stick.stickIdentifier = stickIdentifier;
    stick.legacyStickIdentifier = legacyStickIdentifier;
    stick.stickLabel = stickLabel;
    std::vector<std::filesystem::path> byIdentifier;
    std::vector<std::filesystem::path> byLabel;
    std::vector<std::filesystem::path> others;  // a volume's own identifier, which this stick did not give
    for (const ManagedStickBackup &backup : ManageStickBackups::list(directory, {})) {
        const StickBackupDescription &d = backup.description;
        if (!d.error.empty()) {
            continue;
        }
        const std::optional<bool> same = identifiersDecide(stick, d.stickIdentifier, d.stickLabel);
        if (same) {
            if (*same) {
                return d.archivePath;
            }
            continue;
        }
        if (!d.stickIdentifier.empty()
            && (d.stickIdentifier == stickIdentifier || d.stickIdentifier == legacyStickIdentifier)) {
            byIdentifier.push_back(d.archivePath);
        } else if (d.stickLabel == stickLabel || infrastructure::media::recordedLabelMayBe(d.stickLabel, stickLabel)) {
            (d.stickIdentifier.empty() ? byLabel : others).push_back(d.archivePath);
        }
    }
    byIdentifier.insert(byIdentifier.end(), byLabel.begin(), byLabel.end());
    if (possible != nullptr && !byIdentifier.empty()) {
        *possible = byIdentifier.front();
    }
    if (undecided != nullptr) {
        byIdentifier.insert(byIdentifier.end(), others.begin(), others.end());
        *undecided = std::move(byIdentifier);
    }
    return {};
}

// The first of `undecided` that holds this stick's library, or an empty
// path. Nothing when the archive at options.archivePath does already, nor
// from "<label> (2).zip" on: the names before it were looked at and passed.
inline std::filesystem::path findByLibrary(BackupStickOptions options,
                                           const std::vector<std::filesystem::path> &undecided)
{
    std::error_code ec;
    if (undecided.empty() || options.laterName
        || (std::filesystem::exists(options.archivePath, ec) && BackupStick::holdsThisStick(options))) {
        return {};
    }
    const std::filesystem::path plain = options.archivePath;
    options.laterName = true;
    for (const std::filesystem::path &candidate : undecided) {
        options.archivePath = candidate;
        if (!std::filesystem::equivalent(plain, candidate, ec) && BackupStick::holdsThisStick(options)) {
            return candidate;
        }
    }
    return {};
}

// Points a run at this stick's backup when `options.archivePath` is not
// that: missing, another stick's, or one that only may be this stick's. One
// with the stick's own identifier goes first; without it, the one that holds
// its library. Set the library readers before this. True when it did.
//
// Without one the path stays. So it does when it is refused, such
// as a write-protected one, and when it is still free and the one found is
// refused: a new backup harms neither.
inline bool takeCertainArchive(BackupStickOptions &options)
{
    if (!refusalFor(options.archivePath, ArchiveAction::Update).empty()) {
        return false;
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(options.archivePath, ec);
    if (exists) {
        const StickBackupDescription there = RestoreStickBackup::describe(options.archivePath);
        if (!there.error.empty() || identifiersDecide(options, there.stickIdentifier, there.stickLabel).value_or(false)) {
            return false;
        }
    }
    std::vector<std::filesystem::path> undecided;
    std::filesystem::path found =
        findStickArchive(options.archivePath.parent_path(), options.stickIdentifier, options.stickLabel,
                         options.legacyStickIdentifier, nullptr, &undecided);
    if (found.empty()) {
        found = findByLibrary(options, undecided);
    }
    if (found.empty() || (!exists && !refusalFor(found, ArchiveAction::Update).empty())) {
        return false;
    }
    options.archivePath = found;
    options.laterName = true;
    return true;
}

}  // namespace seabass::application
