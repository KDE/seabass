// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/compact_stick_backup.hpp"

#include <memory>
#include <system_error>

#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/archive_rewrite.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/stick_backup/archive_compactor.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_stats.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;

// One measurement of free space for the whole write side: stick_space.hpp
// answers 0 for a volume it cannot ask, which every caller here already
// treats as "do not refuse on a guess".
using infrastructure::backup::availableBytes;
using namespace infrastructure::stick_backup;

fs::path CompactStickBackup::temporaryPathFor(const fs::path &archivePath)
{
    fs::path temp = archivePath;
    temp += ".compacting";
    return temp;
}

CompactionPreflight CompactStickBackup::preflight(const fs::path &archivePath, std::uint64_t freeSpaceMarginBytes)
{
    CompactionPreflight result;
    result.refused = refusalFor(archivePath, ArchiveAction::Compact);
    if (!result.refused.empty()) {
        return result;
    }
    OpenedForRewrite opened;
    if (!opened.open(archivePath, false, "compact")) {
        result.error = opened.error;
        return result;
    }
    DeadSpaceReport report = deadSpace(*opened.reader);
    result.archiveBytes = report.fileSize;
    result.liveBytes = report.liveBytes + report.overheadBytes;
    result.deadBytes = report.deadBytes;
    result.deadRatio = report.deadRatio();
    result.suggested = shouldSuggestCompaction(report);
    result.compactedBytes = compactedArchiveSize(*opened.reader);
    result.reclaimableBytes = report.fileSize > result.compactedBytes ? report.fileSize - result.compactedBytes : 0;
    result.requiredFreeBytes = result.compactedBytes + freeSpaceMarginBytes;
    result.availableFreeBytes = availableBytes(archivePath.parent_path());
    result.enoughFreeSpace = result.availableFreeBytes && *result.availableFreeBytes >= result.requiredFreeBytes;
    return result;
}

CompactionOutcome CompactStickBackup::execute(const CompactStickBackupOptions &options)
{
    CompactionOutcome outcome;
    // Before anything touches the archive or the folder around it.
    outcome.message = refusalFor(options.archivePath, ArchiveAction::Compact);
    if (!outcome.message.empty()) {
        outcome.status = CompactionOutcome::Status::Refused;
        return outcome;
    }
    // Held for the whole call, before the recovering open below: this
    // always recovers (unlike a restore's preview), so it must exclude a
    // concurrent BackupStick/RestoreStickBackup/another compaction on the
    // same archive from its very first touch of the file.
    std::unique_ptr<infrastructure::backup::StickWriteLock> lock;
    try {
        lock = std::make_unique<infrastructure::backup::StickWriteLock>(
            journal::lockPathFor(options.archivePath));
    } catch (const infrastructure::backup::StickBusyError &e) {
        outcome.message = e.what();
        return outcome;
    } catch (const std::exception &e) {
        // A lock that could not be created rather than one somebody
        // else holds. Compaction rewrites the archive, so a folder it
        // cannot write to ends this here -- reported, not thrown.
        outcome.message = std::string("could not lock the backup: ") + e.what();
        return outcome;
    }
    const fs::path tempPath = temporaryPathFor(options.archivePath);
    std::error_code ec;
    fs::remove(tempPath, ec);  // a previous attempt that never finished

    OpenedForRewrite opened;
    if (!opened.open(options.archivePath, true, "compact")) {
        outcome.message = opened.error;
        return outcome;
    }
    DeadSpaceReport report = deadSpace(*opened.reader);
    outcome.bytesBefore = report.fileSize;
    const std::uint64_t compactedBytes = compactedArchiveSize(*opened.reader);
    outcome.requiredFreeBytes = compactedBytes + options.freeSpaceMarginBytes;
    outcome.availableFreeBytes = availableBytes(options.archivePath.parent_path());
    // Dead bytes alone do not make a smaller file: the rewritten central
    // directory can outgrow a sliver of dead space.
    if (report.deadBytes == 0 || compactedBytes >= report.fileSize) {
        outcome.status = CompactionOutcome::Status::NothingToReclaim;
        outcome.bytesAfter = report.fileSize;
        return outcome;
    }
    if (!outcome.availableFreeBytes || *outcome.availableFreeBytes < outcome.requiredFreeBytes) {
        outcome.status = CompactionOutcome::Status::NotEnoughSpace;
        outcome.message = "compacting needs " + std::to_string(outcome.requiredFreeBytes) + " bytes free, "
                          + (outcome.availableFreeBytes ? std::to_string(*outcome.availableFreeBytes) + " available"
                                                        : "and the free space could not be measured");
        return outcome;
    }

    try {
        {
            PosixArchiveFile temp(tempPath, PosixArchiveFile::OpenMode::ReadWrite);
            CompactionResult result = compactArchive(*opened.reader, *opened.manifest, temp, options.cancel, options.onProgress);
            if (result.cancelled) {
                outcome.status = CompactionOutcome::Status::Cancelled;
                outcome.bytesAfter = report.fileSize;
            } else {
                temp.barrier();
                std::string verifyError;
                if (!verifyArchiveTail(temp, 0, &verifyError)) {
                    throw ArchiveFormatError("the compacted copy did not verify: " + verifyError);
                }
                outcome.bytesAfter = temp.size();
            }
        }
        if (outcome.status == CompactionOutcome::Status::Cancelled) {
            fs::remove(tempPath, ec);
            return outcome;
        }
    } catch (const std::exception &e) {
        fs::remove(tempPath, ec);
        outcome.message = e.what();
        return outcome;
    }

    // Close our handles before the rename (Windows refuses to replace an
    // open file; POSIX does not care but there is no reason to keep them).
    opened.reader.reset();
    opened.archive.reset();
    opened.journal.reset();
    // Asked again: protected, or made a link, while the copy was written.
    outcome.message = refusalFor(options.archivePath, ArchiveAction::Compact);
    if (!outcome.message.empty()) {
        fs::remove(tempPath, ec);
        outcome.status = CompactionOutcome::Status::Refused;
        outcome.bytesAfter = report.fileSize;
        return outcome;
    }
    // Said with the outcome when the drive did not confirm it: replaced all
    // the same, there is no old one to go back to (#576).
    if (replaceArchive(tempPath, options.archivePath, outcome.message) == ArchiveReplaced::No) {
        fs::remove(tempPath, ec);
        return outcome;
    }
    outcome.status = CompactionOutcome::Status::Compacted;
    return outcome;
}

}  // namespace seabass::application
