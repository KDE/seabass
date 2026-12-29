// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/manage_stick_backups.hpp"

#include <algorithm>
#include <memory>
#include <system_error>

#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/vacuum_stick_backup.hpp"
#include "domain/library_fingerprint.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;

namespace
{

bool samePath(const fs::path &a, const fs::path &b)
{
    if (a.empty() || b.empty()) {
        return false;
    }
    std::error_code ec;
    if (fs::equivalent(a, b, ec) && !ec) {
        return true;
    }
    return a.lexically_normal() == b.lexically_normal();
}

}  // namespace

std::vector<ManagedStickBackup> ManageStickBackups::list(const fs::path &directory, const fs::path &currentArchive)
{
    std::vector<ManagedStickBackup> backups;
    if (directory.empty()) {
        return backups;
    }
    // The vacuum figure comes from the archive describeAll() already has
    // open, through the same settled view, not from a second open.
    for (StickBackupDescription &description : RestoreStickBackup::describeAll(directory, true)) {
        ManagedStickBackup backup;
        backup.isCurrentStick = samePath(description.archivePath, currentArchive);
        if (description.error.empty()) {
            if (auto fingerprint = domain::LibraryFingerprint::parse(description.libraryFingerprint)) {
                backup.trackCount = fingerprint->trackCount;
                backup.playlistCount = fingerprint->playlistCount;
            }
            backup.vacuumReclaimableBytes = description.vacuumReclaimableBytes;
            backup.vacuumSuggested = description.vacuumSuggested;
        }
        // One sentence for both where vacuuming is refused too.
        backup.deleteRefusal = refusalFor(description.archivePath, description.vacuumRefusal.empty()
                                                                       ? ArchiveAction::Delete
                                                                       : ArchiveAction::VacuumOrDelete);
        backup.description = std::move(description);
        backups.push_back(std::move(backup));
    }
    // describeAll's order (readable newest first, unreadable last) within
    // each half.
    std::stable_partition(backups.begin(), backups.end(),
                          [](const ManagedStickBackup &backup) { return backup.isCurrentStick; });
    return backups;
}

DeleteStickBackupResult ManageStickBackups::remove(const fs::path &archivePath, const std::function<bool()> &stillTheOne)
{
    DeleteStickBackupResult result;
    // Before the lock file is made or anything is removed.
    result.message = refusalFor(archivePath, ArchiveAction::Delete);
    if (!result.message.empty()) {
        result.status = DeleteStickBackupResult::Status::Refused;
        return result;
    }
    std::error_code ec;
    const std::string goneMessage = "The backup " + pathToUtf8(archivePath.filename()) + " is no longer there.";
    const fs::path journalPath = infrastructure::stick_backup::journal::journalPathFor(archivePath);
    const bool gone = fs::status(archivePath, ec).type() == fs::file_type::not_found;
    if (gone && !fs::exists(journalPath, ec) && !ec) {
        result.status = DeleteStickBackupResult::Status::Gone;
        result.message = goneMessage;
        return result;
    }
    if (!gone && !fs::is_regular_file(archivePath, ec)) {
        result.message = "Could not delete " + pathToUtf8(archivePath.filename()) + ": "
            + (ec ? ec.message() : std::string("it is not a file"));
        return result;
    }

    const fs::path lockPath = infrastructure::stick_backup::journal::lockPathFor(archivePath);
    std::unique_ptr<infrastructure::backup::StickWriteLock> lock;
    try {
        lock = std::make_unique<infrastructure::backup::StickWriteLock>(lockPath);
    } catch (const infrastructure::backup::StickBusyError &) {
        result.status = DeleteStickBackupResult::Status::Busy;
        result.message = "Something is writing to " + pathToUtf8(archivePath.filename())
            + " right now (a backup, a restore, a compaction or a vacuum). Delete it once that has finished.";
        return result;
    } catch (const std::exception &e) {
        result.message = std::string("Could not lock the backup to delete it: ") + e.what();
        return result;
    }

    // Still gone, now that the lock is held: otherwise a backup was made
    // here meanwhile, and the journal may be its own.
    if (gone && fs::status(archivePath, ec).type() == fs::file_type::not_found) {
        fs::remove(journalPath, ec);
        std::error_code damagedEc;
        fs::remove(infrastructure::stick_backup::journal::damagedListPathFor(archivePath), damagedEc);
        result.status = ec ? DeleteStickBackupResult::Status::Failed : DeleteStickBackupResult::Status::Gone;
        result.message = goneMessage;
        if (ec) {
            result.message += " Could not remove " + pathToUtf8(journalPath.filename()) + ", which it left behind: " + ec.message();
        }
        return result;
    }
    if (gone) {
        result.status = DeleteStickBackupResult::Status::Busy;
        result.message = "A backup was just made as " + pathToUtf8(archivePath.filename()) + ", so it was not deleted.";
        return result;
    }

    if (stillTheOne && !stillTheOne()) {
        result.status = DeleteStickBackupResult::Status::Changed;
        result.message = pathToUtf8(archivePath.filename()) + " was written again meanwhile, so it was not deleted. Look at "
            "it again before you delete it.";
        return result;
    }

    if (!fs::remove(archivePath, ec) || ec) {
        result.message = "Could not delete " + pathToUtf8(archivePath.filename()) + ": "
            + (ec ? ec.message() : std::string("it is no longer there"));
        return result;
    }
    // The journal goes too: left behind, the next backup under this name
    // would try to recover an archive that is no longer there. The vacuum's
    // leftovers go with it: a .vacuuming copy that never got renamed over
    // and a .vacuum-work folder from a run that stopped part-way.
    std::error_code ignored;
    fs::remove(journalPath, ignored);
    fs::remove(infrastructure::stick_backup::journal::damagedListPathFor(archivePath), ignored);  // its list of damaged files too
    fs::remove(VacuumStickBackup::temporaryPathFor(archivePath), ignored);
    // Never through a link: removed as a name in the archive's own folder,
    // taken from the absolute path (a relative name has an empty parent,
    // which would make this a silent no-op).
    const fs::path archiveAbsolute = fs::absolute(archivePath, ignored);
    const fs::path workDir = VacuumStickBackup::workingPathFor(archiveAbsolute);
    const infrastructure::TreeRemoval workRemoval =
        ignored ? infrastructure::TreeRemoval{0, ignored, archivePath}
                : infrastructure::removeTree(workDir, archiveAbsolute.parent_path());
    if (!workRemoval.ok()) {
        result.message = "The backup was deleted, but a vacuum's working folder beside it stayed: " + workRemoval.why()
                         + ". Delete " + pathToUtf8(VacuumStickBackup::workingPathFor(archivePath).filename())
                         + " yourself if it is still there.";
    }
    // The lock file stays. Removing a lock file is how two writers end up
    // holding "the" lock at once -- one on the unlinked file, one on a new
    // one -- and on Windows a held lock file cannot be removed at all. The
    // next backup under this name takes it again.
    result.status = DeleteStickBackupResult::Status::Deleted;
    return result;
}

}  // namespace seabass::application
