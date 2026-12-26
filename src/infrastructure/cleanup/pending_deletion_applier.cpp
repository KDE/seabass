// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/cleanup/pending_deletion_applier.hpp"

#include "infrastructure/cleanup/stick_containment.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/seabass_paths.hpp"


namespace seabass::infrastructure::cleanup
{

std::vector<PendingDeletionOutcome> applyPendingDeletions(const std::vector<PendingDeletion> &safeToDelete,
                                                            const std::string &stickRoot,
                                                            PendingDeletionManifest &manifest,
                                                            const application::CancellationToken &cancel,
                                                            const std::function<void(size_t)> &onFileProcessed,
                                                            std::string *manifestNotUpdated)
{
    std::vector<PendingDeletionOutcome> outcomes;
    std::set<std::string> processed;
    paths::FolderNames folders;

    // Windows doesn't delete a file that is open. Seabass's own player lets
    // go of it, and another program is waited for, as at every other write.
    // Looked at before each try: a stick pulled meanwhile has no file to
    // remove, and that is not a deletion.
    bool gone = false;
    const auto removeWaiting = [&gone](const std::string &file, const fs::path &path, std::string &failure) {
        gone = false;
        const bool ended = retryWhileOpen(file, [&] {
            std::error_code ec;
            gone = !existsAsWindowsSaysIt(path, ec) && !ec;
            return gone || removeEntry(file, failure);
        });
        if (!ended && lastReplaceFoundFileOpen()) {
            failure = "another program has it open";
        }
        return ended;
    };

    for (const auto &entry : safeToDelete) {
        // Between two files, never inside one: a file is either still
        // there or gone, and the manifest below only ever forgets the
        // ones that are gone.
        if (cancel.cancelled()) {
            break;
        }
        PendingDeletionOutcome outcome;
        outcome.entry = entry;

        // The last line of defence, independent of whoever built the
        // list: this applier only ever deletes under the stick it was
        // given. An entry pointing elsewhere (a moved mount point, a
        // swapped drive letter) fails and stays in the manifest.
        if (!isUnderStickRoot(entry.filePath, stickRoot)) {
            outcome.status = PendingDeletionOutcome::Status::Failed;
            outcome.failureReason = "the file is not on this stick (" + stickRoot + "); nothing deleted";
            outcomes.push_back(std::move(outcome));
            if (onFileProcessed) {
                onFileProcessed(outcomes.size());
            }
            continue;
        }

        std::string failure;
        using Answer = paths::IsItGone::Answer;
        if (paths::IsItGone gone = paths::isItGone(entry.filePath, stickRoot, folders); gone.answer == Answer::CannotTell) {
            outcome.status = PendingDeletionOutcome::Status::Failed;
            outcome.failureReason = std::move(gone.why);
        } else if (gone.answer == Answer::OtherName) {
            outcome.status = PendingDeletionOutcome::Status::OtherName;
            outcome.otherName = std::move(gone.other);
            processed.insert(entry.filePath);
        } else if (gone.answer == Answer::Gone) {
            outcome.status = PendingDeletionOutcome::Status::AlreadyAbsent;
            processed.insert(entry.filePath);
        } else if (const FoldersOnTheWay way = foldersOnTheWay(entry.filePath, stickRoot);
                   way != FoldersOnTheWay::SticksOwn) {
            // The spelling check above passes a path that leaves the
            // stick through a link on the way: a Contents folder linked
            // to the music folder on the computer names the user's own
            // files as if they were on the stick (#179). Checked here,
            // after the file is known to be there, so a file already gone
            // is still cleared; failed like a path off the stick, it stays
            // in the manifest and is refused again on every pass.
            outcome.status = PendingDeletionOutcome::Status::Failed;
            outcome.failureReason = whyNotTheSticksOwn(way) + "; nothing deleted";
        } else if (removeWaiting(entry.filePath, path, failure)) {
            // removeEntry, not fs::remove: on macOS a track whose name
            // carries an accent comes back from a directory read
            // decomposed, and unlink takes only the composed spelling --
            // so the file survived and the person was told it had gone.
            // It prefixes the path itself and reports what it did, not
            // merely whether it unlinked something.
            outcome.status = gone ? PendingDeletionOutcome::Status::AlreadyAbsent : PendingDeletionOutcome::Status::Deleted;
            processed.insert(entry.filePath);
        } else {
            outcome.status = PendingDeletionOutcome::Status::Failed;
            outcome.failureReason = failure;
        }
        outcomes.push_back(std::move(outcome));
        if (onFileProcessed) {
            onFileProcessed(outcomes.size());
        }
    }

    if (!manifest.removeProcessed(processed) && manifestNotUpdated != nullptr) {
        *manifestNotUpdated = "the list of files waiting to be deleted could not be rewritten";
    }
    return outcomes;
}

}  // namespace seabass::infrastructure::cleanup
