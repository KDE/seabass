// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/open_stick_backup.hpp"

#include <fstream>
#include <memory>
#include <system_error>

#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/scratch_dir_guard.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_path_sanitizer.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"

namespace seabass::application
{

namespace fs = std::filesystem;
namespace sb = infrastructure::stick_backup;

namespace
{

bool startsWith(const std::string &text, const std::string &prefix)
{
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

// A backup is writing into the archive right now (#270 point 8, #342): its
// update has a journal beside it, and the run holds the archive's lock
// (BackupStick, from its first append until Keep or Discard). What is in
// the file then is neither the old backup nor the new one. A journal no
// one holds the lock for is a run that crashed, which opening has always
// read past; a restore holds the lock but writes no journal, and only
// reads the archive, so it may be browsed meanwhile.
bool backupWritesInto(const fs::path &archivePath)
{
    std::error_code ec;
    const fs::path journalPath = sb::journal::journalPathFor(archivePath);
    if (fs::file_size(journalPath, ec) == 0 || ec) {
        return false;
    }
    try {
        if (sb::journal::read(sb::PosixArchiveFile(journalPath, sb::PosixArchiveFile::OpenMode::ReadOnly)).kind
            == sb::JournalState::Kind::Absent) {
            return false;
        }
    } catch (const std::exception &) {
        return false;  // gone meanwhile: the run has just ended
    }
    const fs::path lockPath = sb::journal::lockPathFor(archivePath);
    if (!fs::exists(lockPath, ec)) {
        return false;  // looking makes no lock file
    }
    try {
        const infrastructure::backup::StickWriteLock probe(lockPath);
    } catch (const infrastructure::backup::StickBusyError &) {
        return true;
    } catch (const std::exception &) {
        // A folder nobody can write to: no backup writes there either.
    }
    return false;
}

}  // namespace

bool OpenStickBackup::isAnalysisEntry(const std::string &entryName)
{
    return startsWith(entryName, "PIONEER/USBANLZ/");
}

bool OpenStickBackup::isCatalogEntry(const std::string &entryName)
{
    // Files sitting *directly* in PIONEER/rekordbox/ (export.pdb,
    // exportLibrary.db and its WAL, the device settings files) or
    // directly in Engine Library/Database2/ (m.db and its WAL).
    //
    // Directly, not recursively: Database2 also carries OverviewData/,
    // one small .rgb file per track, which nothing in Seabass reads --
    // Engine waveforms come out of m.db through libdjinterop
    // (LibdjinteropWaveformReader uses track->waveform()), not from those
    // files. Taking the whole subtree extracted 700 files and 7.2 MB
    // instead of 5 files and 2 MB, for data no page would ever open.
    for (const std::string &dir : {std::string("PIONEER/rekordbox/"), std::string("Engine Library/Database2/")}) {
        if (startsWith(entryName, dir) && entryName.find('/', dir.size()) == std::string::npos) {
            return true;
        }
    }
    return false;
}

OpenedStickBackup OpenStickBackup::execute(const fs::path &archivePath, const fs::path &cacheRootAsGiven)
{
    OpenedStickBackup result;
    if (backupWritesInto(archivePath)) {
        result.error = "A backup is being written into " + pathToUtf8(archivePath.filename())
                       + " right now, so it is not opened while it changes. Open it again when the backup is done.";
        return result;
    }
    // Absolute, so the folder the leftovers are removed in is a real one:
    // a bare relative name has an empty parent, and every removal below
    // would be refused, the best-effort one at the end without a word.
    std::error_code absoluteEc;
    const fs::path cacheRoot = fs::absolute(cacheRootAsGiven, absoluteEc);
    if (absoluteEc || cacheRoot.empty()) {
        result.error = "Could not tell where to open the backup (" + pathToUtf8(cacheRootAsGiven)
                       + "): " + absoluteEc.message() + ". Restart Seabass and open the backup again.";
        return result;
    }

    // First, before the archive is so much as opened: a leftover from an
    // interrupted swap. If the real cache is missing, the leftover is
    // yesterday's copy -- the double-failure case at the end of this
    // function -- and it is put back, not deleted, so that whatever fails
    // from here on (an unreadable archive included) leaves that copy in
    // place. Only a leftover beside an intact cache is cleared, up front,
    // so a failure to clear it stops this open before any extraction
    // rather than after all of it.
    fs::path retired = cacheRoot;
    retired += ".old";
    // The leftovers are removed only inside the folder the caches live in
    // (the browsed-backups folder), never through a link on the way to
    // them; that folder itself may be a link the user made.
    const fs::path cachesFolder = cacheRoot.parent_path();
    std::error_code ec;
    if (fs::exists(retired, ec)) {
        if (!fs::exists(cacheRoot, ec)) {
            fs::rename(retired, cacheRoot, ec);
            if (ec) {
                result.error = "The previous copy of this backup is at " + pathToUtf8(retired)
                               + " and could not be put back: " + ec.message();
                return result;
            }
        } else {
            // removeTree, not remove_all: a link inside the old copy goes as
            // a name, never followed into what it leads to, and a failure is
            // told with the entry that stayed.
            const auto cleared = infrastructure::removeTree(retired, cachesFolder);
            if (cleared.error.category() == infrastructure::treeRemovalCategory()) {
                result.error = "A previous copy of this backup could not be cleared away: " + cleared.why()
                               + ". Delete " + pathToUtf8(retired) + " yourself and open the backup again.";
                return result;
            }
            if (!cleared.ok() || fs::exists(retired, ec)) {
                result.error = "A previous copy of this backup could not be cleared away (" + pathToUtf8(retired)
                               + "). Something still has a file in it open, possibly a scan of this "
                                 "backup that is still running in Seabass; wait for it and try again.";
                if (!cleared.ok()) {
                    result.error += " (" + pathToUtf8(cleared.failedAt) + ": " + cleared.error.message() + ")";
                }
                return result;
            }
        }
    }

    std::unique_ptr<sb::PosixArchiveFile> file;
    std::optional<sb::Zip64Reader> reader;
    try {
        file = std::make_unique<sb::PosixArchiveFile>(archivePath, sb::PosixArchiveFile::OpenMode::ReadOnly);
        reader = sb::Zip64Reader::open(*file);
    } catch (const std::exception &e) {
        result.error = std::string("That backup could not be read: ") + e.what();
        return result;
    }

    // Everything is extracted into a staging directory beside the real
    // one and swapped in only at the end. Two reasons. A re-open that
    // fails part-way (the archive was rewritten, a disk filled up) must
    // leave yesterday's good cache exactly as it was, still browsable with
    // its cues -- not half-replaced and marker-less, which reads as a
    // library with no cues and no explanation. And any reader that opens
    // the real directory while this runs sees a complete state, never one
    // with the marker missing.
    fs::path staging = cacheRoot;
    staging += ".partial";
    const auto stagingCleared = infrastructure::removeTree(staging, cachesFolder);
    if (!stagingCleared.ok()) {
        result.error = "Could not clear the staging directory for the backup: " + stagingCleared.why() + ". Delete "
                       + pathToUtf8(staging) + " yourself and open the backup again.";
        return result;
    }
    fs::create_directories(staging, ec);
    if (ec) {
        result.error = "Could not create a place to open the backup: " + ec.message();
        return result;
    }
    // Whatever happens below, a failure never leaves the staging tree
    // around to be mistaken for a cache. After a successful swap the
    // staging path no longer exists and the guard's remove_all is a
    // no-op -- so there is no "keep" flag to forget to set.
    infrastructure::ScratchDirGuard guard(staging);

    for (std::size_t index = 0; index < reader->entries().size(); ++index) {
        const sb::CentralEntry &entry = reader->entries()[index];
        if (entry.isDirectory) {
            continue;
        }
        if (isAnalysisEntry(entry.name)) {
            result.analysisFilesLeftInArchive++;
            continue;
        }
        if (!isCatalogEntry(entry.name)) {
            result.otherEntriesSkipped++;
            continue;
        }

        // The same rule a restore applies to every entry it writes: an
        // entry name is data from a file the user picked, and ".." or a
        // backslash segment must never resolve outside the cache. A bad
        // name fails the open rather than being skipped, because a backup
        // whose catalog entries are malformed is not one to browse.
        std::string reason;
        const auto safe = sb::sanitizeEntryName(entry.name, sb::hostTargetOs(), &reason);
        if (!safe) {
            result.error = "The backup holds an entry Seabass will not extract (\"" + entry.name + "\"): " + reason;
            return result;
        }

        const fs::path target = staging / *safe;
        fs::create_directories(target.parent_path(), ec);
        if (ec) {
            result.error = "Could not create a directory while opening the backup: " + ec.message();
            return result;
        }
        std::string bytes;
        try {
            // Unchecked, like a file on a real stick: one wrong byte in a
            // catalog is the database's to report when it is opened, not
            // a reason to refuse the whole backup.
            bytes = reader->readEntryToStringUnchecked(index);
        } catch (const std::exception &e) {
            result.error = "Could not read \"" + entry.name + "\" from the backup: " + e.what();
            return result;
        }
        // The same primitive every other catalog write in the app uses:
        // temp file, fsync, rename -- so a crash after the directory swap
        // cannot leave a present-but-empty database. longPathSafe for the
        // cache's depth on Windows, as restore already does for these
        // entries.
        if (!infrastructure::writeFileDurablyAtomic(pathToUtf8(infrastructure::longPathSafe(fs::absolute(target))),
                                                    bytes)) {
            result.error = "Could not write \"" + entry.name + "\" while opening the backup.";
            return result;
        }
        result.filesExtracted++;
        result.bytesExtracted += bytes.size();
    }

    if (result.filesExtracted == 0) {
        result.error = "That backup holds no rekordbox or Engine DJ catalog.";
        return result;
    }

    // The marker that makes the extracted directory self-describing: it
    // is what tells every rekordbox reader built against this root to
    // pull analysis files out of the archive rather than looking for
    // USBANLZ next to the databases (which is not there, on purpose).
    // Written into staging, for the final directory, so it is present and
    // valid the instant the rename lands.
    if (!infrastructure::local::writeBrowsedBackupMarker(staging, archivePath, cacheRoot)) {
        result.error = "Could not record which backup this came from.";
        return result;
    }

    // The row's name comes from the backup's own manifest when it has a
    // readable one; a backup without one still browses, it just gets its
    // name from the directory instead.
    if (auto manifestIndex = reader->findEntry(std::string(sb::ManifestEntryName))) {
        try {
            if (auto manifest = sb::BackupManifest::parse(reader->readEntryToStringUnchecked(*manifestIndex))) {
                result.stickLabel = manifest->stickLabel;
            }
        } catch (const std::exception &) {
        }
    }

    // Swap, in an order where no failure leaves a half-cache behind:
    // the old directory is renamed aside whole (one atomic step, so a
    // reader holding one of its files cannot leave it half-deleted the
    // way remove_all could), the new one is renamed into place, and only
    // then is the old one removed. If the second rename fails, the first
    // is undone and yesterday's cache is exactly where it was.
    const bool hadPrevious = fs::exists(cacheRoot, ec);
    if (hadPrevious) {
        fs::rename(cacheRoot, retired, ec);
        if (ec) {
            result.error = "Could not set aside the previous copy of this backup: " + ec.message()
                           + " (a scan of it may still be running in Seabass; wait for it and try again).";
            return result;
        }
    }
    fs::rename(staging, cacheRoot, ec);
    if (ec) {
        result.error = "Could not move the opened backup into place: " + ec.message();
        if (hadPrevious) {
            std::error_code undo;
            fs::rename(retired, cacheRoot, undo);
            if (undo) {
                result.error += " The previous copy is still intact at " + pathToUtf8(retired) + ".";
            }
        }
        return result;
    }
    if (hadPrevious) {
        // Best effort: a file still open in the retired tree just delays
        // its removal to the next open; the live cache is complete either
        // way.
        (void) infrastructure::removeTreeBestEffort(retired, cachesFolder);
    }

    result.libraryRoot = cacheRoot;
    return result;
}

}  // namespace seabass::application
