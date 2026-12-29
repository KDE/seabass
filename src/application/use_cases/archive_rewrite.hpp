// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"

namespace seabass::application
{

// One archive opened for a rewrite (a compaction, a vacuum): the same
// recovering open for both, because the journal is replayed or discarded
// and the archive truncated to the last committed length, which only the
// caller holding the archive lock may do.
struct OpenedForRewrite
{
    std::unique_ptr<infrastructure::stick_backup::PosixArchiveFile> archive;
    std::unique_ptr<infrastructure::stick_backup::PosixArchiveFile> journal;
    std::optional<infrastructure::stick_backup::Zip64Reader> reader;
    std::optional<infrastructure::stick_backup::BackupManifest> manifest;
    std::string error;

    // recover: replay/discard the journal, which truncates the archive to
    // the last committed length. Only the caller holding the archive lock
    // may do that; a preflight that runs while another instance appends
    // would cut its run short and, on Windows, zero-fill the rest of it.
    // `action` names the rewrite in the "there is no backup to ..." error.
    bool open(const std::filesystem::path &archivePath, bool recover, const char *action);
};

// What opening an existing backup for a change found in its manifest.
enum class ManifestOpen
{
    Ok,            // parsed from the checked read
    NewerVersion,  // written by a newer Seabass, wrong CRC or not
    Damaged,       // the checked read failed, but the unchecked text still parses
    Unreadable     // damaged beyond parsing; `error` says why
};

// The one read-and-classify of the manifest entry every writer that opens
// an existing backup does: the checked read first (a wrong CRC is
// damage), and only when that fails the unchecked one, because the
// damaged text may still parse and then the backup can still be restored.
// `error` carries the checked read's failure for the Unreadable case.
ManifestOpen checkBackupManifest(const infrastructure::stick_backup::Zip64Reader &reader, std::size_t manifestIndex,
                                 infrastructure::stick_backup::BackupManifest &manifest, std::string &error);

// What became of the archive in replaceArchive().
enum class ArchiveReplaced
{
    No,         // the old one stands, the new copy is still at its temporary path
    Yes,
    NotSure     // replaced, and the drive did not confirm it (#576): not a failure
};

// Replace `archivePath` with `tempPath`. POSIX rename is atomic and just
// needs the directory flushed afterwards; on Windows a scanner or
// Explorer may hold the old file briefly, hence the retries. `message` says
// why not for No, and what to do for NotSure.
ArchiveReplaced replaceArchive(const std::filesystem::path &tempPath, const std::filesystem::path &archivePath,
                               std::string &message);

// Flushes the folders of `renamed`, the old and new names of a backup's files
// just renamed. Empty when the drive took it, or cannot be asked to at all (some
// network folders); otherwise newNameNotSureText() of the backup, which is at
// `archivePath` now (#576).
std::string flushNewName(const std::filesystem::path &archivePath, const std::vector<std::filesystem::path> &renamed);
std::string newNameNotSureText(bool backupIsThere, bool onThisComputersDisk);

}  // namespace seabass::application
