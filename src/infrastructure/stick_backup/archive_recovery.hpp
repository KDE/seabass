// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "infrastructure/stick_backup/archive_file.hpp"

namespace seabass::infrastructure::stick_backup
{

struct RecoveryOutcome
{
    enum class Action
    {
        Nothing,             // no journal: the archive was left in a settled state
        ConfirmedComplete,   // journal outlived a finished update; only the journal was cleared
        RolledBack,          // archive truncated back to its pre-update length
        ClearedCorruptJournal,  // journal never finished being written; archive untouched
        // The update did not verify, but the archive's manifest is in a
        // format version only a newer Seabass knows: what this one counts
        // as unfinished may be that Seabass's finished update. Archive and
        // journal untouched; opening it then says a newer Seabass made it.
        RefusedNewerVersion,
        // There was no archive before the update (preLength 0), the update
        // did not verify, but the archive opens and its manifest still
        // reads: a finished first backup over one damaged byte. The archive
        // is kept whole and only the journal is cleared; `detail` names the
        // damaged entries, and whatever reads the backup next (restore,
        // analysis) reports them damaged, per file.
        KeptWithDamagedEntries,
    };
    Action action = Action::Nothing;
    std::uint64_t truncatedFrom = 0;
    std::uint64_t truncatedTo = 0;
    std::string detail;
    // KeptWithDamagedEntries: the names of the entries whose bytes do not
    // match their checksum. A backup that goes on from this archive reads
    // these files from the stick again instead of carrying them over.
    std::vector<std::string> damagedEntries;
};

// Run before anything else touches an archive. Applies the rule from
// docs/stick-backup-plan.md: a present journal means an update did not
// confirm, but it must not blindly truncate -- the crash may have landed
// after the new trailer was durable and before the journal's clear was.
// So: if the archive parses at its current length, every entry written
// beyond the journaled pre-update length verifies and the manifest is
// intact, the update is complete and only the journal is cleared;
// otherwise the archive is truncated back and the old end-of-central-
// directory record is checked for being where the journal said.
//
// Except: an archive whose manifest says a newer Seabass wrote it is
// never truncated (RefusedNewerVersion), as this Seabass cannot tell
// whether that update finished. And an archive with no bytes before the
// update (preLength 0) that opens and whose manifest still reads is kept
// whole (KeptWithDamagedEntries), however many entries are damaged: a
// first backup cut back to 0 bytes would be gone entirely over one
// changed byte.
//
// After a successful return the archive either parses, or is empty (a
// rolled-back first backup -- the caller removes the file). Throws
// ArchiveFormatError if neither state can be reached, which means the
// bytes before the journaled length were damaged too and the backup
// needs a human.
//
// `clearJournalWhenKept`: for KeptWithDamagedEntries, whether the journal
// is cleared. Only a caller that goes on to read the damaged entries
// from the stick again (BackupStick) clears it; anyone else leaves it,
// so that the knowledge of which entries are damaged is still there for
// the next backup.
RecoveryOutcome recoverOnOpen(ArchiveFile &archive, ArchiveFile &journalFile, bool clearJournalWhenKept = true);

// The rule for a journal that outlived a finished first backup, in one
// helper so every reader of a journaled archive applies the same one:
// with a journaled preLength of 0 there is nothing to roll back to, so
// an archive that opens, whose manifest still parses (read unchecked,
// as a plain open does) and in which verifyArchiveTail found damaged
// entries counts as finished and is kept whole -- cutting it to 0 bytes would
// throw the whole backup away over one changed byte. The damaged entries
// are reported per file by whatever reads the backup next (restore,
// analysis). recoverOnOpen and the restore's preview (unfinishedUpdate
// in restore_stick_backup.cpp) both decide with this.
bool finishedFirstBackup(const ArchiveFile &archive, std::uint64_t preLength, const std::vector<std::string> &damagedEntries,
                         bool manifestAgrees);

}  // namespace seabass::infrastructure::stick_backup
