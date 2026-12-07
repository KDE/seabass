// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <string>

#include "application/use_cases/manage_stick_backups.hpp"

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
// changed and the label is what a second stick can share. And only on the
// current one, because the caller updates what this returns, and an update
// with another stick drops that stick's files from its backup (#243).
//
// `possible`, when given, gets a backup that may be this stick's or that of
// another one with its label, for the page to name and leave alone: one
// recorded under legacyStickIdentifier (StickHardwareInfo, label + capacity
// on Linux), or else one with this label and no identifier. The first of
// each, since nothing distinguishes two of them. Empty when this stick's
// own was found.
//
// Returns an empty path when nothing matches, which is the ordinary case
// for a stick that has never been backed up.
//
// Opens every archive in the folder to read its manifest, so callers use
// it off the GUI thread and only when the expected path is absent: an
// archive that IS at the expected path is this stick's by construction.
inline std::filesystem::path findStickArchive(const std::filesystem::path &directory,
                                                const std::string &stickIdentifier,
                                                const std::string &stickLabel,
                                                const std::string &legacyStickIdentifier = {},
                                                std::filesystem::path *possible = nullptr)
{
    if (possible != nullptr) {
        possible->clear();
    }
    if (directory.empty()) {
        return {};
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) {
        return {};
    }
    std::filesystem::path byLegacy;
    std::filesystem::path byLabel;
    for (const ManagedStickBackup &backup : ManageStickBackups::list(directory, {})) {
        const StickBackupDescription &d = backup.description;
        if (!d.error.empty()) {
            continue;
        }
        if (!stickIdentifier.empty() && d.stickIdentifier == stickIdentifier) {
            return d.archivePath;
        }
        if (!legacyStickIdentifier.empty() && d.stickIdentifier == legacyStickIdentifier && byLegacy.empty()) {
            byLegacy = d.archivePath;
        }
        if (d.stickIdentifier.empty() && d.stickLabel == stickLabel && byLabel.empty()) {
            byLabel = d.archivePath;
        }
    }
    if (possible != nullptr) {
        *possible = byLegacy.empty() ? byLabel : byLegacy;
    }
    return {};
}

}  // namespace seabass::application
