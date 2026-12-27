// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/product_names.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <iterator>
#include <map>
#include <stdexcept>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/fill_file_sizes.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/cleanup/pending_deletion_applier.hpp"
#include "infrastructure/cleanup/pending_deletion_resolver.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

constexpr const char *UnreadableNote = "the note of a save that did not finish cannot be read";

// "1 file" or "3 files".
QString count(qsizetype n, const char *one, const char *many)
{
    return n == 1 ? QStringLiteral("1 %1").arg(QLatin1String(one))
                  : QStringLiteral("%1 %2").arg(n).arg(QLatin1String(many));
}

// The stick root of a catalog folder, as the old direct writes found it.
fs::path stickRootOf(const QString &libraryPath)
{
    return pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(libraryPath.toStdString()));
}

// The note of a change the stick was pulled from (#232): `left`, already
// counted ("3 files were"), not done and still on the stick, and what to
// do about it. The save carries on with what it can do; this change is
// counted skipped for those, never failed and never done.
QString pulledNote(const QString &left, const QString &rest)
{
    return QStringLiteral("The stick could not be reached during the save: %1 not %2. Once the stick is back, "
                          "open Free Up Space again.")
        .arg(left, rest);
}

// The note of items left alone because a change staged on another page
// reads them when it is saved (#471): `left`, already counted ("1 file
// was"), and `them`, what that change needs ("it" or "them").
QString neededNote(int n, const char *one, const char *many)
{
    return QStringLiteral("%1 left alone. A change you haven't saved yet needs %2: save or discard that change, "
                          "then free up the space again.")
        .arg(count(n, one, many), n == 1 ? QStringLiteral("it") : QStringLiteral("them"));
}

// A library's name as the app says it.
QString libraryName(const std::string &format)
{
    if (format == "onelibrary") {
        return QStringLiteral("OneLibrary");
    }
    return productName(format == "engine" ? domain::product_names::kEngineDj : domain::product_names::kRekordbox);
}

}  // namespace

QString freeUpSpaceSize(std::uint64_t bytes)
{
    static const char *units[] = {"B", "KB", "MB", "GB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < std::size(units)) {
        value /= 1024.0;
        unit++;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", value, units[unit]);
    return QString::fromUtf8(buf);
}

std::vector<BackupTarget> freeUpSpaceBackupSet(const std::string &stickRoot, const std::vector<std::string> &keptRecords)
{
    std::vector<BackupTarget> set;
    if (stickRoot.empty()) {
        return set;
    }
    const std::string label = "free-up-space";
    set.push_back({pathToUtf8(infrastructure::paths::stickPendingDeletions(pathFromUtf8(stickRoot))), label,
                   /*removeOnRestoreIfAbsent=*/true});
    for (const std::string &record : keptRecords) {
        if (!record.empty()) {
            set.push_back({record, label});
        }
    }
    return set;
}

std::set<std::string> undoableBackupIds(const std::string &backupDir, std::set<std::string> keep)
{
    const auto note = infrastructure::backup::readInterruptedSaveNote(backupDir);
    if (note.unreadable) {
        // It may name any record: none is safe to delete.
        throw std::runtime_error(UnreadableNote);
    }
    for (const std::string &id : note.ids) {
        keep.insert(id);
    }
    return keep;
}

infrastructure::Presence keptAnalysisTrack(const QString &kind, const infrastructure::local::KeptAnalysisFileInfo &info,
                                           const fs::path &stickRoot, const fs::path &engineLibrary,
                                           infrastructure::paths::FolderNames &folders, std::string *why)
{
    using infrastructure::Presence;
    if (!info.readable) {
        *why = pathToUtf8(pathFromUtf8(info.file).filename()) + " could not be read";
        return Presence::CannotTell;
    }
    fs::path track;
    if (kind == QLatin1String("engine")) {
        if (info.trackFile.empty()) {
            return Presence::NotThere;
        }
        track = (engineLibrary / pathFromUtf8(info.trackFile)).lexically_normal();
    } else {
        if (info.trackFile.size() < 2 || info.trackFile.front() != '/') {
            return Presence::NotThere;
        }
        track = stickRoot / pathFromUtf8(info.trackFile.substr(1));
    }
    const infrastructure::Looked looked = infrastructure::lookAt(track);
    if (looked.cannotTell()) {
        *why = pathToUtf8(track) + ": " + looked.error.message();
        return Presence::CannotTell;
    }
    if (looked.notThere()) {
        // There, and this Mac cannot open it (#477).
        if (const std::error_code trouble = infrastructure::nameTroubleAt(pathToUtf8(track))) {
            *why = pathToUtf8(track) + ": " + trouble.message();
            return Presence::CannotTell;
        }
        // A Mac may have written the name as it lists it (#501).
        const auto other = infrastructure::paths::otherAccentForms(pathToUtf8(track), pathToUtf8(stickRoot), folders);
        if (!other.files.empty()) {
            return Presence::There;
        }
        if (other.cannotTell) {
            *why = pathToUtf8(track) + ": a folder on the way could not be read";
            return Presence::CannotTell;
        }
    }
    return looked.isFile() ? Presence::There : Presence::NotThere;
}

QStringList freeUpSpaceCannotBeUndone(int files, std::uint64_t fileBytes, int backups, std::uint64_t backupBytes,
                                      int kept, std::uint64_t keptBytes)
{
    QStringList sentences;
    if (files > 0) {
        sentences << QStringLiteral("%1, %2, removed for good.")
                         .arg(count(files, "file", "files"), freeUpSpaceSize(fileBytes));
    }
    if (backups > 0) {
        sentences << QStringLiteral("%1 from earlier saves, %2, removed for good.")
                         .arg(count(backups, "backup", "backups"), freeUpSpaceSize(backupBytes));
    }
    if (kept > 0) {
        sentences << QStringLiteral("%1, %2, removed for good.")
                         .arg(count(kept, "kept original analysis", "kept original analyses"),
                              freeUpSpaceSize(keptBytes));
    }
    return sentences;
}

QStringList freeUpSpaceCannotBeUndone(const DeletePendingFilesChange *files, const PruneStaleBackupsChange *backups,
                                      const RemoveKeptAnalysisChange *kept)
{
    return freeUpSpaceCannotBeUndone(files ? static_cast<int>(files->files().size()) : 0, files ? files->bytes() : 0,
                                     backups ? static_cast<int>(backups->ids().size()) : 0,
                                     backups ? backups->bytes() : 0,
                                     kept ? static_cast<int>(kept->entries().size()) : 0, kept ? kept->bytes() : 0);
}

// --- The orphaned audio files ---------------------------------------------

DeletePendingFilesChange::DeletePendingFilesChange(QString libraryPath,
                                                   std::vector<infrastructure::cleanup::PendingDeletion> files,
                                                   std::vector<std::string> librariesSeen)
    : m_libraryPath(std::move(libraryPath)), m_files(std::move(files)), m_librariesSeen(std::move(librariesSeen))
{
}

std::uint64_t DeletePendingFilesChange::bytes() const
{
    std::uint64_t sum = 0;
    for (const auto &file : m_files) {
        sum += file.fileSizeBytes;
    }
    return sum;
}

QString DeletePendingFilesChange::description() const
{
    return QStringLiteral("Delete %1 (%2) from the stick")
        .arg(count(static_cast<qsizetype>(m_files.size()), "orphaned file", "orphaned files"), freeUpSpaceSize(bytes()));
}

std::vector<BackupTarget> DeletePendingFilesChange::filesToBackup(SaveContext &) const
{
    return freeUpSpaceBackupSet(pathToUtf8(stickRootOf(m_libraryPath)), {});
}

ChangeOutcome DeletePendingFilesChange::apply(SaveContext &ctx)
{
    m_skipped = 0;
    const int total = static_cast<int>(m_files.size());
    const std::string libraryPath = m_libraryPath.toStdString();
    const fs::path stickRoot = stickRootOf(m_libraryPath);
    // Nothing deleted: the whole change is counted skipped, and the note
    // says why and what to do. Never a failure (see the header).
    const auto leaveAll = [&](const QString &note) {
        m_skipped = total;
        ctx.log().record("free up space: no orphaned file deleted: " + note.toStdString());
        ctx.addSummaryNote(note);
        return ChangeOutcome::skip();
    };
    // The stick pulled before a file was deleted (#232): what could not
    // be read or found is the pull, not the stick's catalogs or list.
    const auto leaveForPull = [&] {
        ctx.log().record("free up space: the stick was removed during the save, no orphaned file deleted");
        return leaveAll(pulledNote(count(total, "file was", "files were"),
                                   QStringLiteral("deleted, still on the stick and still listed")));
    };
    if (ctx.stickWentAway()) {
        return leaveForPull();
    }

    // Every catalog on the stick, not just the one this page is working
    // in: the same audio file routinely lives in rekordbox, Engine and
    // OneLibrary at once, and a file orphaned by a cleanup in one of them
    // can still be played from the other two.
    StickCatalogRead catalogs;
    try {
        application::NullProgressReporter quiet;
        ctx.status(QStringLiteral("Checking that no library still needs the files"));
        catalogs = readAllStickCatalogs(libraryPath, quiet, ctx.cancel());
    } catch (const application::OperationCancelled &) {
        if (ctx.stickWentAway()) {
            return leaveForPull();
        }
        return leaveAll(QStringLiteral("Stopped at your request before any file was deleted. The %1 still on the "
                                       "stick and still listed.")
                            .arg(total == 1 ? QStringLiteral("file is") : QStringLiteral("%1 files are").arg(total)));
    } catch (const std::exception &e) {
        if (ctx.stickWentAway()) {
            return leaveForPull();
        }
        return leaveAll(QStringLiteral("No file was deleted: the libraries on the stick could not be read (%1), so "
                                       "there is no way to tell whether they still need the files. Check the stick, "
                                       "then save again.")
                            .arg(QString::fromStdString(e.what())));
    }
    if (ctx.stickWentAway()) {
        return leaveForPull();
    }
    if (!catalogs.failed.empty()) {
        const QString why = catalogs.unlookable.empty()
            ? QString()
            : QStringLiteral(" (%1)").arg(QString::fromStdString(catalogs.unlookable.front()));
        return leaveAll(QStringLiteral("No file was deleted: the %1 library on this stick could not be read%2, so "
                                       "there is no way to tell whether it still needs the files. Check the stick in "
                                       "Library Health, then save again.")
                            .arg(libraryName(catalogs.failed.front()), why));
    }
    const auto unread = catalogs.catalogs.unreadPaths();
    if (!unread.empty()) {
        return leaveAll(QStringLiteral("No file was deleted: %1, so there is no way to tell whether the library still "
                                       "needs one of the files. %2, then save again.")
                            .arg(QString::fromStdString(application::unreadPathProblem(unread)),
                                 QString::fromStdString(application::unreadPathRemedy(unread))));
    }
    const std::vector<std::string> present = catalogs.catalogs.present();
    for (const std::string &seen : m_librariesSeen) {
        if (std::find(present.begin(), present.end(), seen) == present.end()) {
            return leaveAll(QStringLiteral("No file was deleted: the %1 library was on this stick when this page was "
                                           "opened and is not there now, so there is no way to tell whether it still "
                                           "needs the files. Check the stick, then open Free Up Space again.")
                                .arg(libraryName(seen)));
        }
    }
    if (const std::string folder = libraryFolderWithoutDatabase(libraryPath); !folder.empty()) {
        QString why = QStringLiteral("No file was deleted: the folder %1 on this stick has files but no library "
                                     "database in it, so there is no way to tell whether that library still needs "
                                     "the files. Put the library back, for example from a backup of the stick, then "
                                     "save again. If that library is no longer used, remove the folder %1, then save "
                                     "again.")
                          .arg(QString::fromStdString(folder));
        if (folder == "Engine Library") {
            why += QStringLiteral(" Look inside first: Engine Library/Music may hold music.");
        }
        return leaveAll(why);
    }

    // Only what the stick's own list still names goes: the list is read
    // again now, not taken from when the page loaded it. Another stick
    // put in at the same place whose identity is too weak to tell it
    // apart (the swap check lets it through) has its own list, or none,
    // and loose audio of its own at the same paths must never be deleted
    // for it. The same holds for a list that changed since the tick. A
    // staged file is deleted only when the list names the same path.
    infrastructure::cleanup::PendingDeletionManifest listOnStick(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stickRoot)), pathToUtf8(stickRoot));
    std::vector<infrastructure::cleanup::PendingDeletion> listed;
    if (!listOnStick.readAll(listed)) {
        if (ctx.stickWentAway()) {
            return leaveForPull();
        }
        return leaveAll(QStringLiteral("No file was deleted: the stick's list of files waiting to be deleted could "
                                       "not be read, so there is no way to tell which files it still names. Check "
                                       "the stick, then open Free Up Space again."));
    }
    std::map<std::string, const infrastructure::cleanup::PendingDeletion *> listedByPath;
    for (const auto &entry : listed) {
        listedByPath[entry.filePath] = &entry;
    }
    std::vector<infrastructure::cleanup::PendingDeletion> stillListed;
    int notListed = 0;
    int needed = 0;
    for (const auto &staged : m_files) {
        const auto it = listedByPath.find(staged.filePath);
        if (it == listedByPath.end()) {
            ++notListed;
            ctx.log().record("cleanup: not on the stick's list of files waiting to be deleted any more, left alone -> "
                             + staged.filePath);
            continue;
        }
        // Asked again at Save (#471): a change staged since the tick may
        // read it, the file a moved-file repair takes back say.
        if (ctx.stagedChangeNeeds(staged.filePath)) {
            ++needed;
            ctx.log().record("cleanup: a change staged and not saved yet reads this file, left alone -> "
                             + staged.filePath);
            continue;
        }
        stillListed.push_back(*it->second);
    }

    const std::string deletionRoot = infrastructure::paths::stickRootForCatalogPath(libraryPath);
    const auto resolution =
        infrastructure::cleanup::resolvePendingDeletions(stillListed, catalogs.catalogs, deletionRoot);
    for (const auto &entry : resolution.stillReferenced) {
        ctx.log().record("cleanup: pending deletion still referenced by a current track, left alone -> "
                         + entry.filePath);
    }
    for (const auto &entry : resolution.notOnThisStick) {
        ctx.log().record("cleanup: pending deletion is not on this stick, left alone -> " + entry.filePath);
    }

    // The sizes as they are now, for what the summary says was freed.
    std::map<std::string, std::uint64_t> sizeOf;
    for (const auto &entry : resolution.safeToDelete) {
        sizeOf[entry.filePath] = application::fileSizeOnDisk(entry.filePath).value_or(0);
    }

    infrastructure::cleanup::PendingDeletionManifest manifest(
        pathToUtf8(infrastructure::paths::stickPendingDeletions(stickRoot)), pathToUtf8(stickRoot));
    std::string manifestNotUpdated;
    const size_t toDelete = resolution.safeToDelete.size();
    if (ctx.stickWentAway()) {
        return leaveForPull();
    }
    if (toDelete > 0) {
        ctx.aboutToRemoveForGood();
    }
    ctx.status(QStringLiteral("Deleting files"));
    // The one place in the app that permanently destroys real audio file
    // content (infrastructure/cleanup/pending_deletion_applier.cpp), asked
    // to stop between two files by the save's cancel, and by the stick
    // going away (#232): what is left of the list cannot be reached then.
    application::CancellationToken pulled;
    const auto outcomes = infrastructure::cleanup::applyPendingDeletions(
        resolution.safeToDelete, deletionRoot, manifest, application::CancellationToken::either(pulled, ctx.cancel()),
        [&ctx, &pulled, toDelete](size_t done) {
            if (ctx.stickWentAway()) {
                pulled.cancel();
            }
            ctx.status(QStringLiteral("Deleted %1 of %2 files").arg(done).arg(toDelete));
        },
        &manifestNotUpdated, std::chrono::seconds(8), [&ctx](const std::string &file) {
            ctx.status(QStringLiteral("Waiting for %1, which another program has open")
                           .arg(pathToQString(pathFromUtf8(file).filename())));
        });
    // Asked after each file, so only the last one tried may have met the
    // stick gone: unless it was deleted (unlinked: it was there), it is
    // counted with the ones not reached.
    const bool wentAway = ctx.stickWentAway();

    int removed = 0;
    int failed = 0;
    int failedOpen = 0;  // of those: somebody has the file open
    std::uint64_t freed = 0;
    int otherNamed = 0;
    int otherStillListed = 0;  // of those: the other file is on the list too
    QString firstFailure;
    QString firstOtherNamed;
    using Status = infrastructure::cleanup::PendingDeletionOutcome::Status;
    int pulledLeft = 0;
    for (size_t i = 0; i < outcomes.size(); ++i) {
        const auto &outcome = outcomes[i];
        if (wentAway && i + 1 == outcomes.size() && outcome.status != Status::Deleted) {
            ++pulledLeft;
            ctx.log().record("cleanup: the stick went away, not deleted -> " + outcome.entry.filePath);
            continue;
        }
        switch (outcome.status) {
            case Status::AlreadyAbsent:
                ++removed;
                ctx.log().record("cleanup: pending deletion already absent from disk, clearing from manifest -> "
                                 + outcome.entry.filePath);
                break;
            case Status::Deleted:
                ++removed;
                freed += sizeOf[outcome.entry.filePath];
                // No backup holds audio: the archives cover the library
                // databases, and the file itself is gone for good.
                ctx.log().record("cleanup: permanently deleted orphaned duplicate file -> " + outcome.entry.filePath
                                 + " (no copy kept; backup " + outcome.entry.backupId
                                 + " holds the library edit that orphaned it, not the file)");
                break;
            case Status::OtherName:
                ++otherNamed;
                otherStillListed += std::any_of(listed.begin(), listed.end(), [&](const auto &entry) {
                    return entry.filePath != outcome.entry.filePath
                        && application::normalizedPathKey(entry.filePath) == application::normalizedPathKey(outcome.otherName);
                }) ? 1 : 0;
                if (firstOtherNamed.isEmpty()) {
                    firstOtherNamed = pathToQString(pathFromUtf8(outcome.entry.filePath).filename());
                }
                ctx.log().record("cleanup: not there under the name on the list, but the stick has " + outcome.otherName
                                 + ", an accented letter written another way; not certainly the same file, so it stays, "
                                   "clearing from manifest -> " + outcome.entry.filePath);
                break;
            case Status::Failed:
                ++failed;
                failedOpen += outcome.open ? 1 : 0;
                if (firstFailure.isEmpty()) {
                    // Named: the reason may ask for that very file to be renamed.
                    firstFailure = QString::fromStdString(outcome.entry.filePath + ": " + outcome.failureReason);
                }
                ctx.log().record("cleanup: failed to delete orphaned duplicate file -> " + outcome.entry.filePath
                                 + " (" + outcome.failureReason + ")");
                break;
        }
    }
    int notReached = static_cast<int>(toDelete - outcomes.size());
    if (wentAway) {
        pulledLeft += notReached;
        notReached = 0;
    }
    const int stillUsed = static_cast<int>(resolution.stillReferenced.size());
    const int elsewhere = static_cast<int>(resolution.notOnThisStick.size());
    m_skipped = notListed + needed + stillUsed + elsewhere + otherNamed + failed + notReached + pulledLeft;

    if (removed > 0) {
        for (const QString &sentence : freeUpSpaceCannotBeUndone(removed, freed, 0, 0, 0, 0)) {
            ctx.addSummaryNote(sentence);
        }
    }
    if (notListed > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 not on this stick's list of files waiting to be deleted any more, so "
                                          "%2 left alone. If another stick is in, put back the one you ticked %3 on; "
                                          "otherwise open Free Up Space again to see the list as it is now.")
                               .arg(notListed == 1 ? QStringLiteral("1 file is") : QStringLiteral("%1 files are").arg(notListed),
                                    notListed == 1 ? QStringLiteral("it was") : QStringLiteral("they were"),
                                    notListed == 1 ? QStringLiteral("it") : QStringLiteral("them")));
    }
    if (needed > 0) {
        ctx.addSummaryNote(neededNote(needed, "file was", "files were"));
    }
    if (stillUsed > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 in use again by a track on the stick, so %2 left alone: still on "
                                          "the stick and still listed.")
                               .arg(stillUsed == 1 ? QStringLiteral("1 file is") : QStringLiteral("%1 files are").arg(stillUsed),
                                    stillUsed == 1 ? QStringLiteral("it was") : QStringLiteral("they were")));
    }
    if (elsewhere > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 not on this stick (the list names another place), so %2 left alone. "
                                          "Open the stick the list was made on to delete %3.")
                               .arg(elsewhere == 1 ? QStringLiteral("1 file is") : QStringLiteral("%1 files are").arg(elsewhere),
                                    elsewhere == 1 ? QStringLiteral("it was") : QStringLiteral("they were"),
                                    elsewhere == 1 ? QStringLiteral("it") : QStringLiteral("them")));
    }
    if (otherNamed == 1) {
        ctx.addSummaryNote(QStringLiteral("%1: the stick has a file whose name spells an accented letter differently. "
                                          "Seabass can't tell whether it is the one you deleted, so it stays. %2")
                               .arg(firstOtherNamed,
                                    otherStillListed == 1
                                        ? QStringLiteral("Free Up Space still lists it.")
                                        : QStringLiteral("Clean Up Duplicates lists it if it's a copy of a track you "
                                                         "still have.")));
    } else if (otherNamed > 1) {
        ctx.addSummaryNote(QStringLiteral("%1 files, the first %2: the stick has files whose names spell an accented letter "
                                          "differently. Seabass can't tell whether they are the ones you deleted, so they "
                                          "stay. %3")
                               .arg(QString::number(otherNamed), firstOtherNamed,
                                    otherStillListed == otherNamed
                                        ? QStringLiteral("Free Up Space still lists them.")
                                        : otherStillListed > 0
                                        ? QStringLiteral("Free Up Space still lists %1 of them. Clean Up Duplicates "
                                                         "lists the others that are copies of a track you still have.")
                                              .arg(otherStillListed)
                                        : QStringLiteral("Clean Up Duplicates lists those that are copies of a track you "
                                                         "still have.")));
    }
    if (failed > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 could not be deleted (%2) and %3 still on the stick and still listed. %4")
                               .arg(count(failed, "file", "files"), firstFailure,
                                    failed == 1 ? QStringLiteral("is") : QStringLiteral("are"),
                                    failedOpen == 0 ? QStringLiteral("Check the stick, then try again.")
                                        : failedOpen < failed
                                        ? QStringLiteral("Close what is open and check the stick, then open Free Up Space "
                                                         "again.")
                                        : failed == 1
                                        ? QStringLiteral("Close it there, then open Free Up Space again.")
                                        : QStringLiteral("Close them there, then open Free Up Space again.")));
    }
    if (notReached > 0) {
        ctx.addSummaryNote(QStringLiteral("Stopped at your request: %1 not deleted, still on the stick and still listed.")
                               .arg(count(notReached, "file was", "files were")));
    }
    if (pulledLeft > 0) {
        ctx.addSummaryNote(pulledNote(count(pulledLeft, "file was", "files were"),
                                      QStringLiteral("deleted, still on the stick and still listed")));
    }
    if (!manifestNotUpdated.empty()) {
        // The files are gone and the list still names them: the next pass
        // finds them gone and clears them. Said, so it does not surprise.
        ctx.log().record("cleanup: files were deleted but " + manifestNotUpdated);
    }
    // Said only when something was deleted that could be listed again.
    if (!manifestNotUpdated.empty() && removed > 0) {
        ctx.addSummaryNote(QStringLiteral("The list of files waiting to be deleted could not be updated, so the "
                                          "deleted files may be listed again. Deleting them again clears them; "
                                          "nothing else was lost."));
    } else if (!manifestNotUpdated.empty() && otherNamed > 0) {
        ctx.addSummaryNote(QStringLiteral("The list of files waiting to be deleted could not be updated, so %1")
                               .arg(otherNamed == 1
                                        ? QStringLiteral("that name is still on it, and hides the file from Clean Up "
                                                         "Duplicates. Tick it in Free Up Space once more to clear the "
                                                         "name; the file stays.")
                                        : QStringLiteral("those names are still on it, and hide the files from Clean Up "
                                                         "Duplicates. Tick them in Free Up Space once more to clear the "
                                                         "names; the files stay.")));
    }
    // An entry cleared changed the list, which Undo puts back.
    return removed + otherNamed == 0 ? ChangeOutcome::skip() : ChangeOutcome::success();
}

// --- The backups of earlier saves -----------------------------------------

PruneStaleBackupsChange::PruneStaleBackupsChange(QString libraryPath, std::vector<std::string> ids,
                                                 std::uint64_t bytes, std::set<std::string> keep)
    : m_libraryPath(std::move(libraryPath)), m_ids(std::move(ids)), m_bytes(bytes), m_keep(std::move(keep))
{
}

QString PruneStaleBackupsChange::description() const
{
    return QStringLiteral("Delete %1 from earlier saves (%2)")
        .arg(count(static_cast<qsizetype>(m_ids.size()), "backup", "backups"), freeUpSpaceSize(m_bytes));
}

std::vector<BackupTarget> PruneStaleBackupsChange::filesToBackup(SaveContext &) const
{
    return freeUpSpaceBackupSet(pathToUtf8(stickRootOf(m_libraryPath)), {});
}

ChangeOutcome PruneStaleBackupsChange::apply(SaveContext &ctx)
{
    m_skipped = 0;
    const int total = static_cast<int>(m_ids.size());
    const std::string backupDir = infrastructure::backup::backupDirForStickRoot(
        infrastructure::paths::stickRootForCatalogPath(m_libraryPath.toStdString()));
    std::error_code ec;
    const auto leaveForPull = [&] {
        m_skipped = total;
        ctx.log().record("free up space: the stick was removed during the save, no backup deleted");
        ctx.addSummaryNote(pulledNote(count(total, "backup was", "backups were"), QStringLiteral("deleted")));
        return ChangeOutcome::skip();
    };
    if (ctx.stickWentAway()) {
        return leaveForPull();
    }
    if (!fs::is_directory(pathFromUtf8(backupDir), ec)) {
        if (ctx.stickWentAway()) {
            return leaveForPull();
        }
        m_skipped = total;
        ctx.addSummaryNote(QStringLiteral("No backup was deleted: the stick's backups folder is not there any more."));
        return ChangeOutcome::skip();
    }
    // What Undo Last Save could use, worked out now and not when the page
    // listed it or the tick staged this: the session's last save as it is
    // at Save (an interrupted save adopted on a replug since, say), an
    // interrupted save's note, and this save's own records.
    std::set<std::string> keep = m_keep;
    for (const std::string &id : ctx.backupsUndoMayNeed()) {
        keep.insert(id);
    }
    for (const std::string &id : ctx.backupIdsOfThisSave()) {
        keep.insert(id);
    }
    infrastructure::backup::FilesystemBackupStore store(backupDir);
    std::map<std::string, std::uint64_t> staleNow;
    try {
        if (ctx.replacedUnreadableNote()) {
            throw std::runtime_error(UnreadableNote);
        }
        for (const auto &record : store.staleAutomaticRecords(undoableBackupIds(backupDir, std::move(keep)))) {
            staleNow[record.id] = record.sizeBytes;
        }
    } catch (const std::exception &e) {
        if (ctx.stickWentAway()) {
            return leaveForPull();
        }
        m_skipped = total;
        ctx.addSummaryNote(QStringLiteral("No backup was deleted: the stick's backups could not be read (%1). Check "
                                          "the stick, then save again.")
                               .arg(QString::fromStdString(e.what())));
        return ChangeOutcome::skip();
    }

    int removed = 0;
    int stillNeeded = 0;
    int stagedNeeds = 0;
    int failed = 0;
    int notReached = 0;
    int pulledLeft = 0;
    std::uint64_t freed = 0;
    for (size_t i = 0; i < m_ids.size(); ++i) {  // oldest first
        const std::string &id = m_ids[i];
        if (ctx.stickWentAway()) {
            pulledLeft = total - static_cast<int>(i);
            break;
        }
        if (ctx.cancel().cancelled()) {
            notReached = total - static_cast<int>(i);
            break;
        }
        const auto stale = staleNow.find(id);
        if (stale == staleNow.end()) {
            ++stillNeeded;
            ctx.log().record("cleanup: backup from an earlier save is needed for undo now, left alone -> " + id);
            continue;
        }
        // A record a change staged on another page reads from (#471).
        if (ctx.stagedChangeNeeds(pathToUtf8(pathFromUtf8(backupDir) / pathFromUtf8(id)))) {
            ++stagedNeeds;
            ctx.log().record("cleanup: a change staged and not saved yet reads this backup, left alone -> " + id);
            continue;
        }
        ctx.status(QStringLiteral("Deleting backup %1 of %2").arg(i + 1).arg(total));
        ctx.aboutToRemoveForGood();
        if (store.remove(id)) {
            ++removed;
            freed += stale->second;
            ctx.log().record("cleanup: deleted backup from an earlier save, no longer needed for undo -> " + id);
        } else if (ctx.stickWentAway()) {
            // Not there because the stick is not (#232): this one and the
            // rest are left for when it is back.
            pulledLeft = total - static_cast<int>(i);
            break;
        } else {
            ++failed;
            ctx.log().record("cleanup: failed to delete backup from an earlier save -> " + id);
        }
    }
    m_skipped = stillNeeded + stagedNeeds + failed + notReached + pulledLeft;
    if (removed > 0) {
        for (const QString &sentence : freeUpSpaceCannotBeUndone(0, 0, removed, freed, 0, 0)) {
            ctx.addSummaryNote(sentence);
        }
    }
    if (stillNeeded > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 kept, because Undo Last Save may need %2 now.")
                               .arg(count(stillNeeded, "backup was", "backups were"),
                                    stillNeeded == 1 ? QStringLiteral("it") : QStringLiteral("them")));
    }
    if (stagedNeeds > 0) {
        ctx.addSummaryNote(neededNote(stagedNeeds, "backup was", "backups were"));
    }
    if (failed > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 could not be deleted and %2 still on the stick. Another program may "
                                          "have %3 open; close it, then try again.")
                               .arg(count(failed, "backup", "backups"),
                                    failed == 1 ? QStringLiteral("is") : QStringLiteral("are"),
                                    failed == 1 ? QStringLiteral("it") : QStringLiteral("them")));
    }
    if (notReached > 0) {
        ctx.addSummaryNote(QStringLiteral("Stopped at your request: %1 not deleted.")
                               .arg(count(notReached, "backup was", "backups were")));
    }
    if (pulledLeft > 0) {
        ctx.log().record("free up space: the stick was removed during the save, backups not deleted: "
                         + std::to_string(pulledLeft));
        ctx.addSummaryNote(pulledNote(count(pulledLeft, "backup was", "backups were"), QStringLiteral("deleted")));
    }
    return removed == 0 ? ChangeOutcome::skip() : ChangeOutcome::success();
}

// --- The kept original analyses -------------------------------------------

RemoveKeptAnalysisChange::RemoveKeptAnalysisChange(QString libraryPath, QString enginePath,
                                                   std::vector<KeptAnalysisToRemove> entries)
    : m_libraryPath(std::move(libraryPath)), m_enginePath(std::move(enginePath)), m_entries(std::move(entries))
{
}

std::uint64_t RemoveKeptAnalysisChange::bytes() const
{
    std::uint64_t sum = 0;
    for (const auto &entry : m_entries) {
        sum += entry.info.bytes;
    }
    return sum;
}

QString RemoveKeptAnalysisChange::description() const
{
    return QStringLiteral("Remove %1 (%2)")
        .arg(count(static_cast<qsizetype>(m_entries.size()), "kept original analysis", "kept original analyses"),
             freeUpSpaceSize(bytes()));
}

std::vector<BackupTarget> RemoveKeptAnalysisChange::filesToBackup(SaveContext &) const
{
    std::vector<std::string> records;
    for (const auto &entry : m_entries) {
        records.push_back(entry.info.record);
    }
    return freeUpSpaceBackupSet(pathToUtf8(stickRootOf(m_libraryPath)), records);
}

ChangeOutcome RemoveKeptAnalysisChange::apply(SaveContext &ctx)
{
    m_skipped = 0;
    const int total = static_cast<int>(m_entries.size());
    const fs::path root = stickRootOf(m_libraryPath);
    const fs::path engineLibrary = m_enginePath.isEmpty() ? root / "Engine Library" : pathFromUtf8(m_enginePath.toStdString());
    int removed = 0;
    int back = 0;
    int needed = 0;
    int unknown = 0;
    std::string firstUnknown;
    int mended = 0;
    std::string firstMended;
    int unreadNow = 0;
    std::string firstUnreadNow;
    int failed = 0;
    int notReached = 0;
    int pulledLeft = 0;
    std::uint64_t freed = 0;
    QString firstFailure;
    std::set<std::string> touched;
    infrastructure::paths::FolderNames folders;
    for (size_t i = 0; i < m_entries.size(); ++i) {
        const KeptAnalysisToRemove &entry = m_entries[i];
        // Before the cancel: a stick that went is said as such (#232). And
        // before the track check, which finds every track of a stick
        // that went gone.
        if (ctx.stickWentAway()) {
            pulledLeft = total - static_cast<int>(i);
            break;
        }
        if (ctx.cancel().cancelled()) {
            notReached = total - static_cast<int>(i);
            break;
        }
        // One a staged restore puts back (#471).
        if (ctx.stagedChangeNeeds(entry.info.file)
            || (!entry.info.record.empty() && ctx.stagedChangeNeeds(entry.info.record))) {
            ++needed;
            ctx.log().record("free up space: kept analysis left alone, a change staged and not saved yet reads it -> "
                             + entry.info.file);
            continue;
        }
        // A track gone when the page listed it may be back: its kept
        // analysis is then one to restore from, not to lose.
        if (entry.gone) {
            std::string why;
            const infrastructure::Presence track =
                keptAnalysisTrack(entry.kind, entry.info, root, engineLibrary, folders, &why);
            if (track == infrastructure::Presence::There) {
                ++back;
                ctx.log().record("free up space: kept analysis left alone, its track is on the stick again -> "
                                 + entry.info.file);
                continue;
            }
            if (track == infrastructure::Presence::CannotTell) {
                if (unknown++ == 0) {
                    firstUnknown = why;
                }
                ctx.log().record("free up space: kept analysis left alone, " + why + " -> " + entry.info.file);
                continue;
            }
        }
        // Listed as damaged, maybe a while ago, and removing cannot be
        // undone: read it again first.
        if (entry.info.damaged) {
            std::string why;
            const auto now = infrastructure::local::keptFileNow(pathFromUtf8(entry.info.file),
                                                                entry.kind == QStringLiteral("engine"), &why);
            const std::string name = pathToUtf8(pathFromUtf8(entry.info.file).filename());
            if (now == infrastructure::local::KeptFileNow::Readable) {
                if (mended++ == 0) {
                    firstMended = name;
                }
                ctx.log().record("free up space: kept analysis left alone, it can be read now -> " + entry.info.file);
                continue;
            }
            if (now == infrastructure::local::KeptFileNow::NotRead) {
                if (unreadNow++ == 0) {
                    firstUnreadNow = name + ": " + why;
                }
                ctx.log().record("free up space: kept analysis left alone, " + why + " -> " + entry.info.file);
                continue;
            }
        }
        ctx.status(QStringLiteral("Removing kept analysis %1 of %2").arg(i + 1).arg(total));
        // The entry first, then its record: an entry is never left with a
        // record that no longer describes it.
        std::string failure;
        ctx.aboutToRemoveForGood();
        touched.insert(entry.info.file);
        // Asked first: removeEntry() answers done for a name that is not
        // there, which under a stick that went is every name (#232). The
        // name itself (a link too), spelled as removeEntry() spells it.
        std::error_code thereError;
        const fs::file_status there =
            fs::symlink_status(infrastructure::longPathSafe(pathFromUtf8(entry.info.file)), thereError);
        const bool wasThere = fs::status_known(there) && fs::exists(there);
        const bool entryRemoved = infrastructure::removeEntry(pathFromUtf8(entry.info.file), failure);
        bool ok = entryRemoved;
        if (ok && !entry.info.record.empty()) {
            touched.insert(entry.info.record);
            ok = infrastructure::removeEntry(pathFromUtf8(entry.info.record), failure);
        }
        // The rule of all three changes (#232): one that was there and
        // was removed counts as done, also when the stick goes right
        // after; one only answered done because the stick went counts as
        // not done, with the rest.
        // The analysis is the entry: once that is gone it counts removed,
        // whatever became of its record, which is said in the log.
        if (ctx.stickWentAway()) {
            if (entryRemoved && wasThere) {
                infrastructure::fsyncDirectoryContaining(entry.info.file);
                ++removed;
                freed += entry.info.bytes;
                ctx.log().record("free up space: removed kept original analysis, the stick went away right after "
                                 "(its record may be left) -> "
                                 + entry.info.file);
                pulledLeft = total - static_cast<int>(i) - 1;
            } else {
                pulledLeft = total - static_cast<int>(i);
                ctx.log().record("free up space: the stick went away, kept analysis not removed -> "
                                 + entry.info.file);
            }
            break;
        }
        if (ok) {
            infrastructure::fsyncDirectoryContaining(entry.info.file);
            ++removed;
            freed += entry.info.bytes;
            ctx.log().record("free up space: removed kept original analysis -> " + entry.info.file);
        } else {
            ++failed;
            if (firstFailure.isEmpty()) {
                firstFailure = QString::fromStdString(failure);
            }
            ctx.log().record("free up space: could not remove kept original analysis -> " + entry.info.file + " ("
                             + failure + ")");
        }
    }
    // The playlist and row menus go by the kept folders' names and records.
    noteKeptAnalysisFilesChanged(root, touched);
    m_skipped = back + needed + unknown + mended + unreadNow + failed + notReached + pulledLeft;
    if (removed > 0) {
        for (const QString &sentence : freeUpSpaceCannotBeUndone(0, 0, 0, 0, removed, freed)) {
            ctx.addSummaryNote(sentence);
        }
    }
    if (needed > 0) {
        ctx.addSummaryNote(neededNote(needed, "kept original analysis was", "kept original analyses were"));
    }
    if (back > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 kept, because %2 on the stick again under the name it was kept for.")
                               .arg(count(back, "original analysis was", "original analyses were"),
                                    back == 1 ? QStringLiteral("its track is") : QStringLiteral("their tracks are")));
    }
    if (unknown > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 left alone: whether %2 on the stick cannot be told (%3%4). Check the "
                                          "stick, then open Free Up Space again.")
                               .arg(count(unknown, "kept original analysis was", "kept original analyses were"),
                                    unknown == 1 ? QStringLiteral("its track is") : QStringLiteral("their tracks are"),
                                    unknown == 1 ? QString() : QStringLiteral("the first: "),
                                    QString::fromStdString(firstUnknown)));
    }
    if (mended > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 left alone: listed as damaged, and %2 be read now (%3%4). Open Free Up "
                                          "Space again.")
                               .arg(count(mended, "kept original analysis was", "kept original analyses were"),
                                    mended == 1 ? QStringLiteral("it can") : QStringLiteral("they can"),
                                    mended == 1 ? QString() : QStringLiteral("the first: "),
                                    QString::fromStdString(firstMended)));
    }
    if (unreadNow > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 left alone: %2 not be read again before removing (%3%4). Check the "
                                          "stick, then open Free Up Space again.")
                               .arg(count(unreadNow, "kept original analysis was", "kept original analyses were"),
                                    unreadNow == 1 ? QStringLiteral("it could") : QStringLiteral("they could"),
                                    unreadNow == 1 ? QString() : QStringLiteral("the first: "),
                                    QString::fromStdString(firstUnreadNow)));
    }
    if (failed > 0) {
        ctx.addSummaryNote(QStringLiteral("%1 could not be removed (%2) and %3 still on the stick. Check the stick, "
                                          "then try again.")
                               .arg(count(failed, "kept original analysis", "kept original analyses"), firstFailure,
                                    failed == 1 ? QStringLiteral("is") : QStringLiteral("are")));
    }
    if (notReached > 0) {
        ctx.addSummaryNote(QStringLiteral("Stopped at your request: %1 not removed.")
                               .arg(count(notReached, "kept original analysis was", "kept original analyses were")));
    }
    if (pulledLeft > 0) {
        ctx.addSummaryNote(pulledNote(count(pulledLeft, "kept original analysis was", "kept original analyses were"),
                                      QStringLiteral("removed")));
    }
    return removed == 0 ? ChangeOutcome::skip() : ChangeOutcome::success();
}

}  // namespace seabass::gui
