// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/vacuum_stick_backup.hpp"

#include <memory>
#include <system_error>

#include "application/human_bytes.hpp"
#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/archive_rewrite.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/stick_backup/archive_compactor.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/archive_vacuum.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;

using infrastructure::backup::availableBytes;
using namespace infrastructure::stick_backup;

namespace
{

// The biggest database set in the archive (main plus its sidecars). The
// working folder beside the archive holds one set at a time: the unpacked
// set and the compacted copy VACUUM INTO writes straight to its output
// file, and the set's folder is removed as soon as its entry is packed,
// before the next set is unpacked. Two copies of the largest set at most,
// so the free-space preflight counts it twice.
std::uint64_t largestDatabaseSetBytes(const Zip64Reader &reader)
{
    std::uint64_t largest = 0;
    for (const CentralEntry &entry : reader.entries()) {
        if (entry.isDirectory || !entry.name.ends_with(".db")) {
            continue;
        }
        std::uint64_t setBytes = entry.size;
        for (const char *suffix : {"-wal", "-journal", "-shm"}) {
            if (auto side = reader.findEntry(entry.name + suffix)) {
                setBytes += reader.entries()[*side].size;
            }
        }
        largest = std::max(largest, setBytes);
    }
    return largest;
}

}  // namespace

fs::path VacuumStickBackup::temporaryPathFor(const fs::path &archivePath)
{
    fs::path temp = archivePath;
    temp += ".vacuuming";
    return temp;
}

fs::path VacuumStickBackup::workingPathFor(const fs::path &archivePath)
{
    fs::path work = archivePath;
    work += ".vacuum-work";
    return work;
}

VacuumPreflight VacuumStickBackup::preflight(const fs::path &archivePath, std::uint64_t freeSpaceMarginBytes)
{
    VacuumPreflight result;
    result.refused = refusalFor(archivePath, ArchiveAction::Vacuum);
    if (!result.refused.empty()) {
        // Nothing reclaimable: it is never vacuumed. Not opened either: a
        // junction named like a backup is a folder, which no read takes.
        return result;
    }
    OpenedForRewrite opened;
    if (!opened.open(archivePath, false, "vacuum")) {
        result.error = opened.error;
        return result;
    }
    VacuumSpaceReport report = vacuumableSpace(*opened.reader, *opened.manifest);
    result.archiveBytes = report.archiveBytes;
    result.sqliteFreeBytes = report.sqliteFreeBytes;
    result.deadBytes = report.deadBytes;
    result.reclaimableBytes = report.reclaimableBytes;
    result.suggested = report.suggested;
    // The rewrite is compaction with the databases smaller: the compacted
    // size minus the freelist bytes, which VACUUM removes page-exact. The
    // working folder beside the archive additionally holds the largest
    // database set unpacked and its compacted copy (see
    // largestDatabaseSetBytes).
    const std::uint64_t compacted = compactedArchiveSize(*opened.reader);
    result.estimatedBytes = compacted > report.sqliteFreeBytes ? compacted - report.sqliteFreeBytes : 0;
    result.requiredFreeBytes = result.estimatedBytes + 2 * largestDatabaseSetBytes(*opened.reader) + freeSpaceMarginBytes;
    result.availableFreeBytes = availableBytes(archivePath.parent_path());
    result.enoughFreeSpace = result.availableFreeBytes && *result.availableFreeBytes >= result.requiredFreeBytes;
    return result;
}

VacuumOutcome VacuumStickBackup::execute(const VacuumStickBackupOptions &options)
{
    VacuumOutcome outcome;
    // Before anything touches the archive or the folder around it.
    outcome.message = refusalFor(options.archivePath, ArchiveAction::Vacuum);
    if (!outcome.message.empty()) {
        outcome.status = VacuumOutcome::Status::Refused;
        return outcome;
    }
    // Held for the whole call, before the recovering open below, so a
    // concurrent BackupStick/RestoreStickBackup/CompactStickBackup/another
    // vacuum on the same archive is excluded from its very first touch.
    std::unique_ptr<infrastructure::backup::StickWriteLock> lock;
    try {
        lock = std::make_unique<infrastructure::backup::StickWriteLock>(
            journal::lockPathFor(options.archivePath));
    } catch (const infrastructure::backup::StickBusyError &e) {
        outcome.message = e.what();
        return outcome;
    } catch (const std::exception &e) {
        outcome.message = std::string("could not lock the backup: ") + e.what();
        return outcome;
    }
    const fs::path tempPath = temporaryPathFor(options.archivePath);
    // The working folder sits beside the archive; it is removed only as a
    // name in the archive's folder, never through a link on the way. That
    // folder is taken from the absolute path: a bare relative name has an
    // empty parent, and every best-effort removal would quietly do nothing.
    std::error_code absoluteEc;
    const fs::path archiveAbsolute = fs::absolute(options.archivePath, absoluteEc);
    if (absoluteEc || archiveAbsolute.empty()) {
        outcome.message = "Could not tell which folder the backup " + pathToUtf8(options.archivePath)
                          + " is in: " + absoluteEc.message() + ". Nothing was changed; try again.";
        return outcome;
    }
    const fs::path workDir = workingPathFor(archiveAbsolute);
    const fs::path workParent = archiveAbsolute.parent_path();
    std::error_code ec;
    fs::remove(tempPath, ec);      // a previous attempt that never finished
    (void) infrastructure::removeTreeBestEffort(workDir, workParent);   // one that crashed mid-unpack

    OpenedForRewrite opened;
    if (!opened.open(options.archivePath, true, "vacuum")) {
        outcome.message = opened.error;
        return outcome;
    }
    VacuumSpaceReport report = vacuumableSpace(*opened.reader, *opened.manifest);
    outcome.bytesBefore = report.archiveBytes;
    const std::uint64_t compacted = compactedArchiveSize(*opened.reader);
    const std::uint64_t estimatedBytes = compacted > report.sqliteFreeBytes ? compacted - report.sqliteFreeBytes : 0;
    outcome.requiredFreeBytes = estimatedBytes + 2 * largestDatabaseSetBytes(*opened.reader) + options.freeSpaceMarginBytes;
    outcome.availableFreeBytes = availableBytes(options.archivePath.parent_path());
    if (report.reclaimableBytes == 0) {
        outcome.status = VacuumOutcome::Status::NothingToReclaim;
        outcome.bytesAfter = report.archiveBytes;
        return outcome;
    }
    if (!outcome.availableFreeBytes || *outcome.availableFreeBytes < outcome.requiredFreeBytes) {
        outcome.status = VacuumOutcome::Status::NotEnoughSpace;
        outcome.message = "Vacuuming needs " + humanBytes(outcome.requiredFreeBytes) + " free, "
                          + (outcome.availableFreeBytes ? humanBytes(*outcome.availableFreeBytes) + " available."
                                                        : "and the free space could not be measured.");
        return outcome;
    }

    // Beside the archive, not in the system temp: /tmp is RAM on most
    // Linux desktops, and the unpacked database set and its vacuumed copy
    // are full-size.
    try {
        {
            PosixArchiveFile temp(tempPath, PosixArchiveFile::OpenMode::ReadWrite);
            VacuumResult result = vacuumArchive(*opened.reader, *opened.manifest, temp, workDir, options.cancel, options.onProgress);
            if (result.cancelled) {
                outcome.status = VacuumOutcome::Status::Cancelled;
                outcome.bytesAfter = report.archiveBytes;
            } else {
                temp.barrier();
                std::string verifyError;
                // Cancellable between entries: closing the window during
                // the check of a large new archive waits for one entry's
                // check at most.
                if (!verifyArchiveTail(temp, 0, &verifyError, &options.cancel)) {
                    if (!options.cancel.cancelled()) {
                        throw ArchiveFormatError("the vacuumed copy did not verify: " + verifyError);
                    }
                    outcome.status = VacuumOutcome::Status::Cancelled;
                    outcome.bytesAfter = report.archiveBytes;
                } else {
                    outcome.bytesAfter = temp.size();
                    outcome.databasesVacuumed = result.databasesVacuumed;
                }
            }
        }
        if (outcome.status == VacuumOutcome::Status::Cancelled) {
            fs::remove(tempPath, ec);
            (void) infrastructure::removeTreeBestEffort(workDir, workParent);
            return outcome;
        }
    } catch (const std::exception &e) {
        fs::remove(tempPath, ec);
        (void) infrastructure::removeTreeBestEffort(workDir, workParent);
        outcome.message = e.what();
        return outcome;
    }

    // Close our handles before the rename (Windows refuses to replace an
    // open file; POSIX does not care but there is no reason to keep them).
    opened.reader.reset();
    opened.archive.reset();
    opened.journal.reset();
    // Asked again: protected, or made a link, while the copy was written.
    outcome.message = refusalFor(options.archivePath, ArchiveAction::Vacuum);
    if (!outcome.message.empty()) {
        fs::remove(tempPath, ec);
        (void) infrastructure::removeTreeBestEffort(workDir, workParent);
        outcome.status = VacuumOutcome::Status::Refused;
        outcome.bytesAfter = report.archiveBytes;
        return outcome;
    }
    // Said with the outcome when the drive did not confirm it: replaced all
    // the same, there is no old one to go back to (#576).
    if (replaceArchive(tempPath, options.archivePath, outcome.message) == ArchiveReplaced::No) {
        fs::remove(tempPath, ec);
        (void) infrastructure::removeTreeBestEffort(workDir, workParent);
        return outcome;
    }
    (void) infrastructure::removeTreeBestEffort(workDir, workParent);
    // A -wal folded into the main file can make the archive bigger; that
    // is nothing reclaimed, not a huge negative number.
    outcome.reclaimedBytes = outcome.bytesBefore > outcome.bytesAfter ? outcome.bytesBefore - outcome.bytesAfter : 0;
    outcome.status = VacuumOutcome::Status::Vacuumed;
    return outcome;
}

}  // namespace seabass::application
