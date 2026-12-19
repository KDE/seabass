// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/archive_recovery.hpp"

#include <optional>
#include <string>

#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::infrastructure::stick_backup
{

namespace
{

// One open of the archive, one unchecked read of its manifest (a plain
// open reads it the same way): whether the manifest still parses, and
// whether a parse failure is only a format version this Seabass does
// not know. One that cannot be read that far (a torn central directory)
// is neither: nothing says it is newer, and it is not readable.
struct ManifestState
{
    bool manifestReadable = false;
    bool newerVersion = false;
};

ManifestState readManifestState(const ArchiveFile &archive)
{
    ManifestState state;
    std::optional<Zip64Reader> reader = Zip64Reader::tryOpen(archive, nullptr);
    if (!reader) {
        return state;
    }
    std::optional<std::size_t> manifestIndex = reader->findEntry(ManifestEntryName);
    if (!manifestIndex) {
        return state;
    }
    std::string parseError;
    try {
        if (BackupManifest::parse(reader->readEntryToStringUnchecked(*manifestIndex), &parseError)) {
            state.manifestReadable = true;
        }
    } catch (const ArchiveFormatError &) {
        return state;
    }
    state.newerVersion = isUnsupportedManifestVersion(parseError);
    return state;
}

}  // namespace

bool finishedFirstBackup(const ArchiveFile &archive, std::uint64_t preLength, const std::vector<std::string> &damagedEntries,
                         bool manifestAgrees)
{
    // A first backup leaves nothing to roll back to: cutting the archive
    // to 0 bytes would throw a finished backup away over one damaged
    // byte. It opens and its manifest still reads, so it is kept whole;
    // the damaged entries are reported per file by whatever reads the
    // backup next (restore, analysis). recoverOnOpen and the restore's
    // preview (unfinishedUpdate) both decide with this one helper.
    //
    // Only when ALL its damage is in entries, named, with the manifest
    // describing exactly the entries there are: a manifest that disagrees
    // with its entries (a row with no entry, an entry it does not list, a
    // row that differs), alone or beside damaged entries, names nothing that
    // could be read from the stick again, and a backup built on it fails at
    // its next run. That archive is cut to nothing as before, and the next
    // backup is a fresh first one.
    return preLength == 0 && !damagedEntries.empty() && manifestAgrees && readManifestState(archive).manifestReadable;
}

RecoveryOutcome recoverOnOpen(ArchiveFile &archive, ArchiveFile &journalFile, bool clearJournalWhenKept)
{
    RecoveryOutcome outcome;
    JournalState state = journal::read(journalFile);
    if (state.kind == JournalState::Kind::Absent) {
        return outcome;
    }
    if (state.kind == JournalState::Kind::Corrupt) {
        // begin() writes the record and barriers it before the first
        // append, so a half-written journal means nothing was appended.
        journal::clear(journalFile);
        outcome.action = RecoveryOutcome::Action::ClearedCorruptJournal;
        return outcome;
    }

    const JournalRecord &record = state.record;
    if (archive.size() < record.preLength) {
        throw ArchiveFormatError("archive is shorter than its journaled pre-update length");
    }

    std::vector<std::string> damagedEntries;
    bool manifestAgrees = true;
    std::string error;
    if (verifyArchiveTail(archive, record.preLength, &error, nullptr, &damagedEntries, &manifestAgrees)) {
        journal::clear(journalFile);
        outcome.action = RecoveryOutcome::Action::ConfirmedComplete;
        return outcome;
    }

    const ManifestState manifestState = readManifestState(archive);
    outcome.detail = error;
    if (manifestState.newerVersion) {
        outcome.action = RecoveryOutcome::Action::RefusedNewerVersion;
        return outcome;
    }
    if (finishedFirstBackup(archive, record.preLength, damagedEntries, manifestAgrees)) {
        if (clearJournalWhenKept) {
            journal::clear(journalFile);
        }
        outcome.action = RecoveryOutcome::Action::KeptWithDamagedEntries;
        outcome.damagedEntries = damagedEntries;
        if (!damagedEntries.empty()) {
            outcome.detail += "; damaged entries:";
            for (const std::string &name : damagedEntries) {
                outcome.detail += " ";
                outcome.detail += name;
            }
        }
        return outcome;
    }
    outcome.truncatedFrom = archive.size();
    outcome.truncatedTo = record.preLength;
    archive.truncate(record.preLength);
    archive.barrier();

    if (record.preLength > 0) {
        std::string oldError;
        std::optional<Zip64Reader> old = Zip64Reader::tryOpen(archive, &oldError);
        if (!old || old->layout().endOfCentralDirectoryOffset != record.preEocdOffset) {
            throw ArchiveFormatError("archive does not read back after rolling the update back: "
                                     + (old ? std::string("EOCD not where the journal recorded it") : oldError));
        }
    }
    journal::clear(journalFile);
    outcome.action = RecoveryOutcome::Action::RolledBack;
    return outcome;
}

}  // namespace seabass::infrastructure::stick_backup
