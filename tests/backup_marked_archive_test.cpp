// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #489: a stick backup of Seabass 1.1 ends its archive with a comment, the
// mark that its names are as the stick stores them. This version must open,
// verify, restore, roll back and update such an archive, and its update
// takes the mark away (it writes none).
//
// The archive is made here as 1.1 makes it: this version's backup, with the
// comment put into its end record, byte for byte as 1.1 writes it. Given
// `<archive> <stick>` on the command line, it works on an archive 1.1 itself
// wrote, of that stick, instead (copied first; neither is changed).

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/archive_recovery.hpp"
#include "infrastructure/stick_backup/archive_updater.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
using namespace seabass::test_fixture;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "RED: ") << what << "\n";
    failures += ok ? 0 : 1;
}

const std::string Mark = "Seabass: names as stored";

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void writeBytes(const fs::path &file, const std::string &bytes)
{
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

// The comment the end record carries, or nothing.
std::string endComment(const std::string &archive)
{
    const std::size_t end = archive.rfind(std::string("PK\x05\x06", 4));
    if (end == std::string::npos || end + 22 > archive.size()) {
        return "no end record";
    }
    return archive.substr(end + 22);
}

BackupStickOptions backupOf(const fs::path &stick, const fs::path &archive)
{
    BackupStickOptions options;
    options.stickRoot = stick;
    options.archivePath = archive;
    options.stickIdentifier = "uuid";
    options.stickLabel = "STICK";
    return options;
}

// Every file below `root`, stick-relative, with what it holds.
std::map<std::string, std::string> filesBelow(const fs::path &root)
{
    std::map<std::string, std::string> files;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            files[seabass::pathToGenericUtf8(entry.path().lexically_relative(root))] = bytesOf(entry.path());
        }
    }
    return files;
}

}  // namespace

int main(int argc, char **argv)
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_backup_marked_archive";
    fs::remove_all(root);
    const fs::path stick = root / "stick";
    const fs::path archive = root / "Seabass Backups" / "STICK.zip";
    fs::create_directories(archive.parent_path());

    if (argc == 3) {
        fs::copy(argv[2], stick, fs::copy_options::recursive);
        fs::copy_file(argv[1], archive);
        std::cout << "an archive Seabass 1.1 wrote: " << argv[1] << "\n";
    } else {
        writeFile(stick / "Contents" / "a.mp3", pseudoRandom(5'000, 1), 1'700'000'001);
        writeFile(stick / seabass::pathFromUtf8("Contents/Beyonce\xCC\x81/Cafe\xCC\x81.mp3"), pseudoRandom(7'000, 2), 1'700'000'002);
        const BackupStickOutcome made = BackupStick::execute(backupOf(stick, archive));
        if (made.status != BackupOutcomeStatus::Complete) {
            std::cout << "setup: the backup did not complete: " << made.message << "\n";
            return 1;
        }
        // As Seabass 1.1 ends it: the comment's length in the end record's
        // last field, then the comment.
        std::string bytes = bytesOf(archive);
        if (bytes.size() < 22 || bytes.compare(bytes.size() - 22, 4, std::string("PK\x05\x06", 4)) != 0) {
            std::cout << "setup: the archive does not end with its end record\n";
            return 1;
        }
        bytes[bytes.size() - 2] = static_cast<char>(Mark.size() & 0xFF);
        bytes[bytes.size() - 1] = static_cast<char>(Mark.size() >> 8);
        bytes += Mark;
        writeBytes(archive, bytes);
    }
    const std::string marked = bytesOf(archive);
    check(endComment(marked) == Mark, "the archive ends with the mark");

    // Opened and verified.
    std::uint64_t eocd = 0;
    {
        PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
        std::string error;
        const std::optional<Zip64Reader> reader = Zip64Reader::tryOpen(file, &error);
        check(reader.has_value(), "opened: " + error);
        if (!reader) {
            return 1;
        }
        eocd = reader->layout().endOfCentralDirectoryOffset;
        check(reader->findEntry(ManifestEntryName).has_value(), "its manifest is there");
        check(verifyArchiveTail(file, 0, &error), "verified: " + error);
    }

    // Restored onto an empty folder: the stick as it is.
    {
        const fs::path target = root / "restored";
        fs::create_directories(target);
        RestoreOptions restore;
        restore.archivePath = archive;
        restore.targetRoot = target;
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        check(summary.status == RestoreSummary::Status::Restored, "restored: " + summary.message);
        std::map<std::string, std::string> expected = filesBelow(stick);
        std::map<std::string, std::string> got = filesBelow(target);
        std::erase_if(got, [](const auto &file) { return file.first.starts_with("Seabass/"); });
        std::erase_if(expected, [](const auto &file) { return file.first.starts_with("Seabass/"); });
        check(got == expected, "restored: every file as on the stick, by its name");
    }

    // An update that stopped after writing: the journal rolls it back to
    // the archive as it was, mark and all.
    {
        const fs::path copy = root / "rollback.zip";
        const fs::path journalPath = root / "rollback.zip.journal";
        writeBytes(copy, marked + std::string(4'096, 'x'));
        PosixArchiveFile file(copy, PosixArchiveFile::OpenMode::ReadWrite);
        PosixArchiveFile journalFile(journalPath, PosixArchiveFile::OpenMode::ReadWrite);
        journal::write(journalFile, JournalRecord{marked.size(), eocd});
        const RecoveryOutcome outcome = recoverOnOpen(file, journalFile);
        check(outcome.action == RecoveryOutcome::Action::RolledBack, "rolled back: " + outcome.detail);
        check(bytesOf(copy) == marked, "rolled back: the archive is as it was, byte for byte");
    }

    // Updated by this version: the update is whole, and the mark is gone.
    {
        writeFile(stick / "Contents" / "a.mp3", pseudoRandom(5'000, 3), 1'800'000'000);
        writeFile(stick / "Contents" / "new.mp3", pseudoRandom(3'000, 4), 1'800'000'001);
        const BackupStickOutcome updated = BackupStick::execute(backupOf(stick, archive));
        check(updated.status == BackupOutcomeStatus::Complete, "updated: " + updated.message);
        check(updated.carried > 0, "updated: carried what it had");
        check(endComment(bytesOf(archive)).empty(), "updated: the mark is gone");
        PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
        std::string error;
        check(verifyArchiveTail(file, 0, &error), "updated: verified: " + error);

        const fs::path target = root / "restored-again";
        fs::create_directories(target);
        RestoreOptions restore;
        restore.archivePath = archive;
        restore.targetRoot = target;
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        std::map<std::string, std::string> expected = filesBelow(stick);
        std::map<std::string, std::string> got = filesBelow(target);
        std::erase_if(got, [](const auto &file) { return file.first.starts_with("Seabass/"); });
        std::erase_if(expected, [](const auto &file) { return file.first.starts_with("Seabass/"); });
        check(summary.status == RestoreSummary::Status::Restored && got == expected, "updated: restored as the stick is now");
    }

    fs::remove_all(root);
    std::cout << (failures == 0 ? "all OK\n" : std::to_string(failures) + " RED\n");
    return failures == 0 ? 0 : 1;
}
