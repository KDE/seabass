// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A stick, or a folder on it, that cannot be read is not a stick whose
// files were deleted: the backup keeps them (#249).

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <set>
#include <string>

#include <sqlite3.h>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::infrastructure::stick_backup;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

// Every case runs, so a failure says which ones.
void expect(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void runSql(const fs::path &path, const char *sql)
{
    fs::create_directories(path.parent_path());
    sqlite3 *db = nullptr;
    int rc = sqlite3_open(seabass::pathToUtf8(path).c_str(), &db);
    assert(rc == SQLITE_OK);
    rc = sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
    assert(rc == SQLITE_OK);
    sqlite3_close(db);
}

BackupManifest manifestOf(const fs::path &archivePath)
{
    PosixArchiveFile file(archivePath, PosixArchiveFile::OpenMode::ReadOnly);
    const auto reader = Zip64Reader::tryOpen(file);
    assert(reader);
    const auto manifest = BackupManifest::parse(reader->readEntryToString(*reader->findEntry(ManifestEntryName)));
    assert(manifest);
    return *manifest;
}

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "backup-unreadable-stick";
    fs::path stick = root / "stick";
    fs::path archive = root / "backups" / "STICK.zip";
    fs::path db = stick / "Engine Library" / "Database2" / "m.db";
    BackupStickOptions options;

    Fixture()
    {
        fs::remove_all(root);
        writeFile(stick / "Contents" / "Album" / "a.mp3", std::string(9'000, 'a'));
        writeFile(stick / "Contents" / "Album" / "b.mp3", std::string(8'000, 'b'));
        writeFile(stick / "Contents" / "Albums.txt", "beside it");
        writeFile(stick / "Contents" / "Other" / "c.mp3", std::string(7'000, 'c'));
        runSql(db, "CREATE TABLE T(x); INSERT INTO T VALUES(1);");
        options.stickRoot = stick;
        options.archivePath = archive;
        options.stickIdentifier = "uuid-STICK";
        options.stickLabel = "STICK";
    }
    ~Fixture()
    {
        walkErrorForTesting = nullptr;
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void backUp()
    {
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
    }
    std::set<std::string> paths() const
    {
        std::set<std::string> result;
        for (const ManifestRow &row : manifestOf(archive).rows) {
            result.insert(row.path);
        }
        return result;
    }
    const std::string sha(const std::string &path) const
    {
        for (const ManifestRow &row : manifestOf(archive).rows) {
            if (row.path == path) {
                return std::string(reinterpret_cast<const char *>(row.sha256.data()), row.sha256.size());
            }
        }
        return {};
    }
};

void failAt(WalkStep step, const std::string &path)
{
    walkErrorForTesting = [step, path](WalkStep s, const std::string &p) {
        return s == step && p == path ? std::make_error_code(std::errc::io_error) : std::error_code();
    };
}

const std::string NotRead = "The stick could not be read, so the backup was not changed.";

void theStickIsGone()
{
    Fixture f;
    f.backUp();
    const std::string before = readFile(f.archive);
    fs::rename(f.stick, f.root / "pulled");
    const BackupStickOutcome outcome = BackupStick::execute(f.options);
    expect(outcome.status == BackupOutcomeStatus::Failed && outcome.message == NotRead, "the stick is gone: refused, and said");
    expect(readFile(f.archive) == before, "the stick is gone: the backup is as it was");
    expect(BackupStick::preview(f.options).error == "The stick could not be read.", "the stick is gone: the preview says so");

    f.options.archivePath = f.root / "new" / "STICK.zip";
    BackupStick::execute(f.options);
    expect(!fs::exists(f.root / "new"), "the stick is gone: no new backup is started");
}

void theStickGoesDuringTheWalk()
{
    for (const bool first : {false, true}) {
        Fixture f;
        if (!first) {
            f.backUp();
        }
        const std::string before = readFile(f.archive);
        walkErrorForTesting = [&f](WalkStep step, const std::string &path) {
            // Nothing reports an error: what is left is just not there.
            if (step == WalkStep::Open && !path.empty() && fs::exists(f.stick)) {
                fs::remove_all(f.stick);
            }
            return std::error_code();
        };
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        const std::string what = first ? "pulled during the walk, first backup: " : "pulled during the walk: ";
        expect(outcome.status == BackupOutcomeStatus::Failed && outcome.message == NotRead, what + "refused, and said");
        expect(first ? fs::is_empty(f.archive.parent_path()) : readFile(f.archive) == before,
               what + (first ? "nothing is left behind" : "the backup is as it was"));
    }
    Fixture f;
    f.backUp();
    const std::string before = readFile(f.archive);
    int listed = 0;
    walkErrorForTesting = [&listed](WalkStep step, const std::string &path) {
        return step == WalkStep::List && path.empty() && ++listed == 2 ? std::make_error_code(std::errc::io_error)
                                                                     : std::error_code();
    };
    const BackupStickOutcome outcome = BackupStick::execute(f.options);
    expect(outcome.message == NotRead && readFile(f.archive) == before, "the root lists only in part: refused");

    for (const bool clone : {false, true}) {
        Fixture g;
        listed = 0;
        // Contents is listed, "Engine Library" or what follows it is not.
        walkErrorForTesting = [&listed](WalkStep step, const std::string &path) {
            return step == WalkStep::List && path.empty() && ++listed == 2 ? std::make_error_code(std::errc::io_error)
                                                                         : std::error_code();
        };
        assert(BackupStick::preview(g.options).error.empty());
        listed = 0;
        bool said = false;
        if (clone) {
            CloneStickOptions options;
            options.backup = g.options;
            options.targetRoot = g.root / "target";
            fs::create_directories(options.targetRoot);
            const CloneStickOutcome cloned = CloneStick::execute(options);
            said = cloned.status == CloneStickOutcome::Status::ClonedWithProblems && !cloned.restore.warnings.empty();
        } else {
            said = BackupStick::execute(g.options).partOfStickNotRead;
        }
        expect(said && manifestOf(g.archive).status == BackupStatus::PartialSkipped,
               std::string("the root lists only in part, ") + (clone ? "clone" : "first backup") + ": made, and not complete");
    }
}

void theRootMayNotBeRead()
{
    for (const bool first : {false, true}) {
        Fixture f;
        if (!first) {
            f.backUp();
        }
        const std::string before = readFile(f.archive);
        walkErrorForTesting = [](WalkStep step, const std::string &path) {
            return step == WalkStep::Open && path.empty() ? std::make_error_code(std::errc::permission_denied)
                                                          : std::error_code();
        };
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        expect(outcome.message == NotRead && readFile(f.archive) == before && fs::exists(f.archive) == !first,
               std::string("the root may not be read") + (first ? ", first backup" : "") + ": refused");
    }
}

// What a healthy stick has that cannot be read: the system's own folders,
// a dangling link, a name that is not UTF-8. Not one of them makes its
// backup incomplete.
void aHealthyStick()
{
    const std::set<std::string> systemFolders = {"System Volume Information", ".Trashes", ".Spotlight-V100", "lost+found",
                                                 "FOUND.000", ".Trash-0", ".TemporaryItems"};
    Fixture f;
    for (const std::string &folder : systemFolders) {
        fs::create_directories(f.stick / folder);
    }
#if !defined(_WIN32)
    fs::create_symlink(f.root / "nowhere", f.stick / "dangling");
#endif
#if defined(__linux__)
    std::ofstream(f.stick / "Contents" / "caf\xe9.mp3", std::ios::binary) << "latin-1";
#endif
    walkErrorForTesting = [&systemFolders](WalkStep step, const std::string &path) {
        return step == WalkStep::Open && systemFolders.count(path) != 0 ? std::make_error_code(std::errc::permission_denied)
                                                                      : std::error_code();
    };
    for (int run = 1; run <= 4; ++run) {
        if (run == 3) {
            writeFile(f.stick / "Contents" / "new.mp3", "new");
        }
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        const bool copies = run == 1 || run == 3;
        expect(outcome.status == (copies ? BackupOutcomeStatus::Complete : BackupOutcomeStatus::NothingToDo)
                   && !outcome.partOfStickNotRead && manifestOf(f.archive).status == BackupStatus::Complete,
               "a healthy stick, run " + std::to_string(run) + (copies ? ": complete" : ": nothing changed"));
    }
}

// Pulled while the files are read: before the new track, between it and the
// changed export.pdb, or before the changed database.
void theStickGoesDuringTheReading()
{
    const std::string pdb = "PIONEER/rekordbox/export.pdb";
    for (const bool folderStays : {false, true}) {
        for (const int pulledAt : {1, 2, 3}) {
            for (const bool first : {false, true}) {
                for (const bool clone : {false, true}) {
                    const std::string what = "pulled at file " + std::to_string(pulledAt)
                        + (folderStays ? ", its folder stays" : "") + (first ? ", first backup" : "") + (clone ? ", clone: " : ": ");
                    Fixture f;
                    writeFile(f.stick / pdb, std::string(4'096, 'p'));
                    if (!first) {
                        f.backUp();
                        writeFile(f.stick / "Contents" / "Album" / "new.mp3", std::string(6'000, 'n'));
                        writeFile(f.stick / pdb, std::string(8'192, 'q'));
                        runSql(f.db, "INSERT INTO T VALUES(zeroblob(50000));");
                    }
                    const std::string before = readFile(f.archive);
                    // Asked before each file, with none of them open.
                    int asked = 0;
                    bool there = true;
                    f.options.probeInterval = {};
                    f.options.conflictingProcessProbe = [&] {
                        if (++asked == pulledAt) {
                            there = false;
                            if (folderStays) {
                                fs::remove_all(f.stick / "PIONEER");
                            } else {
                                fs::rename(f.stick, f.root / "pulled");
                            }
                        }
                        return false;
                    };
                    if (folderStays) {
                        f.options.stickStillThere = [&there] { return there; };
                    }
                    CloneStickOptions options;
                    options.targetRoot = f.root / "target";
                    fs::create_directories(options.targetRoot);
                    BackupOutcomeStatus status;
                    if (clone) {
                        options.backup = f.options;
                        const CloneStickOutcome outcome = CloneStick::execute(options);
                        status = outcome.backupStatus;
                        expect(!outcome.restoreStarted && fs::is_empty(options.targetRoot), what + "the target is not touched");
                    } else {
                        const BackupStickOutcome outcome = BackupStick::execute(f.options);
                        status = outcome.status;
                        expect(first || outcome.message == NotRead, what + "said");
                    }
                    assert(asked >= pulledAt);
                    if (first) {
                        expect(status == BackupOutcomeStatus::KeptPartial
                                   && manifestOf(f.archive).status == BackupStatus::PartialSkipped,
                               what + "kept, and not complete");
                        continue;
                    }
                    RestoreOptions restore;
                    restore.archivePath = f.archive;
                    restore.targetRoot = f.root / "restored";
                    fs::create_directories(restore.targetRoot);
                    const RestoreSummary restored = RestoreStickBackup::execute(restore);
                    expect(status == BackupOutcomeStatus::Failed && readFile(f.archive) == before, what + "the backup is as it was");
                    expect(restored.status == RestoreSummary::Status::Restored
                               && readFile(restore.targetRoot / pdb) == std::string(4'096, 'p')
                               && fs::exists(restore.targetRoot / "Engine Library" / "Database2" / "m.db"),
                           what + "it restores as before");
                }
            }
        }
    }
}

// The identifier cannot be read for a moment, on a stick that is there.
void theIdentifierIsAskedAgain()
{
    // Asked 1 + 3 times after the walk, and as often after the reading.
    for (const bool afterReading : {false, true}) {
        const std::string what = std::string("the identifier fails after the ") + (afterReading ? "reading" : "walk");
        for (const int failures : {1, 3, 4}) {
            Fixture f;
            f.backUp();
            writeFile(f.stick / "Contents" / "new.mp3", "new");
            const std::string before = readFile(f.archive);
            int asked = 0;
            int waits = 0;
            stickWaitForTesting = [&waits] { ++waits; };
            f.options.stickStillThere = [&] {
                ++asked;
                const int since = afterReading ? asked - 1 : asked;
                return since < 1 || since > failures;
            };
            const BackupStickOutcome outcome = BackupStick::execute(f.options);
            const bool enough = failures <= 3;
            expect(enough ? outcome.status == BackupOutcomeStatus::Complete && waits == failures * 20
                          : outcome.message == NotRead && readFile(f.archive) == before && waits == 60,
                   what + ", " + std::to_string(failures) + " times: " + (enough ? "complete" : "refused"));
        }
        Fixture f;
        f.backUp();
        writeFile(f.stick / "Contents" / "new.mp3", "new");
        const std::string before = readFile(f.archive);
        int asked = 0;
        int waits = 0;
        stickWaitForTesting = [&] {
            ++waits;
            f.options.cancel.cancel();
        };
        f.options.stickStillThere = [&] { return afterReading && ++asked == 1; };
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        expect(outcome.status == BackupOutcomeStatus::Cancelled && !outcome.pending && waits == 1 && readFile(f.archive) == before,
               what + ", cancelled meanwhile: stops at once, the backup is as it was");
    }
    stickWaitForTesting = [] {};
}

void aFolderCannotBeRead()
{
    struct Case
    {
        const char *what;
        WalkStep step;
        const char *path;
    };
    for (const Case &c : {Case{"a folder will not open", WalkStep::Open, "Contents/Album"},
                          Case{"a folder will not list", WalkStep::List, "Contents/Album/"},
                          Case{"a folder cannot be looked at", WalkStep::Look, "Contents/Album"}}) {
        Fixture f;
        f.backUp();
        const std::set<std::string> before = f.paths();
        fs::remove(f.stick / "Contents" / "Other" / "c.mp3");
        fs::remove(f.stick / "Contents" / "Albums.txt");
        writeFile(f.stick / "Contents" / "Other" / "new.mp3", "new");
        failAt(c.step, c.path);
        const BackupPreview preview = BackupStick::preview(f.options);
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        std::set<std::string> expected = before;
        expected.erase("Contents/Other/c.mp3");
        expected.erase("Contents/Albums.txt");
        expected.insert("Contents/Other/new.mp3");
        const std::string what = std::string(c.what) + ": ";
        expect(f.paths() == expected, what + "its files stay, the rest is updated");
        expect(preview.removed == 2 && outcome.removed == 2, what + "only what is gone counts as deleted");
        expect(manifestOf(f.archive).status == BackupStatus::PartialSkipped, what + "not recorded as complete");
        expect(BackupStick::verify(f.archive, CancellationToken::none()).ok, what + "the backup verifies");

        // Readable again: complete, and what was deleted there goes.
        walkErrorForTesting = nullptr;
        fs::remove(f.stick / "Contents" / "Album" / "b.mp3");
        BackupStick::execute(f.options);
        expected.erase("Contents/Album/b.mp3");
        expect(f.paths() == expected && manifestOf(f.archive).status == BackupStatus::Complete,
               what + "complete once it can be read");
    }
}

// A database and its log are one thing: never a new one beside an old one.
void oneFileOfADatabaseCannotBeRead()
{
    const std::string mainDb = "Engine Library/Database2/m.db";
    Fixture f;
    // A journal SQLite will not act on, as a file in the backup.
    writeFile(f.stick / "Engine Library" / "Database2" / "m.db-journal", std::string(512, '\0'));
    f.backUp();
    const std::string dbSha = f.sha(mainDb);
    const std::string journalSha = f.sha(mainDb + "-journal");
    assert(!dbSha.empty() && !journalSha.empty());
    fs::remove(f.stick / "Engine Library" / "Database2" / "m.db-journal");
    runSql(f.db, "INSERT INTO T VALUES(zeroblob(50000));");
    writeFile(f.stick / "Engine Library" / "Database2" / "m.db-journal", std::string(1024, '\0'));
    for (const std::string &unreadable : {mainDb, mainDb + "-journal"}) {
        failAt(WalkStep::Look, unreadable);
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        expect(outcome.keptUnseen == 2 && f.sha(mainDb) == dbSha && f.sha(mainDb + "-journal") == journalSha,
               unreadable + " cannot be read: the backup keeps the database it had, whole");
    }
    walkErrorForTesting = nullptr;
    BackupStick::execute(f.options);
    expect(f.sha(mainDb) != dbSha && manifestOf(f.archive).status == BackupStatus::Complete,
           "both can be read again: the new database is in the backup");
}

void aCloneSaysSo()
{
    Fixture f;
    f.backUp();
    CloneStickOptions options;
    options.backup = f.options;
    options.targetRoot = f.root / "target";
    fs::create_directories(options.targetRoot);
    failAt(WalkStep::Open, "Contents/Album");
    const CloneStickOutcome outcome = CloneStick::execute(options);
    expect(fs::exists(options.targetRoot / "Contents" / "Album" / "a.mp3"), "a clone takes the folder from the backup");
    expect(outcome.status == CloneStickOutcome::Status::ClonedWithProblems && !outcome.restore.warnings.empty(),
           "a clone says so");

    walkErrorForTesting = nullptr;
    fs::remove_all(options.targetRoot);
    fs::create_directories(options.targetRoot);
    fs::rename(f.stick, f.root / "pulled");
    const CloneStickOutcome refused = CloneStick::execute(options);
    expect(!refused.restoreStarted && fs::is_empty(options.targetRoot) && refused.message.find(NotRead) != std::string::npos,
           "a clone of a stick that is gone: refused, the target is not touched");
}

// With nothing earlier to carry it from, what could not be read is missing
// from the backup, and the backup says so.
void whatWasNotReadIsNotComplete()
{
    for (const auto &[step, path] : {std::pair{WalkStep::Open, "Contents/Album"}, std::pair{WalkStep::List, "Contents/Album/"},
                                     std::pair{WalkStep::Look, "Contents/Album"}}) {
        Fixture f;
        failAt(step, path);
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        expect(outcome.partOfStickNotRead && manifestOf(f.archive).status == BackupStatus::PartialSkipped,
               std::string("first backup, not read: ") + path + ": not complete");
    }
    Fixture f;
    f.backUp();
    writeFile(f.stick / "Contents" / "New" / "n.mp3", "new");
    failAt(WalkStep::Open, "Contents/New");
    const BackupStickOutcome outcome = BackupStick::execute(f.options);
    expect(outcome.status != BackupOutcomeStatus::NothingToDo && outcome.partOfStickNotRead
               && manifestOf(f.archive).status == BackupStatus::PartialSkipped,
           "a new folder that cannot be read: not nothing to do, not complete");
}

// The system's own folders that a healthy stick lets nobody read are not
// missing from a backup.
void aHealthySticksOwnFoldersDoNotCount()
{
    for (const std::string path : {"lost+found", ".Trash-1000", "found.000", ".DocumentRevisions-V100"}) {
        Fixture f;
        writeFile(f.stick / path / "x", "x");
        failAt(WalkStep::Open, path);
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        expect(!outcome.partOfStickNotRead && manifestOf(f.archive).status == BackupStatus::Complete,
               path + " cannot be read: the backup is complete");
    }
}

// Only the first time: the target's walk asks the same hook afterwards.
void failOnce(WalkStep step, const std::string &path)
{
    walkErrorForTesting = [step, path, done = false](WalkStep s, const std::string &p) mutable {
        if (done || s != step || p != path) {
            return std::error_code();
        }
        done = true;
        return std::make_error_code(std::errc::io_error);
    };
}

// An exact clone removes what the source does not have. What the source
// could not show, it may well have.
void anExactCloneRemovesNothingItCouldNotCompare()
{
    enum class What { Folder, Root, File };
    for (const What what : {What::Folder, What::Root, What::File}) {
        Fixture f;
        CloneStickOptions options;
        options.backup = f.options;
        options.targetRoot = f.root / "target";
        options.exact = true;
        writeFile(options.targetRoot / "Contents" / "Album" / "a.mp3", "the target's own copy");
        writeFile(options.targetRoot / "Contents" / "extra.mp3", "only here");
        int listed = 0;
        if (what == What::Folder) {
            failOnce(WalkStep::Open, "Contents/Album");
        } else if (what == What::Root) {
            walkErrorForTesting = [&listed](WalkStep step, const std::string &path) {
                return step == WalkStep::List && path.empty() && ++listed == 2 ? std::make_error_code(std::errc::io_error)
                                                                             : std::error_code();
            };
        } else {
            options.backup.readLimitForTesting = [](const std::string &path) {
                return path == "Contents/Album/a.mp3" ? std::optional<std::uint64_t>(100) : std::nullopt;
            };
        }
        const CloneStickOutcome outcome = CloneStick::execute(options);
        walkErrorForTesting = nullptr;
        const std::string name = what == What::Folder ? "a folder" : what == What::Root ? "part of the root" : "a file";
        expect(fs::exists(options.targetRoot / "Contents" / "extra.mp3"),
               name + " was not read: the exact clone removes nothing");
        // Listed in part, the root may have shown the folder or not.
        expect(fs::exists(options.targetRoot / "Contents" / "Album" / "a.mp3"),
               name + " was not read: the target keeps its copy");
        expect(outcome.status == CloneStickOutcome::Status::ClonedWithProblems && !outcome.restore.warnings.empty(),
               name + " was not read: the clone says so");
    }
}

// A backup that could not read a folder holds none of its files, and an
// exact restore then cannot tell them from extras: it removes nothing,
// and says so before the start and in the report.
void anExactRestoreFromAPartialBackup()
{
    Fixture f;
    failAt(WalkStep::Open, "Contents/Album");
    BackupStick::execute(f.options);
    walkErrorForTesting = nullptr;  // the restore walks the target with it too
    assert(manifestOf(f.archive).status == BackupStatus::PartialSkipped);
    assert(f.paths().count("Contents/Album/a.mp3") == 0);

    const fs::path target = f.root / "target";
    const fs::path album = target / "Contents" / "Album" / "a.mp3";
    {
        const std::string what = "an exact restore from a partial backup: ";
        fs::remove_all(target);
        fs::copy(f.stick, target, fs::copy_options::recursive);
        writeFile(target / "Contents" / "Other" / "extra.mp3", "extra");
        RestoreOptions restore;
        restore.archivePath = f.archive;
        restore.targetRoot = target;
        restore.exact = true;
        const RestorePreview preview = RestoreStickBackup::preview(restore);
        expect(preview.extrasStay == "the backup could not read the whole stick",
               what + "the page says so before the start");
        const RestoreSummary restored = RestoreStickBackup::execute(restore);
        // Not exact as asked: restored, with the reason as a problem.
        expect(restored.status == RestoreSummary::Status::RestoredWithProblems, what + "restored, and not exact");
        expect(fs::exists(album) && fs::exists(target / "Contents" / "Album" / "b.mp3")
                   && fs::exists(target / "Contents" / "Other" / "extra.mp3"),
               what + "nothing is removed");
        bool said = false;
        for (const std::string &warning : restored.warnings) {
            said = said
                || warning.find("Nothing was removed from the drive, because the backup could not read the whole stick")
                       != std::string::npos;
        }
        expect(said && restored.extrasRemoved == 0, what + "the report says why");
    }

    // Read in full, the same backup is the whole stick: an extra goes.
    BackupStick::execute(f.options);
    assert(manifestOf(f.archive).status == BackupStatus::Complete);
    fs::remove_all(target);
    fs::copy(f.stick, target, fs::copy_options::recursive);
    writeFile(target / "Contents" / "Other" / "extra.mp3", "extra");
    RestoreOptions restore;
    restore.archivePath = f.archive;
    restore.targetRoot = target;
    restore.exact = true;
    expect(RestoreStickBackup::preview(restore).extrasStay.empty(), "a complete backup: exact removes extras");
    RestoreStickBackup::execute(restore);
    expect(!fs::exists(target / "Contents" / "Other" / "extra.mp3") && fs::exists(album),
           "a complete backup: the extra is removed, the rest stays");
}

// The same status stands for DJ software that started, a database that kept
// changing and one that could not be read: the reason names none of them.
void theReasonDoesNotBlameDjSoftware()
{
    Fixture f;
    f.options.readLimitForTesting = [](const std::string &path) {
        return path == "Engine Library/Database2/m.db" ? std::optional<std::uint64_t>(0) : std::nullopt;
    };
    BackupStick::execute(f.options);
    expect(manifestOf(f.archive).status == BackupStatus::PartialConflict, "a database that cannot be read: the status");
    RestoreOptions restore;
    restore.archivePath = f.archive;
    restore.targetRoot = f.root / "target";
    restore.exact = true;
    fs::create_directories(restore.targetRoot);
    const std::string reason = RestoreStickBackup::preview(restore).extrasStay;
    expect(reason == "the backup could not read every library", "a database that cannot be read, exact: " + reason);
}

// A restore that stopped left a database's log aside, or its own log half
// written (#481). A first backup is not called complete and says the way
// out; an update changes nothing, as it would replace the very copy the
// restore needs. A record beside an aside, or an -shm aside, says nothing of
// the kind. A clone passes it on.
void aStoppedRestoreIsNotComplete()
{
    const std::string db = "PIONEER/rekordbox/exportLibrary.db";
    const std::string sentence = "A restore of this stick did not finish. Restore again, then back up.";
    for (const std::string leftover : {"-wal.seabass-restore-aside", "-journal.seabass-restore-aside.2",
                                       "-wal.seabass-restore-tmp", "-journal.seabass-restore-tmp",
                                       "-wal.seabass-restore-aside.main", "-shm.seabass-restore-aside", ".seabass-restore-tmp"}) {
        for (const bool update : {false, true}) {
            Fixture f;
            writeFile(f.stick / db, std::string(4'000, 'o'));
            if (update) {
                BackupStick::execute(f.options);
                writeFile(f.stick / db, std::string(4'200, 'O'));
            }
            writeFile(f.stick / (db + leftover), std::string(400, 'l'));
            const std::string before = update ? readFile(f.archive) : std::string();
            const BackupStickOutcome outcome = BackupStick::execute(f.options);
            const bool counts = leftover.starts_with("-wal.") ? !leftover.ends_with(".main")
                                                              : leftover.starts_with("-journal.");
            const std::string what = std::string(update ? "an update" : "a first backup") + ", " + db + leftover + ": ";
            const std::string after = " If it still says so after that, move " + db + leftover + " off the stick.";
            if (!counts) {
                expect(outcome.unfinishedRestore.empty() && outcome.status != BackupOutcomeStatus::Failed
                           && manifestOf(f.archive).status == BackupStatus::Complete,
                       what + "nothing said, and complete");
                continue;
            }
            if (update) {
                expect(outcome.status == BackupOutcomeStatus::Failed
                           && outcome.message == sentence + " The backup was not changed." + after
                           && readFile(f.archive) == before,
                       what + "the backup is not changed, and the way out is said: " + outcome.message);
            } else {
                expect(outcome.unfinishedRestore == sentence + after
                           && std::find(outcome.warnings.begin(), outcome.warnings.end(), outcome.unfinishedRestore)
                                  != outcome.warnings.end()
                           && outcome.status == BackupOutcomeStatus::Complete
                           && manifestOf(f.archive).status != BackupStatus::Complete,
                       what + "not called complete, and the way out is said: " + outcome.unfinishedRestore);
            }
            fs::remove(f.stick / (db + leftover));
            expect(BackupStick::execute(f.options).status != BackupOutcomeStatus::Failed
                       && manifestOf(f.archive).status == BackupStatus::Complete,
                   what + "once it is gone, the next backup is complete");
        }
    }
    // Off a stick that can only be read, no restore can finish it there.
    for (const bool update : {false, true}) {
        Fixture f;
        writeFile(f.stick / db, std::string(4'000, 'o'));
        if (update) {
            BackupStick::execute(f.options);
            writeFile(f.stick / db, std::string(4'200, 'O'));
        }
        writeFile(f.stick / (db + "-wal.seabass-restore-aside"), std::string(400, 'l'));
        f.options.sourceReadOnly = true;
        const std::string before = update ? readFile(f.archive) : std::string();
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        const std::string what = std::string(update ? "an update" : "a first backup") + " off a read-only stick a restore stopped on: ";
        if (update) {
            expect(outcome.status == BackupOutcomeStatus::Failed
                       && outcome.message
                           == "A restore of this stick did not finish, and the stick can only be read, so it cannot finish "
                              "here. The backup was not changed. To save what is on the stick now, back it up under another name."
                       && readFile(f.archive) == before,
                   what + "the backup is not changed, and it says what can be done: " + outcome.message);
        } else {
            expect(outcome.unfinishedRestore
                           == "A restore of this stick did not finish. What is on it is backed up, but the latest changes "
                              "of its library may be missing."
                       && outcome.status == BackupOutcomeStatus::Complete
                       && manifestOf(f.archive).status != BackupStatus::Complete,
                   what + "backed up, not called complete, and it says what may be missing: " + outcome.unfinishedRestore);
        }
    }
    for (const bool update : {false, true}) {
        Fixture f;
        writeFile(f.stick / db, std::string(4'000, 'o'));
        if (update) {
            BackupStick::execute(f.options);
        }
        writeFile(f.stick / (db + "-wal.seabass-restore-aside"), std::string(400, 'l'));
        CloneStickOptions clone;
        clone.backup = f.options;
        clone.targetRoot = f.root / "target";
        fs::create_directories(clone.targetRoot / "PIONEER");
        clone.targetLabel = f.options.stickLabel;
        const CloneStickOutcome cloned = CloneStick::execute(clone);
        const std::string what = std::string("a clone of a stick a restore stopped on") + (update ? ", backed up before" : "") + ": ";
        const bool says = update ? cloned.message.find(sentence + " The backup was not changed.") != std::string::npos
                                 : std::any_of(cloned.restore.warnings.begin(), cloned.restore.warnings.end(),
                                               [&](const std::string &w) { return w.find(sentence) != std::string::npos; });
        expect(says && cloned.status != CloneStickOutcome::Status::Cloned,
               what + "it says so, and is not called clean: " + cloned.message);
    }
}

}  // namespace

int main()
{
    stickWaitForTesting = [] {};
    theStickIsGone();
    theStickGoesDuringTheWalk();
    theRootMayNotBeRead();
    aHealthyStick();
    theStickGoesDuringTheReading();
    theIdentifierIsAskedAgain();
    aFolderCannotBeRead();
    oneFileOfADatabaseCannotBeRead();
    aCloneSaysSo();
    whatWasNotReadIsNotComplete();
    aHealthySticksOwnFoldersDoNotCount();
    anExactCloneRemovesNothingItCouldNotCompare();
    anExactRestoreFromAPartialBackup();
    theReasonDoesNotBlameDjSoftware();
    aStoppedRestoreIsNotComplete();
    assert(failures == 0);
    std::cout << "backup_unreadable_stick_test: ok\n";
    return failures == 0 ? 0 : 1;
}
