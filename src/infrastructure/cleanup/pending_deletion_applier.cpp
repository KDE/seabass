// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/cleanup/pending_deletion_applier.hpp"

#include "infrastructure/cleanup/stick_containment.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <set>
#include <system_error>
#include <thread>

namespace seabass::infrastructure::cleanup
{

namespace fs = std::filesystem;

std::vector<PendingDeletionOutcome> applyPendingDeletions(const std::vector<PendingDeletion> &safeToDelete,
                                                            const std::string &stickRoot,
                                                            PendingDeletionManifest &manifest,
                                                            const application::CancellationToken &cancel,
                                                            const std::function<void(size_t)> &onFileProcessed,
                                                            std::string *manifestNotUpdated,
                                                            std::chrono::milliseconds waitLimit,
                                                            const std::function<void(const std::string &)> &onWaiting)
{
    using Answer = paths::IsItGone::Answer;
    using Status = PendingDeletionOutcome::Status;
    std::vector<PendingDeletionOutcome> outcomes;
    std::set<std::string> processed;

    // The wait for open files ends with this block: the list below is
    // written under the save's own.
    {
        // Windows doesn't delete a file that is open. Seabass's own player
        // lets go of it, and another program is waited for: `waitLimit` for
        // the whole list and no longer, also in a save, which waits without a
        // limit. A file that stays open must not hold up the others, and the
        // libraries were read before the wait: after a long one a song may be
        // in them again. With the time used up, each file gets one try.
        using Clock = std::chrono::steady_clock;
        Clock::duration waited{};
        std::optional<Clock::time_point> waitingSince;
        bool said = false;
        const WaitForOpenFiles limited(
            [&](const std::string &file) {
                // The first answer of a wait is yes: a no there would leave it
                // the time of every other write.
                const bool first = !waitingSince;
                waitingSince = waitingSince.value_or(Clock::now());
                const auto soFar = Clock::now() - *waitingSince;
                if (!said && onWaiting && soFar > std::chrono::seconds(1)) {
                    said = true;
                    onWaiting(file);
                }
                return first || (!cancel.cancelled() && waited + soFar < waitLimit);
            },
            [&] {
                if (waitingSince) {
                    waited += Clock::now() - *waitingSince;
                    waitingSince.reset();
                }
                said = false;
            });

        // `openAtOneTry`: it failed for being open, and was not waited for.
        const auto deleteEntry = [&](const PendingDeletion &entry, paths::FolderNames &folders, bool &openAtOneTry) {
            PendingDeletionOutcome outcome;
            outcome.entry = entry;
            outcome.status = Status::Failed;
            openAtOneTry = false;

            // The last line of defence, independent of whoever built the
            // list: this applier only ever deletes under the stick it was
            // given. An entry pointing elsewhere (a moved mount point, a
            // swapped drive letter) fails and stays in the manifest.
            if (!isUnderStickRoot(entry.filePath, stickRoot)) {
                outcome.failureReason = "the file is not on this stick (" + stickRoot + "); nothing deleted";
                return outcome;
            }

            const fs::path path = longPathSafe(pathFromUtf8(entry.filePath));
            paths::IsItGone seen = paths::isItGone(entry.filePath, stickRoot, folders);
            if (seen.answer == Answer::There) {
                if (const FoldersOnTheWay way = foldersOnTheWay(entry.filePath, stickRoot); way != FoldersOnTheWay::SticksOwn) {
                    // The spelling check above passes a path that leaves the
                    // stick through a link on the way: a Contents folder linked
                    // to the music folder on the computer names the user's own
                    // files as if they were on the stick (#179). Checked here,
                    // after the file is known to be there, so a file already gone
                    // is still cleared; failed like a path off the stick, it stays
                    // in the manifest and is refused again on every pass.
                    outcome.failureReason = whyNotTheSticksOwn(way) + "; nothing deleted";
                    return outcome;
                }
                std::optional<NeverWait> oneTry;
                if (waited >= waitLimit) {
                    oneTry.emplace();
                }
                // removeEntry, not fs::remove: on macOS a track whose name
                // carries an accent comes back from a directory read
                // decomposed, and unlink takes only the composed spelling --
                // so the file survived and the person was told it had gone.
                // It prefixes the path itself and reports what it did, not
                // merely whether it unlinked something.
                std::string failure;
                const bool ended = retryWhileOpen(entry.filePath, [&] {
                    failure.clear();
                    paths::FolderNames asNow;
                    seen = paths::isItGone(entry.filePath, stickRoot, asNow);
                    return seen.answer == Answer::There ? removeEntry(pathFromUtf8(entry.filePath), failure)
                                                        : seen.answer != Answer::CannotTell;
                });
                if (ended && seen.answer == Answer::There) {
                    outcome.status = Status::Deleted;
                    processed.insert(entry.filePath);
                    return outcome;
                }
                if (!ended) {
                    if (lastReplaceFoundFileChanged()) {
                        outcome.failureReason = "another program changed it";
                    } else if (lastReplaceFoundFileOpen()) {
                        outcome.failureReason = "another program has it open";
                        outcome.open = true;
                        openAtOneTry = oneTry.has_value();
                    } else if (seen.answer == Answer::CannotTell) {
                        outcome.failureReason = std::move(seen.why);
                    } else if (!failure.empty()) {
                        outcome.failureReason = std::move(failure);
                    } else {
                        std::error_code ec;
                        outcome.failureReason =
                            existsAsWindowsSaysIt(path, ec) ? "it could not be deleted" : "the stick was taken out";
                    }
                    return outcome;
                }
                // It was there and somebody else deleted it: gone, also where
                // another file of almost its name is left.
                seen.answer = Answer::Gone;
            }
            if (seen.answer == Answer::CannotTell) {
                outcome.failureReason = std::move(seen.why);
                return outcome;
            }
            if (seen.answer == Answer::OtherName) {
                outcome.status = Status::OtherName;
                outcome.otherName = std::move(seen.other);
            } else {
                outcome.status = Status::AlreadyAbsent;
            }
            processed.insert(entry.filePath);
            return outcome;
        };

        paths::FolderNames folders;
        std::vector<std::size_t> onceMore;
        for (const auto &entry : safeToDelete) {
            // Between two files, never inside one: a file is either still
            // there or gone, and the manifest below only ever forgets the
            // ones that are gone.
            if (cancel.cancelled()) {
                break;
            }
            bool openAtOneTry = false;
            outcomes.push_back(deleteEntry(entry, folders, openAtOneTry));
            if (openAtOneTry) {
                onceMore.push_back(outcomes.size() - 1);
            }
            if (onFileProcessed) {
                onFileProcessed(outcomes.size());
            }
        }
        // Seabass's own player lets go a moment after it is asked, which one
        // try is too short for: once more at the end, for all of them.
        if (!onceMore.empty() && letGoOfFile() && !cancel.cancelled()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            paths::FolderNames asNow;
            for (const std::size_t i : onceMore) {
                if (cancel.cancelled()) {
                    break;
                }
                bool openAtOneTry = false;
                outcomes[i] = deleteEntry(safeToDelete[i], asNow, openAtOneTry);
                if (openAtOneTry) {
                    outcomes[i].failureReason = "it is still open, in Seabass or another program";
                }
                if (onFileProcessed) {
                    onFileProcessed(outcomes.size());  // asks about the stick, too
                }
            }
        }
    }

    // The file left for its other name was on the list too, and is deleted:
    // nothing stays.
    paths::FolderNames asLeft;
    for (PendingDeletionOutcome &outcome : outcomes) {
        if (outcome.status == Status::OtherName
            && paths::isItGone(outcome.otherName, stickRoot, asLeft).answer == Answer::Gone) {
            outcome.status = Status::AlreadyAbsent;
            outcome.otherName.clear();
        }
    }

    if (!manifest.removeProcessed(processed) && manifestNotUpdated != nullptr) {
        *manifestNotUpdated = "the list of files waiting to be deleted could not be rewritten";
    }
    return outcomes;
}

}  // namespace seabass::infrastructure::cleanup
