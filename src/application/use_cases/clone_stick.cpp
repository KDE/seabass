// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/clone_stick.hpp"

#include "application/target_look.hpp"
#include "application/use_cases/archive_refusal.hpp"

#include <memory>
#include <system_error>
#include <utility>

#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;

// One measurement of free space for the whole write side: stick_space.hpp
// answers 0 for a volume it cannot ask, which every caller here already
// treats as "do not refuse on a guess".
using infrastructure::backup::availableBytes;

namespace
{

bool sameLocation(const fs::path &a, const fs::path &b)
{
    std::error_code ec;
    if (fs::equivalent(a, b, ec)) {
        return true;
    }
    return a.lexically_normal() == b.lexically_normal();
}

BackupStickOptions backupOptionsFor(const CloneStickOptions &options)
{
    BackupStickOptions backup = options.backup;
    backup.cancel = options.cancel;
    backup.onProgress = {};
    if (options.onProgress) {
        backup.onProgress = [&options](const BackupProgress &progress) {
            CloneProgress clone;
            clone.stage = CloneProgress::Stage::Backup;
            clone.backup = progress;
            options.onProgress(clone);
        };
    }
    return backup;
}

RestoreOptions restoreOptionsFor(const CloneStickOptions &options)
{
    RestoreOptions restore;
    restore.archivePath = options.backup.archivePath;
    restore.targetRoot = options.targetRoot;
    restore.exact = options.exact;
    restore.isCopy = true;
    restore.targetRefusal = options.targetRefusal;
    restore.targetIdentity = options.targetIdentity;
    restore.targetSerial = options.targetSerial;
    restore.onFlushFailed = options.onFlushFailed;
    restore.onFirstWrite = options.onFirstWrite;
    restore.onPulledWhileWriting = options.onPulledWhileWriting;
    restore.cancel = options.cancel;
    restore.libraryCheck = options.libraryCheck;
    restore.targetLabel = options.targetLabel;
    // A clone's target is always a stick, labelled or not.
    restore.targetIsStick = true;
    restore.namesAsStored = true;
    restore.freeSpaceMarginBytes = options.freeSpaceMarginBytes;
    if (options.onProgress) {
        restore.onProgress = [&options](const RestoreProgress &progress) {
            CloneProgress clone;
            clone.stage = CloneProgress::Stage::Restore;
            clone.restore = progress;
            options.onProgress(clone);
        };
    }
    return restore;
}

// A clone takes no typed name, so there is no other name to offer: the file
// has to make way.
constexpr const char *MakeWay = " Give that file another name in the backup folder, then clone again.";

}  // namespace

CloneStickPreview CloneStick::preview(const CloneStickOptions &options)
{
    CloneStickPreview preview;
    std::error_code ec;
    if (sameLocation(options.backup.stickRoot, options.targetRoot)) {
        preview.error = "The source and the target are the same drive.";
        return preview;
    }
    if (!fs::is_directory(options.targetRoot, ec)) {
        preview.error = "The target is not a mounted drive.";
        return preview;
    }

    preview.error = refusalFor(options.backup.archivePath, ArchiveAction::CloneUpdate);
    if (!preview.error.empty()) {
        return preview;
    }

    preview.backup = BackupStick::preview(backupOptionsFor(options));
    if (!preview.backup.error.empty()) {
        preview.error = preview.backup.error;
        return preview;
    }
    if (preview.backup.identifierMismatch) {
        preview.error = preview.backup.anotherSticksMessage + MakeWay;
        return preview;
    }
    preview.sourceBytes = preview.backup.stickBytes;
    preview.archiveCurrent = preview.backup.archiveExists && preview.backup.added == 0 && preview.backup.changed == 0
                             && preview.backup.removed == 0 && !preview.backup.databaseChanged;

    // With an archive on disk the restore step can be planned exactly;
    // whatever the backup step adds to it will be written too.
    preview.bytesToTarget = preview.sourceBytes;
    if (preview.backup.archiveExists) {
        RestoreOptions restoreOptions = restoreOptionsFor(options);
        restoreOptions.extrasMissingFrom = options.backup.stickRoot;
        RestorePreview restore = RestoreStickBackup::preview(restoreOptions);
        if (restore.error.empty()) {
            preview.extras = restore.extrasSeen;
            preview.bytesToTarget = restore.bytesToWrite + preview.backup.bytesToRead;
            preview.restore = std::move(restore);
        }
    }
    if (!preview.restore) {
        preview.extras =
            RestoreStickBackup::extrasMissingFrom(options.backup.stickRoot, options.targetRoot, options.cancel);
    }
    preview.targetHasEngineLibrary = fs::exists(infrastructure::engine::engineMainDatabasePath(options.targetRoot), ec);
    preview.targetFreeBytes = availableBytes(options.targetRoot);
    preview.enoughTargetSpace = preview.targetFreeBytes
        && *preview.targetFreeBytes >= preview.bytesToTarget + options.freeSpaceMarginBytes;
    return preview;
}

CloneStickOutcome CloneStick::execute(const CloneStickOptions &options, ProgressReporter &reporter)
{
    CloneStickOutcome outcome;
    if (sameLocation(options.backup.stickRoot, options.targetRoot)) {
        outcome.status = CloneStickOutcome::Status::Refused;
        outcome.message = "The source and the target are the same drive.";
        return outcome;
    }

    const std::string refusal = refusalFor(options.backup.archivePath, ArchiveAction::CloneUpdate);
    if (!refusal.empty()) {
        outcome.status = CloneStickOutcome::Status::Refused;
        outcome.message = refusal + " The target was not touched.";
        return outcome;
    }

    BackupStickOutcome backup = BackupStick::execute(backupOptionsFor(options), reporter);
    bool kept = false;
    if (backup.status == BackupOutcomeStatus::Cancelled && backup.pending) {
        // Keep, never discard: the next run resumes from here instead of
        // re-reading the whole stick.
        std::unique_ptr<PendingBackup> pending = std::move(backup.pending);
        backup = pending->keep();
        if (backup.status == BackupOutcomeStatus::KeptPartial || backup.status == BackupOutcomeStatus::Discarded) {
            kept = backup.status == BackupOutcomeStatus::KeptPartial;
            backup.status = BackupOutcomeStatus::Cancelled;
        }
    }
    if (backup.anotherSticksBackup) {
        outcome.status = CloneStickOutcome::Status::Refused;
        outcome.message = backup.message + MakeWay + " The target was not touched.";
        return outcome;
    }
    outcome.backupStatus = backup.status;
    outcome.backupBytesRead = backup.bytesRead;
    switch (backup.status) {
    case BackupOutcomeStatus::Complete:
    case BackupOutcomeStatus::NothingToDo:
        break;
    case BackupOutcomeStatus::Cancelled:
        outcome.status = CloneStickOutcome::Status::Cancelled;
        outcome.message = kept ? "Stopped during the backup step; the partial backup was kept, so running again resumes it. "
                                 "The target was not touched."
            : backup.message.empty() || backup.message.starts_with("Cancelled")
            ? "Stopped during the backup step. The backup and the target were not changed."
            : "Stopped during the backup step. " + backup.message + " The target was not touched.";
        return outcome;
    case BackupOutcomeStatus::KeptPartial:
        // The source went while it was read.
        outcome.status = CloneStickOutcome::Status::BackupIncomplete;
        outcome.message = backup.message + " The target was not touched.";
        return outcome;
    case BackupOutcomeStatus::Discarded:
    case BackupOutcomeStatus::ConflictAborted:
    case BackupOutcomeStatus::DbTooLarge:
    case BackupOutcomeStatus::DbUnstable:
    case BackupOutcomeStatus::Failed:
        outcome.status = CloneStickOutcome::Status::BackupIncomplete;
        outcome.message = "The backup step did not capture the library: " + backup.message + " The target was not touched.";
        return outcome;
    }

    std::string notTheOne;
    switch (lookAtTarget({options.targetRefusal, options.targetRoot, true, options.cancel}, notTheOne)) {
    case TargetLook::TheOnePicked:
        break;
    case TargetLook::Another:
        outcome.status = CloneStickOutcome::Status::Refused;
        outcome.message = notTheOne;
        return outcome;
    case TargetLook::Gone:
        outcome.status = CloneStickOutcome::Status::Refused;
        outcome.message = "The target went before anything was written to it. Reconnect it and start again.";
        return outcome;
    case TargetLook::Silent:
        outcome.status = CloneStickOutcome::Status::Refused;
        outcome.message = targetIsSilent(options.targetLabel, true) + "Nothing was written to it. " + whatToDoWithASilentTarget(true);
        return outcome;
    case TargetLook::Cancelled:
        outcome.status = CloneStickOutcome::Status::Cancelled;
        outcome.message = "Stopped after the backup step. The target was not touched.";
        return outcome;
    }

    outcome.restoreStarted = true;
    RestoreOptions restore = restoreOptionsFor(options);
    if (options.earlierFailedFlush) {
        restore.earlierFailedFlush = options.earlierFailedFlush();
    }
    if (options.confirmedExtras) {
        restore.removableExtras = options.confirmedExtras->paths;
        restore.removableExtraStamps = options.confirmedExtras->stamps;
    }
    // What the source could not show, it may well have: nothing on the
    // target counts as extra then.
    if (backup.notAllRead) {
        restore.exact = false;
    }
    outcome.restore = RestoreStickBackup::execute(restore, reporter);
    outcome.message = outcome.restore.message;
    if (outcome.restore.notTheTarget) {
        outcome.restoreStarted = false;
        outcome.status = CloneStickOutcome::Status::Refused;
        return outcome;
    }
    switch (outcome.restore.status) {
    case RestoreSummary::Status::Restored: outcome.status = CloneStickOutcome::Status::Cloned; break;
    case RestoreSummary::Status::RestoredWithProblems: outcome.status = CloneStickOutcome::Status::ClonedWithProblems; break;
    case RestoreSummary::Status::Cancelled: outcome.status = CloneStickOutcome::Status::Cancelled; break;
    case RestoreSummary::Status::Failed: outcome.status = CloneStickOutcome::Status::RestoreFailed; break;
    }
    if (!backup.unfinishedRestoreKept.empty() || !backup.unfinishedRestoreLeftOut.empty()) {
        // A restore of the source stopped and left a database without its
        // log (#481): copied as its last backup had it, or not at all.
        const auto names = [](const std::vector<std::string> &paths) {
            std::string text;
            for (const std::string &path : paths) {
                text += (text.empty() ? "" : " and ") + path;
            }
            return text;
        };
        const std::string leftOut = names(backup.unfinishedRestoreLeftOut);
        const std::string kept = names(backup.unfinishedRestoreKept);
        outcome.restore.warnings.push_back(
            "Restore the source stick again, or use Carry On, then clone it again. A restore of it did not finish, so "
            + (leftOut.empty() ? std::string()
                               : leftOut + (backup.unfinishedRestoreLeftOut.size() > 1 ? " were" : " was") + " not copied")
            + (!leftOut.empty() && !kept.empty() ? ", and " : "")
            + (kept.empty() ? std::string() : "the target has " + kept + " as the last backup had it") + ".");
    }
    if (backup.keptOld > 0) {
        outcome.restore.warnings.push_back(
            "Some files on the source stick could not be read, so they were copied from its last backup.");
        if (outcome.status == CloneStickOutcome::Status::Cloned) {
            outcome.status = CloneStickOutcome::Status::ClonedWithProblems;
        }
    }
    if (backup.partOfStickNotRead) {
        const std::string places = namedPlaces(backup.placesNotRead);
        outcome.restore.warnings.push_back(
            "Part of the source stick could not be read" + (places.empty() ? std::string() : " (" + places + ")")
            + (backup.keptUnseen > 0 ? ", so only what its last backup had from there was copied."
                                     : ", so what is there was not copied."));
    }
    if (backup.filesNotRead && backup.keptOld == 0) {
        outcome.restore.warnings.push_back(
            "Some files on the source stick could not be read, or changed while being copied, so the target may not "
            "have them as they are now.");
    }
    if (backup.notAllRead) {
        if (options.exact) {
            outcome.restore.warnings.push_back(
                "Nothing was removed from the target, because the source stick could not be read in full.");
        }
        if (outcome.status == CloneStickOutcome::Status::Cloned) {
            outcome.status = CloneStickOutcome::Status::ClonedWithProblems;
        }
    }
    return outcome;
}

std::string_view toString(CloneStickOutcome::Status status)
{
    switch (status) {
    case CloneStickOutcome::Status::Cloned: return "cloned";
    case CloneStickOutcome::Status::ClonedWithProblems: return "cloned-with-problems";
    case CloneStickOutcome::Status::Refused: return "refused";
    case CloneStickOutcome::Status::BackupIncomplete: return "backup-incomplete";
    case CloneStickOutcome::Status::RestoreFailed: return "restore-failed";
    case CloneStickOutcome::Status::Cancelled: return "cancelled";
    }
    return "restore-failed";
}

}  // namespace seabass::application
