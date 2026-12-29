// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/archive_rewrite.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <set>
#include <system_error>
#include <thread>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_placement.hpp"
#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace seabass::application
{

namespace fs = std::filesystem;

bool OpenedForRewrite::open(const fs::path &archivePath, bool recover, const char *action)
{
    using infrastructure::stick_backup::PosixArchiveFile;
    try {
        archive = std::make_unique<PosixArchiveFile>(archivePath, recover ? PosixArchiveFile::OpenMode::ReadWrite
                                                                          : PosixArchiveFile::OpenMode::ReadOnly);
        if (recover) {
            journal = std::make_unique<PosixArchiveFile>(infrastructure::stick_backup::journal::journalPathFor(archivePath),
                                                         PosixArchiveFile::OpenMode::ReadWrite);
            infrastructure::stick_backup::recoverOnOpen(*archive, *journal, false);
        }
    } catch (const std::exception &e) {
        error = std::string("could not open the backup archive: ") + e.what();
        return false;
    }
    if (archive->size() == 0) {
        error = std::string("there is no backup to ") + action;
        return false;
    }
    std::string openError;
    reader = infrastructure::stick_backup::Zip64Reader::tryOpen(*archive, &openError);
    if (!reader) {
        error = "the backup archive is unreadable: " + openError;
        return false;
    }
    std::optional<std::size_t> manifestIndex = reader->findEntry(infrastructure::stick_backup::ManifestEntryName);
    std::string manifestError;
    bool manifestOk = false;
    if (manifestIndex) {
        infrastructure::stick_backup::BackupManifest parsed;
        switch (checkBackupManifest(*reader, *manifestIndex, parsed, manifestError)) {
        case ManifestOpen::Ok:
            manifest = std::move(parsed);
            manifestOk = true;
            break;
        case ManifestOpen::NewerVersion:
            error = std::string(infrastructure::stick_backup::NewerSeabassBackupMessage);
            return false;
        case ManifestOpen::Damaged:
            error = std::string(infrastructure::stick_backup::DamagedManifestRefusal);
            return false;
        case ManifestOpen::Unreadable:
            break;
        }
    }
    if (!manifestOk) {
        error = "the backup archive's manifest is missing or damaged: " + manifestError;
        return false;
    }
    return true;
}

ManifestOpen checkBackupManifest(const infrastructure::stick_backup::Zip64Reader &reader, std::size_t manifestIndex,
                                 infrastructure::stick_backup::BackupManifest &manifest, std::string &error)
{
    using infrastructure::stick_backup::ArchiveFormatError;
    using infrastructure::stick_backup::BackupManifest;
    std::optional<BackupManifest> parsed;
    try {
        parsed = BackupManifest::parse(reader.readEntryToString(manifestIndex), &error);
    } catch (const ArchiveFormatError &e) {
        // An entry that cannot be read is a damaged manifest, the same
        // as one that does not parse.
        error = e.what();
    }
    if (parsed) {
        manifest = *parsed;
        return ManifestOpen::Ok;
    }
    // A wrong CRC in the manifest does not mean the music is gone: read
    // it unchecked, and when the damaged text still parses the backup
    // can still be restored. What refuses is rewriting it, and the text
    // must say so, never "cannot be recovered".
    std::optional<BackupManifest> unchecked;
    std::string uncheckedError;
    try {
        unchecked = BackupManifest::parse(reader.readEntryToStringUnchecked(manifestIndex), &uncheckedError);
    } catch (const ArchiveFormatError &) {
    }
    if (infrastructure::stick_backup::isUnsupportedManifestVersion(error)
        || (!unchecked && infrastructure::stick_backup::isUnsupportedManifestVersion(uncheckedError))) {
        return ManifestOpen::NewerVersion;
    }
    if (unchecked) {
        return ManifestOpen::Damaged;
    }
    return ManifestOpen::Unreadable;
}

namespace
{

// The folder cannot be flushed: no such flush there, or one that may be
// written in and not listed. No write was lost, and nobody can tell more.
bool cannotBeAsked(const std::error_code &why)
{
    return why == std::errc::invalid_argument || why == std::errc::not_supported
        || why == std::errc::operation_not_supported || why == std::errc::function_not_supported
        || why == std::errc::permission_denied || why == std::errc::operation_not_permitted;
}

// On the disk with Seabass's own folder, which nobody ejects.
bool isOnThisComputersDisk(const fs::path &archivePath)
{
    std::error_code ec;
    fs::path home = infrastructure::local::appDataDirectory();
    while (!fs::exists(home, ec) && home.has_relative_path()) {  // not made yet  // root-ok: a folder of this computer
        home = home.parent_path();
    }
    const std::optional<std::uint64_t> own = infrastructure::volumeIdOf(home);
    return own && own == infrastructure::volumeIdOf(archivePath);
}

}  // namespace

std::string newNameNotSureText(bool backupIsThere, bool onThisComputersDisk)
{
    // What was not confirmed cannot be sent again: only a fresh look at the
    // drive, not from this computer's memory, tells what is on it.
    const std::string check = "then check the backup (Verify Backup on its page).";
    if (!backupIsThere) {
        return "The drive with the backup was gone before it confirmed that everything reached it. Plug it in again, " + check;
    }
    return "The backup is in place, but its drive did not confirm that everything reached it. "
           + std::string(onThisComputersDisk ? "Restart the computer, " : "Eject the drive, plug it in again, ") + check;
}

std::string flushNewName(const fs::path &archivePath, const std::vector<fs::path> &renamed)
{
    // Each folder asked for itself: one that cannot be asked must not hide
    // another whose flush failed.
    std::set<fs::path> asked;
    bool failed = false;
    for (const fs::path &file : renamed) {
        if (!asked.insert(file.parent_path()).second) {
            continue;
        }
        std::error_code why;
        failed = (!infrastructure::fsyncDirectoryContaining(seabass::pathToUtf8(file), &why) && !cannotBeAsked(why)) || failed;
    }
    return failed ? newNameNotSureText(infrastructure::lookAt(archivePath).isFile(), isOnThisComputersDisk(archivePath))
                  : std::string();
}

ArchiveReplaced replaceArchive(const fs::path &tempPath, const fs::path &archivePath, std::string &message)
{
    const auto placed = [&] {
        message = flushNewName(archivePath, {archivePath});
        return message.empty() ? ArchiveReplaced::Yes : ArchiveReplaced::NotSure;
    };
#if defined(_WIN32)
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (MoveFileExW(tempPath.c_str(), archivePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return placed();
        }
        DWORD code = GetLastError();
        if (code != ERROR_SHARING_VIOLATION && code != ERROR_ACCESS_DENIED) {
            message = "could not replace the archive (error " + std::to_string(code) + ")";
            return ArchiveReplaced::No;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200 * (attempt + 1)));
    }
    // Not "another program". On Windows the likeliest holder by far is
    // Seabass itself: a browse session with the archive open, or a scan
    // of this backup still finishing. Naming an outside culprit sends
    // somebody hunting through Task Manager for a program that is not
    // there, and the thing they can actually do -- close the backup they
    // are looking at -- goes unsaid. Explorer's preview pane is real too,
    // so it stays in the sentence, second.
    message = "could not replace the archive: something still has it open. That is usually "
            "Seabass itself (a backup you are browsing, or a scan of it that has not "
            "finished), so close it here and try again. Windows Explorer's preview pane "
            "can hold it too.";
    return ArchiveReplaced::No;
#else
    std::error_code ec;
    fs::rename(tempPath, archivePath, ec);
    if (ec) {
        message = "could not replace the archive: " + ec.message();
        return ArchiveReplaced::No;
    }
    return placed();
#endif
}

}  // namespace seabass::application
