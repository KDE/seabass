// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/restore_stick_backup.hpp"

namespace seabass::application
{

// One full stick backup as Manage Backups lists it.
struct ManagedStickBackup
{
    StickBackupDescription description;
    // From the library fingerprint the backup recorded; nullopt for a
    // backup written before fingerprints existed, or of an unreadable
    // library.
    std::optional<std::size_t> trackCount;
    std::optional<std::size_t> playlistCount;
    // The backup the stick being looked at relates to (see
    // StickBackupAdvice::backupPath), so the page can put it first.
    bool isCurrentStick = false;
    // What vacuuming this backup would reclaim (SQLite freelist pages plus
    // zip dead space), read from entry headers only; 0 for an unreadable
    // backup or one with nothing to gain.
    std::uint64_t vacuumReclaimableBytes = 0;
    bool vacuumSuggested = false;
    // Non-empty: this backup is not deleted (see archive_refusal.hpp), and
    // the sentence says why.
    std::string deleteRefusal;
};

struct DeleteStickBackupResult
{
    enum class Status
    {
        Deleted,
        Busy,    // a backup, restore, compaction or vacuum is writing this archive right now
        Refused, // write-protected, a link, or could not be checked (message says which)
        Changed, // `stillTheOne` said no: left alone
        Gone,    // not there any more; a journal it left behind was removed
        Failed,  // the filesystem refused
    };
    Status status = Status::Failed;
    std::string message;
};

// Listing and deleting the full stick backups in the backup folder --
// everything Manage Backups does that is not browsing.
class ManageStickBackups
{
public:
    // Every archive in `directory`: the one at `currentArchive` (may be
    // empty) first, then readable ones newest first, unreadable ones last.
    static std::vector<ManagedStickBackup> list(const std::filesystem::path &directory,
                                                const std::filesystem::path &currentArchive);

    // Deletes the archive (or, when that is gone already, the journal it
    // left: the next backup under the name would fail on it) together with
    // its journal and any vacuum
    // leftovers beside it (.vacuuming, .vacuum-work; the lock file stays;
    // see the definition for why). Takes
    // the archive's own write lock first -- the one BackupStick,
    // RestoreStickBackup, CompactStickBackup and VacuumStickBackup hold for
    // their whole run -- so an archive something is still writing is
    // refused, not pulled out from under it, whichever process or window
    // that is. A write-protected archive or a link is refused before any of
    // that (archive_refusal.hpp): pass the path as listed, links and all.
    // `stillTheOne`, when given, is asked with that lock held, right before
    // the archive goes: whether it is still the file the person agreed to
    // delete. No backup can finish between its answer and the delete.
    static DeleteStickBackupResult remove(const std::filesystem::path &archivePath,
                                          const std::function<bool()> &stillTheOne = {});
};

}  // namespace seabass::application
