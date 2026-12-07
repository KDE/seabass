// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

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

// Replace `archivePath` with `tempPath`. POSIX rename is atomic and just
// needs the directory flushed afterwards; on Windows a scanner or
// Explorer may hold the old file briefly, hence the retries.
bool replaceArchive(const std::filesystem::path &tempPath, const std::filesystem::path &archivePath, std::string &error);

}  // namespace seabass::application
