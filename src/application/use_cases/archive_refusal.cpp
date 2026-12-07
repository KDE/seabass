// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/archive_refusal.hpp"

#include "infrastructure/long_paths.hpp"

namespace seabass::application
{

std::function<std::error_code(const std::filesystem::path &, ArchiveCheck)> archiveCheckErrorForTesting;

namespace
{

// What each action says. A hint is the way out, after the refusal.
struct Wording
{
    const char *notDone;
    const char *linkHint = "";
    const char *writeProtectedHint = "";
    const char *otherUserHint = "";
};

Wording wordingFor(ArchiveAction action)
{
    switch (action) {
    case ArchiveAction::Vacuum: return {"vacuumed"};
    case ArchiveAction::Compact: return {"compacted"};
    case ArchiveAction::Update:
        return {"updated",
                " Give this backup another name to start a new one, or put the real file in the backup folder.",
                " Remove the write protection, or give this backup another name to start a new one.",
                " Give this backup another name to start a new one."};
    case ArchiveAction::CloneUpdate:
        return {"updated", " Put the real file in the backup folder and try again.",
                " Remove the write protection and try again."};
    case ArchiveAction::Delete:
        return {"deleted", "", " Remove the write protection first if you want to delete it."};
    case ArchiveAction::DeleteDamaged:
        return {"deleted", " Remove the link yourself in the backup folder, then back up again.",
                " Remove the write protection, delete it from Manage Backups, then back up again.",
                " Once that user has removed it, back up again."};
    case ArchiveAction::VacuumOrDelete:
        return {"vacuumed or deleted", "", " Remove the write protection first if you want to delete it."};
    case ArchiveAction::Recover: return {"rolled back"};
    case ArchiveAction::Rename: return {"renamed"};
    }
    return {"changed"};
}

}  // namespace

std::string refusalFor(const std::filesystem::path &archivePath, ArchiveAction action)
{
    const Wording wording = wordingFor(action);
    const std::string notDone = std::string(", so it is not ") + wording.notDone + ".";

    std::error_code ec;
    const bool link = infrastructure::isSymlinkOrJunction(archivePath, ec);
    if (!ec && archiveCheckErrorForTesting) {
        ec = archiveCheckErrorForTesting(archivePath, ArchiveCheck::Link);
    }
    if (ec) {
        return "Seabass could not check whether this backup is a link (" + ec.message() + ")" + notDone;
    }
    if (link) {
        return "This backup is a link to another file" + notDone + wording.linkHint;
    }

    const bool writeProtected = infrastructure::isWriteProtectedFile(archivePath, ec);
    if (!ec && archiveCheckErrorForTesting) {
        ec = archiveCheckErrorForTesting(archivePath, ArchiveCheck::WriteProtection);
    }
    if (ec) {
        return "Seabass could not check whether this backup is write-protected (" + ec.message() + ")" + notDone;
    }
    if (writeProtected && infrastructure::belongsToAnotherUser(archivePath)) {
        return "This backup belongs to another user" + notDone + wording.otherUserHint;
    }
    if (writeProtected) {
        return "This backup is write-protected" + notDone + wording.writeProtectedHint;
    }
    return {};
}

}  // namespace seabass::application
