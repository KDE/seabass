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

// Whether the archive opens and carries a manifest that still parses.
// The manifest is read unchecked, as a plain open does: a wrong CRC
// whose text still parses describes an archive that is still whole
// enough to keep.
bool opensWithReadableManifest(const ArchiveFile &archive)
{
    std::optional<Zip64Reader> reader = Zip64Reader::tryOpen(archive, nullptr);
    if (!reader) {
        return false;
    }
    std::optional<std::size_t> manifestIndex = reader->findEntry(ManifestEntryName);
    if (!manifestIndex) {
        return false;
    }
    try {
        return BackupManifest::parse(reader->readEntryToStringUnchecked(*manifestIndex), nullptr).has_value();
    } catch (const ArchiveFormatError &) {
        return false;
    }
}

// Whether the archive, as it stands, carries a manifest in a format
// version this Seabass does not know. One that cannot be read that far
// (a torn central directory) answers false: nothing says it is newer.
bool manifestFromNewerSeabass(const ArchiveFile &archive)
{
    std::optional<Zip64Reader> reader = Zip64Reader::tryOpen(archive, nullptr);
    if (!reader) {
        return false;
    }
    std::optional<std::size_t> manifestIndex = reader->findEntry(ManifestEntryName);
    if (!manifestIndex) {
        return false;
    }
    std::string parseError;
    try {
        if (BackupManifest::parse(reader->readEntryToStringUnchecked(*manifestIndex), &parseError)) {
            return false;
        }
    } catch (const ArchiveFormatError &) {
        return false;
    }
    return isUnsupportedManifestVersion(parseError);
}

}  // namespace

RecoveryOutcome recoverOnOpen(ArchiveFile &archive, ArchiveFile &journalFile)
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
    std::string error;
    if (verifyArchiveTail(archive, record.preLength, &error, nullptr, &damagedEntries)) {
        journal::clear(journalFile);
        outcome.action = RecoveryOutcome::Action::ConfirmedComplete;
        return outcome;
    }

    outcome.detail = error;
    if (manifestFromNewerSeabass(archive)) {
        outcome.action = RecoveryOutcome::Action::RefusedNewerVersion;
        return outcome;
    }
    if (record.preLength == 0 && opensWithReadableManifest(archive)) {
        // A first backup leaves nothing to roll back to: cutting the
        // archive to 0 bytes would throw a finished backup away over one
        // damaged byte. It opens and its manifest still reads, so it is
        // kept whole; the damaged entries are reported by whatever reads
        // the backup next (restore, analysis), per file.
        journal::clear(journalFile);
        outcome.action = RecoveryOutcome::Action::KeptWithDamagedEntries;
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
