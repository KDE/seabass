// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// An update of a stick backup that does not finish, stopped at every point
// where it reports progress, so before, in and after every file (#252). The
// library the backup had is whole in it every time, and only new music and
// its analysis join it.

#include <sqlite3.h>

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/compact_stick_backup.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/not_read_note.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_aside_record.hpp"
#include "infrastructure/stick_backup/stick_tree_walker.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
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

using Files = std::map<std::string, std::string>;

Files filesIn(const fs::path &root)
{
    Files files;
    for (const fs::directory_entry &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            files[seabass::pathToGenericUtf8(fs::relative(entry.path(), root))] = readFile(entry.path());
        }
    }
    return files;
}

const char *const Anlz = "PIONEER/USBANLZ/P001/0001/";
const char *const NewAnlz = "PIONEER/USBANLZ/P002/0002/";

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "backup-unfinished-update";
    fs::path stick = root / "stick";
    fs::path archive = root / "backups" / "STICK.zip";
    BackupStickOptions options;

    Fixture()
    {
        fs::remove_all(root);
        writeFile(stick / "Contents" / "a.mp3", std::string(9'000, 'a'));
        writeFile(stick / "Contents" / "gone.mp3", std::string(8'000, 'g'));
        writeFile(stick / "Contents" / "Name.mp3", std::string(7'000, 'n'));
        // Composed, as no Mac before #489 put a name into a backup: the
        // decomposed one below is the stick's own spelling (#489).
        writeFile(stick / "Contents" / seabass::pathFromUtf8("Bj\xC3\xB6rk.mp3"), "a composed name");
        writeFile(stick / "Contents" / "was a folder" / "x.mp3", "x");
        writeFile(stick / "Contents" / "was a file", "y");
        writeFile(stick / "Contents" / seabass::pathFromUtf8("\xC3\xA9.mp3"), "one letter");
        writeFile(stick / Anlz / "ANLZ0000.DAT", std::string(600, 'd'));
        writeFile(stick / Anlz / "ANLZ0000.EXT", std::string(700, 'e'));
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", std::string(4'096, 'p'));
        runSql(stick / "Engine Library" / "Database2" / "m.db", "CREATE TABLE T(x); INSERT INTO T VALUES(1);");
        options.stickRoot = stick;
        options.archivePath = archive;
        options.stickIdentifier = "uuid-STICK";
        options.stickLabel = "STICK";
        options.chunkSize = 2'000;
    }
    ~Fixture()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void backUp() { assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete); }
    // A day of rekordbox and Engine DJ: new, retagged and deleted music,
    // and both libraries changed.
    void change()
    {
        writeFile(stick / "Contents" / "a.mp3", std::string(9'500, 'A'));
        fs::remove(stick / "Contents" / "gone.mp3");
        fs::rename(stick / "Contents" / "Name.mp3", stick / "Contents" / "between");
        fs::rename(stick / "Contents" / "between", stick / "Contents" / "name.mp3");
        fs::remove_all(stick / "Contents" / "was a folder");
        writeFile(stick / "Contents" / "was a folder", "a file now");
        fs::remove(stick / "Contents" / "was a file");
        writeFile(stick / "Contents" / "was a file" / "z.mp3", "z");
        // The same name, stored decomposed.
        fs::remove(stick / "Contents" / seabass::pathFromUtf8("\xC3\xA9.mp3"));
        writeFile(stick / "Contents" / seabass::pathFromUtf8("e\xCC\x81.mp3"), "e and an accent");
        writeFile(stick / "Contents" / "new1.mp3", std::string(5'000, '1'));
        writeFile(stick / "music" / "new2.mp3", std::string(5'000, '2'));
        writeFile(stick / Anlz / "ANLZ0000.DAT", std::string(610, 'D'));
        writeFile(stick / Anlz / "ANLZ0000.EXT", std::string(710, 'E'));
        writeFile(stick / Anlz / "ANLZ0000.2EX", std::string(810, '2'));
        writeFile(stick / NewAnlz / "ANLZ0000.DAT", std::string(620, 'n'));
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", std::string(8'192, 'P'));
        writeFile(stick / "PIONEER" / "rekordbox" / "exportExt.pdb", std::string(4'096, 'X'));
        runSql(stick / "Engine Library" / "Database2" / "m.db",
               "CREATE TABLE U(x); INSERT INTO U VALUES(zeroblob(9000));");
    }
    Files restored() const
    {
        const fs::path target = root / "restored";
        fs::remove_all(target);
        fs::create_directories(target);
        RestoreOptions restore;
        restore.archivePath = archive;
        restore.targetRoot = target;
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        return summary.status == RestoreSummary::Status::Restored ? filesIn(target) : Files{};
    }
};

bool isNew(const std::string &path)
{
    return path == "Contents/new1.mp3" || path == "music/new2.mp3" || path == std::string(NewAnlz) + "ANLZ0000.DAT";
}

// The old library, every byte of it, and nothing beside it but new music and
// its analysis. How many of those, or -1.
int oldLibraryAndNewFiles(const Files &restored, const Files &old, const Files &now)
{
    int added = 0;
    for (const auto &[path, content] : old) {
        const auto it = restored.find(path);
        if (it == restored.end() || it->second != content) {
            return -1;
        }
    }
    for (const auto &[path, content] : restored) {
        if (old.count(path) != 0) {
            continue;
        }
        if (!isNew(path) || now.at(path) != content) {
            return -1;
        }
        ++added;
    }
    return added;
}

void cancelAndKeep()
{
    bool finished = false;
    int most = 0;
    for (int at = 1; !finished; ++at) {
        Fixture f;
        f.backUp();
        const Files old = filesIn(f.stick);
        const std::string before = readFile(f.archive);
        const std::int64_t backedUpAt = manifestOf(f.archive).createdAtUnix;
        f.change();
        const Files now = filesIn(f.stick);
        int reports = 0;
        CancellationToken cancel;
        f.options.cancel = cancel;
        f.options.onProgress = [&](const BackupProgress &progress) {
            if (progress.phase != BackupProgress::Phase::Scanning && ++reports == at) {
                cancel.cancel();
            }
        };
        BackupStickOutcome outcome = BackupStick::execute(f.options);
        if (!outcome.pending) {
            assert(outcome.status == BackupOutcomeStatus::Complete);
            finished = true;
            expect(f.restored() == now, "not cancelled any more: the backup is the stick");
            break;
        }
        const BackupStickOutcome kept = outcome.pending->keep();
        outcome.pending.reset();
        const std::string what = "cancelled at report " + std::to_string(at) + " and kept: ";
        const int added = oldLibraryAndNewFiles(f.restored(), old, now);
        most = std::max(most, added);
        expect(added >= 0, what + "the old library is whole in it");
        if (added == 0) {
            expect(kept.status == BackupOutcomeStatus::Discarded && readFile(f.archive) == before,
                   what + "with nothing new, the backup is as it was");
        } else {
            expect(kept.status == BackupOutcomeStatus::KeptPartial && manifestOf(f.archive).status != BackupStatus::Complete,
                   what + "not recorded as complete");
        }
        expect(BackupStick::verify(f.archive, CancellationToken::none()).ok, what + "it verifies");
        const auto libraryFrom = [&f] { return RestoreStickBackup::describe(f.archive).wholeLibraryFrom; };
        const std::optional<std::int64_t> expected = added > 0 ? std::optional(backedUpAt) : std::nullopt;
        expect(libraryFrom() == expected, what + "it says which library is whole in it");
        CompactStickBackupOptions compact;
        compact.archivePath = f.archive;
        const CompactionOutcome compacted = CompactStickBackup::execute(compact);
        expect((compacted.status == CompactionOutcome::Status::Compacted
                || compacted.status == CompactionOutcome::Status::NothingToReclaim)
                   && oldLibraryAndNewFiles(f.restored(), old, now) == added && libraryFrom() == expected,
               what + "Compact keeps it all");
        // The next run, not stopped.
        f.options.cancel = CancellationToken();
        f.options.onProgress = {};
        const BackupStickOutcome next = BackupStick::execute(f.options);
        expect(next.status == BackupOutcomeStatus::Complete && manifestOf(f.archive).status == BackupStatus::Complete
                   && f.restored() == now,
               what + "the next run completes it");
    }
    expect(most == 3, "cancelled late and kept: all new music and its analysis is in it");
}

// The stick is pulled, or Engine DJ or rekordbox starts, at every point of
// the run. The stick then drops out of every following run too.
void pulledOrDjSoftware(bool pulled)
{
    int most = 0;
    for (int at = 1;; ++at) {
        Fixture f;
        f.backUp();
        const Files old = filesIn(f.stick);
        const std::string before = readFile(f.archive);
        f.change();
        const Files now = filesIn(f.stick);
        int reports = 0;
        bool stopped = false;
        // Windows does not rename a folder while a file in it is open, and
        // a report comes while the backup reads one. There the stick goes
        // at the backup's next look at it, when no file is open: the probe
        // before the next file, or the check that it is still there.
        bool pullWaits = false;
        bool renamed = false;
        const auto pull = [&] {
            std::error_code ec;
            fs::rename(f.stick, f.root / "pulled", ec);
            renamed = !ec;
            pullWaits = !renamed;
        };
        f.options.stickStillThere = [&] {
            if (pullWaits) {
                pull();
            }
            return fs::exists(f.stick / "Contents");
        };
        f.options.onProgress = [&](const BackupProgress &progress) {
            const bool reading = progress.phase == BackupProgress::Phase::Reading || progress.phase == BackupProgress::Phase::Database;
            if (reading && ++reports == at) {
                stopped = true;
                if (pulled) {
                    pull();
                }
            }
        };
        f.options.probeInterval = std::chrono::milliseconds(0);
        if (pulled) {
            f.options.conflictingProcessProbe = [&] {
                if (pullWaits) {
                    pull();
                }
                return false;
            };
        } else {
            f.options.conflictingProcessProbe = [&stopped] { return stopped; };
        }
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        if (!stopped) {
            break;
        }
        const std::string what = std::string(pulled ? "pulled" : "DJ software") + " at report " + std::to_string(at) + ": ";
        if (outcome.status == BackupOutcomeStatus::Complete) {
            expect(!pulled && f.restored() == now, what + "after the last file, so it is complete");
            continue;
        }
        const int added = oldLibraryAndNewFiles(f.restored(), old, now);
        most = std::max(most, added);
        expect(added >= 0, what + "the old library is whole in it");
        expect(added == 0 ? readFile(f.archive) == before : manifestOf(f.archive).status != BackupStatus::Complete,
               what + (added == 0 ? "with nothing new, the backup is as it was" : "not recorded as complete"));
        expect(outcome.status
                   == (!pulled         ? BackupOutcomeStatus::ConflictAborted
                           : added > 0 ? BackupOutcomeStatus::KeptPartial
                                       : BackupOutcomeStatus::Failed),
               what + "said");
        expect(BackupStick::verify(f.archive, CancellationToken::none()).ok, what + "it verifies");
        expect(!pulled || renamed, what + "the stick was pulled");
        if (renamed) {
            fs::rename(f.root / "pulled", f.stick);
        }
        f.options.onProgress = {};
        f.options.conflictingProcessProbe = {};
        f.options.stickStillThere = [&f] { return fs::exists(f.stick / "Contents"); };
        expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete && f.restored() == now,
               what + "the next run completes it");
    }
    expect(most == 3, std::string(pulled ? "pulled" : "DJ software") + " late: all new music and its analysis is in it");
}

// Windows does not rename a folder while a file in it is open, and a
// report comes while the backup still holds one. There the stick goes at
// the backup's next look at it, before it opens the next file: the probe,
// or the check that it is still there.
struct StickPull {
    fs::path stick;
    fs::path away;
    bool waits = false;
    bool done = false;
    void now()
    {
        std::error_code ec;
        fs::rename(stick, away, ec);
        done = !ec;
        waits = !done;
    }
    void ifWaiting()
    {
        if (waits) {
            now();
        }
    }
};

// A stick that lasts for two new files per run.
void keepsDroppingOut()
{
    Fixture f;
    f.backUp();
    const Files old = filesIn(f.stick);
    f.change();
    for (int i = 0; i < 6; ++i) {
        writeFile(f.stick / "Contents" / ("more" + std::to_string(i) + ".mp3"), std::string(1'000, char('0' + i)));
    }
    for (const std::string number : {"3", "4", "5", "6"}) {
        const fs::path folder = f.stick / "PIONEER" / "USBANLZ" / ("P00" + number) / ("000" + number);
        writeFile(folder / "ANLZ0000.DAT", "d" + number);
        writeFile(folder / "ANLZ0000.EXT", "e" + number);
    }
    const Files now = filesIn(f.stick);
    StickPull pull{f.stick, f.root / "pulled"};
    f.options.stickStillThere = [&f, &pull] {
        pull.ifWaiting();
        return fs::exists(f.stick / "Contents");
    };
    f.options.probeInterval = std::chrono::milliseconds(0);
    f.options.conflictingProcessProbe = [&pull] {
        pull.ifWaiting();
        return false;
    };
    std::size_t before = old.size();
    for (int run = 1; run <= 7; ++run) {
        pull.done = false;
        f.options.onProgress = [&f, &pull](const BackupProgress &progress) {
            if (progress.phase == BackupProgress::Phase::Reading && progress.filesDone == 2 && fs::exists(f.stick)
                && !pull.waits) {
                pull.now();
            }
        };
        BackupStick::execute(f.options);
        const std::string what = "keeps dropping out, run " + std::to_string(run) + ": ";
        expect(pull.done, what + "the stick was pulled");
        if (pull.done) {
            fs::rename(f.root / "pulled", f.stick);
        }
        const std::size_t held = f.restored().size();
        expect(held == before + 2, what + "two files further");
        before = held;
        expect(RestoreStickBackup::describe(f.archive).wholeLibraryFrom.has_value(), "and the old library is still whole");
    }
    f.options.onProgress = {};
    expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete && f.restored() == now,
           "keeps dropping out: complete once it holds");
}

// A backup that really lacks files is incomplete, and an unfinished update
// does not make it look better: one without export.pdb, as 1.0.x could leave
// it, and one whose export.pdb is older than the rest.
void lacksFiles()
{
    for (const bool first : {true, false}) {
        Fixture f;
        const std::string pdb = "PIONEER/rekordbox/export.pdb";
        if (!first) {
            f.backUp();
            f.change();
        }
        f.options.readLimitForTesting = [&pdb](const std::string &file) {
            return file == pdb ? std::optional<std::uint64_t>(10) : std::nullopt;
        };
        BackupStick::execute(f.options);
        f.options.readLimitForTesting = {};
        const auto whole = [&f] { return RestoreStickBackup::describe(f.archive).wholeLibraryFrom.has_value(); };
        const std::string what = first ? "a first backup without export.pdb" : "an update without the new export.pdb";
        expect(!whole(), what + ": incomplete");
        expect(RestoreStickBackup::describe(f.archive).lacksCatalog == first, what + ": its catalog is known to be missing, or not");
        writeFile(f.stick / "Contents" / "later1.mp3", "1");
        writeFile(f.stick / "Contents" / "later2.mp3", "2");
        CancellationToken cancel;
        f.options.cancel = cancel;
        f.options.onProgress = [&cancel](const BackupProgress &progress) {
            if (progress.phase == BackupProgress::Phase::Reading && progress.filesDone == 1) {
                cancel.cancel();
            }
        };
        BackupStickOutcome outcome = BackupStick::execute(f.options);
        assert(outcome.pending);
        outcome.pending->discard();
        outcome.pending.reset();
        bool started = false;
        f.options.cancel = CancellationToken();
        f.options.probeInterval = std::chrono::milliseconds(0);
        f.options.conflictingProcessProbe = [&started] { return started; };
        f.options.onProgress = [&started](const BackupProgress &progress) { started = progress.filesDone == 1; };
        const BackupStickOutcome stopped = BackupStick::execute(f.options);
        expect(stopped.status == BackupOutcomeStatus::ConflictAborted && stopped.updatedBackup && !whole()
                   && stopped.message.find("library") == std::string::npos,
               what + ", then DJ software: " + stopped.message);
        f.options.conflictingProcessProbe = {};
        writeFile(f.stick / "Contents" / "later3.mp3", "3");
        f.options.cancel = cancel = CancellationToken();
        f.options.onProgress = [&cancel](const BackupProgress &progress) {
            if (progress.phase == BackupProgress::Phase::Reading && progress.filesDone == 1) {
                cancel.cancel();
            }
        };
        outcome = BackupStick::execute(f.options);
        assert(outcome.pending);
        expect(outcome.pending->keep().status == BackupOutcomeStatus::KeptPartial && !whole(), what + ", then Keep: still incomplete");
        outcome.pending.reset();
        f.options.cancel = CancellationToken();
        f.options.onProgress = {};
        expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete && f.restored() == filesIn(f.stick),
               what + ": the next run completes it");
    }
}

// Another stick with the same name in its place: whose files were read last
// is not known.
void exchangedForAnother()
{
    Fixture f;
    f.backUp();
    f.change();
    const std::string before = readFile(f.archive);
    bool exchanged = false;
    f.options.stickStillThere = [&exchanged] { return !exchanged; };
    f.options.anotherStickThere = [&exchanged] { return exchanged; };
    f.options.onProgress = [&exchanged](const BackupProgress &progress) { exchanged = progress.filesDone == 5 || exchanged; };
    expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Failed && readFile(f.archive) == before,
           "another stick in its place: the backup is as it was");
}

std::string oldAndNow(const Files &restored, const Files &old, const Files &now, const std::string &oldPath)
{
    for (const auto &[path, content] : restored) {
        const Files &expected = path.starts_with(oldPath) ? old : now;
        if (expected.count(path) == 0 || expected.at(path) != content) {
            return path;
        }
    }
    const auto is = [&oldPath](const auto &file) { return file.first.starts_with(oldPath); };
    const auto isNot = [&is](const auto &file) { return !is(file); };
    return std::count_if(old.begin(), old.end(), is) + std::count_if(now.begin(), now.end(), isNot)
                == static_cast<std::ptrdiff_t>(restored.size())
        ? "as expected"
        : "a file is missing";
}

// A run that finishes, but could not read one changed file: that one keeps
// its old copy, the rest is the stick.
void oneFileNotRead()
{
    for (const bool readOnly : {false, true}) {
        for (const std::string path : {"Contents/a.mp3", "PIONEER/rekordbox/export.pdb", "Engine Library/Database2/m.db"}) {
            Fixture f;
            f.backUp();
            const Files old = filesIn(f.stick);
            f.change();
            const Files now = filesIn(f.stick);
            f.options.sourceReadOnly = readOnly;
            f.options.readLimitForTesting = [&path](const std::string &file) {
                return file == path ? std::optional<std::uint64_t>(3'000) : std::nullopt;
            };
            const BackupStickOutcome outcome = BackupStick::execute(f.options);
            const std::string what = path + (readOnly ? ", on a damaged stick" : "") + ": ";
            const std::string result = oldAndNow(f.restored(), old, now, path);
            expect(result == "as expected", what + "its whole old copy stays, the rest is updated (" + result + ")");
            expect(outcome.keptOld == 1 && outcome.salvaged.empty() && !outcome.warnings.empty()
                       && manifestOf(f.archive).status != BackupStatus::Complete,
                   what + "said, and not recorded as complete");
            expect(BackupStick::verify(f.archive, CancellationToken::none()).ok, what + "it verifies");
            CloneStickOptions clone;
            clone.backup = f.options;
            clone.targetRoot = f.root / "target";
            fs::create_directories(clone.targetRoot);
            const CloneStickOutcome cloned = CloneStick::execute(clone);
            expect(cloned.status != CloneStickOutcome::Status::Cloned, what + "a clone says it too");
            f.options.readLimitForTesting = {};
            f.options.sourceReadOnly = false;
            expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete && f.restored() == now,
                   what + "the next run completes it");
        }
    }
}

// An old log never comes back beside a new database, nor the other way round.
void databaseAndItsLogStayTogether()
{
    for (const bool read : {true, false}) {
        Fixture f;
        const fs::path log = f.stick / "Engine Library" / "Database2" / "m.db-journal";
        writeFile(log, std::string(600, '\0'));
        f.backUp();
        const Files old = filesIn(f.stick);
        fs::remove(log);
        f.change();
        writeFile(f.stick / "Contents" / "a.mp3", std::string(9'900, 'B'));
        const Files now = filesIn(f.stick);
        f.options.readLimitForTesting = [read](const std::string &file) {
            return file == (read ? "Contents/a.mp3" : "Engine Library/Database2/m.db") ? std::optional<std::uint64_t>(3'000)
                                                                                      : std::nullopt;
        };
        BackupStick::execute(f.options);
        const std::string result =
            oldAndNow(f.restored(), old, now, read ? "Contents/a.mp3" : "Engine Library/Database2/m.db");
        expect(result == "as expected",
               std::string("a database ") + (read ? "read" : "not read") + ": its log is of the same age (" + result + ")");
    }
}

// By name, not only those that open as SQLite: OneLibrary's is encrypted.
void everySetIsOfOneRun()
{
    const std::string one = "PIONEER/rekordbox/exportLibrary.db";
    const std::string engine = "Engine Library/Database2/m.db";
    struct Case
    {
        std::string what, main, notRead;
        bool oldLog, newLog;
        std::string log = "-wal";
    };
    for (const bool readOnly : {false, true}) {
        for (const Case &c : {Case{"its new log not read", one, one + "-wal", true, true},
                              Case{"not read, with a new log", one, one, true, true},
                              Case{"not read, with a first log", one, one, false, true},
                              Case{"not read, its log gone", one, one, true, false},
                              Case{"a damaged header, not read", engine, engine, false, true, "-journal"}}) {
            Fixture f;
            if (c.main == one) {
                writeFile(f.stick / one, std::string(4'000, 'o'));
            }
            if (c.oldLog) {
                writeFile(f.stick / (one + "-wal"), std::string(400, 'l'));
            }
            f.backUp();
            const Files old = filesIn(f.stick);
            f.change();
            writeFile(f.stick / c.main, std::string(5'000, 'O'));
            fs::remove(f.stick / (c.main + c.log));
            if (c.newLog) {
                writeFile(f.stick / (c.main + c.log), std::string(500, 'L'));
            }
            const Files now = filesIn(f.stick);
            f.options.sourceReadOnly = readOnly;
            f.options.readLimitForTesting = [&c](const std::string &file) {
                return file == c.notRead ? std::optional<std::uint64_t>(10) : std::nullopt;
            };
            const BackupStickOutcome outcome = BackupStick::execute(f.options);
            const std::string what = c.main + ", " + c.what + (readOnly ? ", on a damaged stick: " : ": ");
            const std::string result = oldAndNow(f.restored(), old, now, c.main);
            expect(result == "as expected", what + "the old set stays whole (" + result + ")");
            expect(outcome.keptOld == 1 && outcome.salvaged.empty() && manifestOf(f.archive).status != BackupStatus::Complete
                       && BackupStick::verify(f.archive, CancellationToken::none()).ok,
                   what + "said, incomplete, and it verifies");
            f.options.readLimitForTesting = {};
            f.options.sourceReadOnly = false;
            expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete && f.restored() == now,
                   what + "the next run completes it");
        }
    }
}

// A first backup too: an overlay restore would put a log without its database
// beside the database the stick has.
void firstBackupHasNoLogAlone()
{
    const std::string one = "PIONEER/rekordbox/exportLibrary.db";
    for (const std::string log : {"-wal", "-journal"}) {
        for (const std::string how : {"finished", "kept", "pulled"}) {
            Fixture f;
            writeFile(f.stick / one, std::string(4'000, 'o'));
            writeFile(f.stick / (one + log), std::string(400, 'l'));
            // A log that is alone on the stick as well is a file like any other.
            writeFile(f.stick / ("Contents/alone.db" + log), "alone");
            const Files now = filesIn(f.stick);
            f.options.readLimitForTesting = [&one](const std::string &file) {
                return file == one ? std::optional<std::uint64_t>(10) : std::nullopt;
            };
            CancellationToken cancel;
            f.options.cancel = cancel;
            f.options.stickStillThere = [&f] { return fs::exists(f.stick / "Contents"); };
            f.options.onProgress = [&](const BackupProgress &progress) {
                if (progress.phase != BackupProgress::Phase::Database || !fs::exists(f.stick)) {
                    return;
                }
                if (how == "kept") {
                    cancel.cancel();
                } else if (how == "pulled") {
                    fs::rename(f.stick, f.root / "pulled");
                }
            };
            BackupStickOutcome outcome = BackupStick::execute(f.options);
            if (outcome.pending) {
                outcome.pending->keep();
                outcome.pending.reset();
            }
            if (how == "pulled") {
                fs::rename(f.root / "pulled", f.stick);
            }
            const std::string what = "a first backup, " + how + ", exportLibrary.db not read: ";
            const Files held = f.restored();
            expect(held.count(one) == 0 && held.count(one + log) == 0, what + "its " + log + " is left out");
            expect(held.count("Contents/a.mp3") == 1 && held.count("Contents/alone.db" + log) == 1
                       && manifestOf(f.archive).status != BackupStatus::Complete
                       && BackupStick::verify(f.archive, CancellationToken::none()).ok,
                   what + "the rest is in it, and it verifies");
            f.options.readLimitForTesting = {};
            f.options.onProgress = {};
            f.options.cancel = CancellationToken();
            expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete && f.restored() == now,
                   what + "the next run completes it");
        }
    }
}

// The other way round: a first backup that read the database and not the log
// beside it holds neither, or a restore would put the database back without the
// changes its log still had. Off a damaged stick it keeps the database, and says
// that its latest changes may be missing.
void firstBackupHasNoDatabaseWithoutItsLog()
{
    const std::string one = "PIONEER/rekordbox/exportLibrary.db";
    for (const std::string log : {"-wal", "-journal"}) {
        for (const std::string how : {"read stops", "not looked at", "damaged stick"}) {
            Fixture f;
            writeFile(f.stick / one, std::string(4'000, 'o'));
            writeFile(f.stick / (one + log), std::string(400, 'l'));
            const Files now = filesIn(f.stick);
            if (how == "read stops") {
                f.options.readLimitForTesting = [&one, &log](const std::string &file) {
                    return file == one + log ? std::optional<std::uint64_t>(10) : std::nullopt;
                };
            } else {
                walkErrorForTesting = [&one, &log](WalkStep step, const std::string &path) {
                    return step == WalkStep::Look && path == one + log ? std::make_error_code(std::errc::io_error)
                                                                       : std::error_code();
                };
            }
            f.options.sourceReadOnly = how == "damaged stick";
            const BackupStickOutcome outcome = BackupStick::execute(f.options);
            walkErrorForTesting = nullptr;
            const std::string what = "a first backup, " + how + ", its " + log + " not read: ";
            const Files held = f.restored();
            const auto says = [&outcome, &one](const std::string &text) {
                return std::any_of(outcome.warnings.begin(), outcome.warnings.end(), [&](const std::string &warning) {
                    return warning.starts_with(one + ":") && warning.find(text) != std::string::npos;
                });
            };
            expect(held.count(one + log) == 0, what + "the log is not in it");
            if (how == "damaged stick") {
                expect(held.count(one) == 1 && says("its latest changes may be missing"),
                       what + "the database is kept, and the result says its latest changes may be missing");
            } else {
                expect(held.count(one) == 0 && says("left out"), what + "the database is left out with it, and said");
            }
            expect(held.count("Contents/a.mp3") == 1 && manifestOf(f.archive).status != BackupStatus::Complete
                       && BackupStick::verify(f.archive, CancellationToken::none()).ok,
                   what + "the rest is in it, it is not complete, and it verifies");
            if (how == "damaged stick") {
                continue;
            }
            f.options.readLimitForTesting = {};
            expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete && f.restored() == now,
                   what + "the next run completes it");
        }
    }
}

// A database the walk could not look at is on the stick all the same, and
// its log is no log alone: it is left out with it, off a damaged stick too.
void firstBackupHasNoLogOfADatabaseNotLookedAt()
{
    const std::string one = "PIONEER/rekordbox/exportLibrary.db";
    for (const std::string log : {"-wal", "-journal"}) {
        for (const bool damaged : {false, true}) {
            Fixture f;
            writeFile(f.stick / one, std::string(4'000, 'o'));
            writeFile(f.stick / (one + log), std::string(400, 'l'));
            const Files now = filesIn(f.stick);
            walkErrorForTesting = [&one](WalkStep step, const std::string &path) {
                return step == WalkStep::Look && path == one ? std::make_error_code(std::errc::io_error)
                                                             : std::error_code();
            };
            f.options.sourceReadOnly = damaged;
            BackupStick::execute(f.options);
            walkErrorForTesting = nullptr;
            const std::string what = std::string("a first backup") + (damaged ? " off a damaged stick" : "")
                + ", exportLibrary.db not looked at: ";
            const Files held = f.restored();
            expect(held.count(one) == 0 && held.count(one + log) == 0, what + "its " + log + " is left out");
            expect(held.count("Contents/a.mp3") == 1 && manifestOf(f.archive).status != BackupStatus::Complete
                       && BackupStick::verify(f.archive, CancellationToken::none()).ok,
                   what + "the rest is in it, it is not complete, and it verifies");
            if (!damaged) {
                expect(BackupStick::execute(f.options).status == BackupOutcomeStatus::Complete && f.restored() == now,
                       what + "the next run completes it");
            }
        }
    }
}

// A restore that stopped left a database without its log: the log moved
// aside, a record beside it naming the database it belongs to, or the
// backup's own log half written under a temporary name (#481). The backup
// reads neither, keeps what it had, and says the way out first. Off a
// read-only stick, where no restore can finish it, it keeps what it can.
// A copy: a pointer into the manifest would outlive it.
std::optional<ManifestRow> rowOf(const fs::path &archive, const std::string &path)
{
    const BackupManifest manifest = manifestOf(archive);
    for (const ManifestRow &row : manifest.rows) {
        if (row.path == path) {
            return row;
        }
    }
    return std::nullopt;
}

std::optional<NotReadNote> noteOf(const fs::path &archive)
{
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
    const auto reader = Zip64Reader::tryOpen(file);
    const BackupManifest manifest = manifestOf(archive);
    return reader ? notReadNoteOf(*reader, manifest) : std::nullopt;
}

bool hasDash(const std::string &text)
{
    return text.find(" - ") != std::string::npos || text.find("\xE2\x80\x94") != std::string::npos
        || text.find("\xE2\x80\x93") != std::string::npos || text.find("--") != std::string::npos;
}

void afterAStoppedRestore()
{
    const std::string one = "PIONEER/rekordbox/exportLibrary.db";
    const std::string wayOut = "Restore again, or use Carry On, then back up.";
    enum class Record { Matches, Missing, OtherTime, Empty, Cut, OtherSize, OtherHash, InDoubt };
    struct Way
    {
        std::string log;
        std::string leftoverSuffix;
        Record record;
        std::string name;
        bool held = true;      // the set stands without its log
        bool emptyAside = false;
    };
    const std::string tmp = ".seabass-restore-tmp";
    const std::vector<Way> ways = {
        {"-wal", ".seabass-restore-aside", Record::Matches, "its -wal moved aside"},
        {"-journal", ".seabass-restore-aside.2", Record::Matches, "its -journal moved aside the second way"},
        {"-wal", ".seabass-restore-aside", Record::Missing, "its -wal moved aside, no record"},
        {"-wal", ".seabass-restore-aside", Record::OtherTime, "its -wal moved aside, the record an hour off"},
        {"-wal", ".seabass-restore-aside", Record::Empty, "its -wal moved aside, the record empty"},
        {"-journal", ".seabass-restore-aside", Record::Cut, "its -journal moved aside, the record cut short"},
        {"-wal", tmp, Record::Missing, "the backup's -wal half written"},
        {"-journal", tmp, Record::Missing, "the backup's -journal half written"},
        {"-journal", ".seabass-restore-aside", Record::OtherSize, "a -journal aside of a database of another size", false},
        {"-wal", ".seabass-restore-aside", Record::OtherHash, "a -wal aside of another database of the same size", false},
        // A failed restore kept it because another program wrote the
        // database meanwhile (#511): its record names another database,
        // but the one there may lack the log.
        {"-wal", ".seabass-restore-aside", Record::InDoubt, "a -wal a failed restore kept aside in doubt"},
        {"-journal", ".seabass-restore-aside", Record::InDoubt, "a -journal a failed restore kept aside in doubt"},
        {"-wal", ".seabass-restore-aside", Record::Matches, "an empty -wal aside", false, true},
        {"", tmp, Record::Missing, "the database's own temporary file", false},
    };
    for (const Way &way : ways) {
        for (const bool update : {false, true}) {
            for (const bool readOnly : {false, true}) {
                Fixture f;
                f.options.sourceReadOnly = readOnly;
                const std::string what = std::string(update ? "an update" : "a first backup")
                    + (readOnly ? " off a read-only stick" : "") + ", " + way.name + ": ";
                writeFile(f.stick / one, std::string(4'000, 'o'));
                if (update) {
                    f.options.sourceReadOnly = false;
                    f.backUp();
                    f.options.sourceReadOnly = readOnly;
                    writeFile(f.stick / one, std::string(4'200, 'O'));
                }
                const std::uint64_t now = update ? 4'200u : 4'000u;
                const std::string leftoverPath = one + way.log + way.leftoverSuffix;
                const fs::path leftover = f.stick / seabass::pathFromUtf8(leftoverPath);
                writeFile(leftover, way.emptyAside ? std::string() : std::string(400, 'l'));
                if (way.leftoverSuffix != tmp && way.record != Record::Missing) {
                    std::string record = mainFileRecord(f.stick / one);
                    assert(!record.empty());
                    const std::size_t sizeEnd = record.find('\n', record.find('\n') + 1);
                    const std::size_t timeEnd = record.find('\n', sizeEnd + 1);
                    if (way.record == Record::OtherTime) {
                        const std::int64_t time = std::stoll(record.substr(sizeEnd + 1, timeEnd - sizeEnd - 1));
                        record = record.substr(0, sizeEnd + 1) + std::to_string(time + 3600) + record.substr(timeEnd);
                    } else if (way.record == Record::Empty) {
                        record.clear();
                    } else if (way.record == Record::Cut) {
                        record.resize(timeEnd + 10);
                    } else if (way.record == Record::OtherSize) {
                        record = record.substr(0, record.find('\n') + 1) + "1" + record.substr(sizeEnd);
                    } else if (way.record == Record::OtherHash) {
                        record = record.substr(0, timeEnd + 1) + std::string(64, '0') + "\n";
                    } else if (way.record == Record::InDoubt) {
                        record = record.substr(0, timeEnd + 1) + std::string(64, '0') + "\n" + "kept-in-doubt\n";
                    }
                    writeFile(asideRecordPath(leftover), record);
                }
                const BackupStickOutcome outcome = BackupStick::execute(f.options);
                const std::optional<ManifestRow> db = rowOf(f.archive, one);
                const BackupStatus status = manifestOf(f.archive).status;
                if (!way.held) {
                    expect(outcome.unfinishedRestore.empty() && status == BackupStatus::Complete && db != std::nullopt
                               && db->size == now,
                           what + "nothing stands without its log: the database is backed up as it is, and the backup is complete");
                    continue;
                }
                expect(status != BackupStatus::Complete && outcome.notAllRead, what + "the backup is not called complete");
                expect(rowOf(f.archive, one + way.log) == std::nullopt && rowOf(f.archive, leftoverPath) == std::nullopt,
                       what + "nor holds its log, under either name");
                expect(rowOf(f.archive, "Contents/a.mp3") != std::nullopt && BackupStick::verify(f.archive, CancellationToken::none()).ok,
                       what + "the rest is in it, and it verifies");
                expect(!outcome.filesNotRead && outcome.keptUnseen == 0 && !outcome.partOfStickNotRead,
                       what + "nothing is called unread that was not");
                if (readOnly) {
                    // No restore can finish it here: what there is is kept.
                    const std::string said = update ? "this backup keeps its earlier copy, because a stopped restore"
                                                    : "kept without its " + way.log + ", which a stopped restore";
                    const bool says = std::any_of(outcome.warnings.begin(), outcome.warnings.end(), [&](const std::string &w) {
                        return w.starts_with(one + ": " + (update ? "" : "")) && w.find(said) != std::string::npos
                            && (update || w.ends_with("so its latest changes may be missing")) && !hasDash(w);
                    });
                    expect(says, what + "it says what it kept, and that its latest changes may be missing");
                    expect(outcome.unfinishedRestore.empty(), what + "no \"Restore again\" on a stick nothing can write to");
                    expect(db != std::nullopt && db->size == 4'000u,
                           what + (update ? "the backup keeps its earlier copy" : "the database is kept, as it can be read"));
                    expect(outcome.unfinishedRestoreReadOnly.starts_with(one + ": ")
                               && outcome.unfinishedRestoreReadOnly.find(said) != std::string::npos
                               && !hasDash(outcome.unfinishedRestoreReadOnly),
                           what + "the headline says it too: " + outcome.unfinishedRestoreReadOnly);
                    if (!update) {
                        // Backed up again as it is: the earlier copy is the
                        // database without its log, and stays in question (R3).
                        BackupStick::execute(f.options);
                        const std::optional<NotReadNote> note = noteOf(f.archive);
                        expect(note && note->names(one) && note->names(one + way.log),
                               what + "backed up again, the note still names the database and its log");
                    }
                    continue;
                }
                expect(outcome.unfinishedRestore.rfind(wayOut, 0) == 0
                           && std::find(outcome.warnings.begin(), outcome.warnings.end(), outcome.unfinishedRestore)
                                  != outcome.warnings.end()
                           && outcome.unfinishedRestore.find(one) != std::string::npos
                           && outcome.unfinishedRestore.find("did not finish") != std::string::npos
                           && !hasDash(outcome.unfinishedRestore),
                       what + "the result starts with the way out and names the database: " + outcome.unfinishedRestore);
                expect(outcome.unfinishedRestore.find(update ? "keeps its earlier copy" : "was not backed up this time")
                           != std::string::npos,
                       what + "it says what the backup has of it: " + outcome.unfinishedRestore);
                if (way.leftoverSuffix == tmp) {
                    expect(outcome.unfinishedRestore.find("If it still says so after that, remove " + leftoverPath
                                                          + " from the stick, and the next backup takes the database as it is.")
                               != std::string::npos,
                           what + "it names the file in the way, and what removing it does: " + outcome.unfinishedRestore);
                }
                if (way.leftoverSuffix != tmp) {
                    expect(outcome.unfinishedRestore.find("waits as " + leftoverPath) != std::string::npos
                               && (outcome.unfinishedRestore.find("copy it off the stick") != std::string::npos)
                                   == (way.record == Record::Missing),
                           what + "it names the file set aside, and what to do with one no restore can put back: "
                               + outcome.unfinishedRestore);
                }
                if (way.record == Record::InDoubt) {
                    // The way out for someone who keeps the library on the
                    // stick: the right program, the backup copied first, and
                    // a look at all of it, as opening it proves little with
                    // a -journal set aside (#511).
                    const std::string &said = outcome.unfinishedRestore;
                    // Only a backup that keeps an earlier copy has one to keep.
                    expect((said.find("first copy this backup") != std::string::npos) == update
                               && said.find("open the stick in rekordbox and check that all playlists and tracks are there")
                                      != std::string::npos
                               && said.find("Engine DJ") == std::string::npos
                               // Copied off before opening, as opening may write
                               // to it; and what to do if something is missing.
                               && said.find("the library and that file off the stick") != std::string::npos
                               && said.find("If anything is missing, restore again instead.") != std::string::npos
                               && said.find("If all is there, remove that file from the stick") != std::string::npos,
                           what + "it gives the other way out, for rekordbox, backup first: " + said);
                }
                expect(update ? db != std::nullopt && db->size == 4'000u : db == std::nullopt,
                       what + (update ? "the backup keeps its earlier copy of the database"
                                      : "the backup holds no database"));
                const std::optional<NotReadNote> note = noteOf(f.archive);
                expect(update ? !note || (!note->names(one) && !note->names(one + way.log))
                              : note && note->names(one) && note->names(one + way.log),
                       what + (update ? "the note leaves the kept set to the restore, which finishes it"
                                      : "the note names the database and its log"));
                // Restoring again settles the log; the next backup takes the database.
                fs::remove(leftover);
                fs::remove(asideRecordPath(leftover));
                const BackupStickOutcome next = BackupStick::execute(f.options);
                const std::optional<ManifestRow> after = rowOf(f.archive, one);
                expect(next.status == BackupOutcomeStatus::Complete && next.unfinishedRestore.empty()
                           && manifestOf(f.archive).status == BackupStatus::Complete && after != std::nullopt && after->size == now,
                       what + "once the restore is finished, the next backup takes the database and completes");
            }
        }
    }
}

// The second run still cannot look at the database, or now at its log: an
// update keeps the set as it was, never one half of it (S1 and S2 for an
// update).
void updateKeepsASetPartlyNotLookedAt()
{
    const std::string one = "PIONEER/rekordbox/exportLibrary.db";
    for (const bool readOnly : {false, true}) {
        // The database not looked at, twice; its -wal readable.
        {
            Fixture f;
            writeFile(f.stick / one, std::string(4'000, 'o'));
            writeFile(f.stick / (one + "-wal"), std::string(400, 'l'));
            walkErrorForTesting = [&one](WalkStep step, const std::string &path) {
                return step == WalkStep::Look && path == one ? std::make_error_code(std::errc::io_error) : std::error_code();
            };
            f.options.sourceReadOnly = readOnly;
            BackupStick::execute(f.options);
            writeFile(f.stick / (one + "-wal"), std::string(500, 'L'));
            BackupStick::execute(f.options);
            walkErrorForTesting = nullptr;
            const std::string what = std::string("a second run") + (readOnly ? " off a read-only stick" : "")
                + ", exportLibrary.db still not looked at: ";
            expect(rowOf(f.archive, one + "-wal") == std::nullopt && rowOf(f.archive, one) == std::nullopt,
                   what + "its -wal is not stored alone");
        }
        // The backup has the database whole; it changed since, and has a
        // -wal the walk cannot look at.
        {
            Fixture f;
            writeFile(f.stick / one, std::string(4'000, 'o'));
            f.backUp();
            writeFile(f.stick / one, std::string(4'200, 'O'));
            writeFile(f.stick / (one + "-wal"), std::string(400, 'l'));
            walkErrorForTesting = [&one](WalkStep step, const std::string &path) {
                return step == WalkStep::Look && path == one + "-wal" ? std::make_error_code(std::errc::io_error)
                                                                      : std::error_code();
            };
            f.options.sourceReadOnly = readOnly;
            BackupStick::execute(f.options);
            walkErrorForTesting = nullptr;
            const std::string what = std::string("an update") + (readOnly ? " off a read-only stick" : "")
                + ", the database changed and its -wal not looked at: ";
            const std::optional<ManifestRow> db = rowOf(f.archive, one);
            expect(db != std::nullopt && db->size == 4'000u && rowOf(f.archive, one + "-wal") == std::nullopt
                       && manifestOf(f.archive).status != BackupStatus::Complete,
                   what + "the backup keeps its whole earlier copy, not the new database without its log");
            f.options.sourceReadOnly = false;
            const BackupStickOutcome next = BackupStick::execute(f.options);
            const std::optional<ManifestRow> after = rowOf(f.archive, one);
            expect(next.status == BackupOutcomeStatus::Complete && after != std::nullopt && after->size == 4'200u
                       && rowOf(f.archive, one + "-wal") != std::nullopt,
                   what + "once the walk can look, the set is taken whole");
        }
    }
}

// A folder listed only in part, the database in what was listed: nobody
// knows whether it has a log, and the result does not claim one (S4).
void firstBackupInAPartlyListedFolder()
{
    const std::string one = "PIONEER/rekordbox/exportLibrary.db";
    for (const bool readOnly : {false, true}) {
        Fixture f;
        writeFile(f.stick / one, std::string(4'000, 'o'));
        // The database alone in its folder: the listing breaks off after
        // the first entry, and which entry comes first is the filesystem's
        // choice (on miro btrfs lists export.pdb first, tmpfs the newer
        // exportLibrary.db).
        fs::remove(f.stick / "PIONEER" / "rekordbox" / "export.pdb");
        int calls = 0;
        walkErrorForTesting = [&calls](WalkStep step, const std::string &path) {
            return step == WalkStep::List && path == "PIONEER/rekordbox/" && ++calls == 2
                     ? std::make_error_code(std::errc::io_error)
                     : std::error_code();
        };
        f.options.sourceReadOnly = readOnly;
        const BackupStickOutcome outcome = BackupStick::execute(f.options);
        walkErrorForTesting = nullptr;
        const std::string what = std::string("a first backup") + (readOnly ? " off a read-only stick" : "")
            + ", PIONEER/rekordbox listed in part after the database: ";
        expect(calls >= 2, what + "the listing broke off");
        const auto says = [&](const std::string &text) {
            return std::any_of(outcome.warnings.begin(), outcome.warnings.end(), [&](const std::string &w) {
                return w.starts_with(one + ":") && w.find(text) != std::string::npos;
            });
        };
        expect(says("could not see whether it has a -wal") && !says("its -wal was not read")
                   && !says("its -wal, which was not read"),
               what + "it says Seabass could not see whether there is a -wal, not that one was not read");
    }
}

// Clone of a stick a restore left that way says so, and nothing untrue (S1).
void cloneOfAStickARestoreLeft()
{
    const std::string one = "PIONEER/rekordbox/exportLibrary.db";
    for (const bool backedUpBefore : {false, true}) {
        Fixture f;
        writeFile(f.stick / one, std::string(4'000, 'o'));
        if (backedUpBefore) {
            f.backUp();
        }
        const fs::path aside = f.stick / (one + "-wal.seabass-restore-aside");
        writeFile(aside, std::string(400, 'l'));
        writeFile(asideRecordPath(aside), mainFileRecord(f.stick / one));
        CloneStickOptions clone;
        clone.backup = f.options;
        clone.targetRoot = f.root / "target";
        fs::create_directories(clone.targetRoot / "PIONEER");  // a stick, as a clone writes only to one
        clone.targetLabel = f.options.stickLabel;  // no covers to move to another drive's name
        const CloneStickOutcome cloned = CloneStick::execute(clone);
        const std::vector<std::string> &warnings = cloned.restore.warnings;
        const auto says = [&](const std::string &text) {
            return std::any_of(warnings.begin(), warnings.end(),
                               [&](const std::string &w) { return w.find(text) != std::string::npos; });
        };
        const std::string what = std::string("a clone of a stick a restore left") + (backedUpBefore ? ", backed up before" : "") + ": ";
        expect(says("Restore the source stick again, or use Carry On, then clone it again.") && says(one)
                   && says(backedUpBefore ? "as the last backup had it" : "was not copied"),
               what + "it says the way out, and what the target has of the database");
        expect(!says("Part of the source stick could not be read") && !says("could not be read, or changed while being copied"),
               what + "nothing is called unreadable that was read");
        expect(cloned.status != CloneStickOutcome::Status::Cloned, what + "the clone is not called clean");
        expect(fs::exists(clone.targetRoot / one) == backedUpBefore && !fs::exists(clone.targetRoot / (one + "-wal")),
               what + "the target has the database only as a backup had it, whole");
        expect(warnings.size() == 1, what + "the way out is the one warning (" + std::to_string(warnings.size()) + ")");
    }
}

void cloneSaysWhy()
{
    for (const bool pulled : {true, false}) {
        Fixture f;
        f.backUp();
        f.change();
        CancellationToken cancel;
        StickPull pull{f.stick, f.root / "pulled"};
        f.options.stickStillThere = [&f, &pull] {
            pull.ifWaiting();
            return fs::exists(f.stick / "Contents");
        };
        f.options.probeInterval = std::chrono::milliseconds(0);
        f.options.conflictingProcessProbe = [&pull] {
            pull.ifWaiting();
            return false;
        };
        CloneStickOptions clone;
        clone.cancel = cancel;
        clone.onProgress = [&](const CloneProgress &clone) {
            const BackupProgress &progress = clone.backup;
            if (clone.stage != CloneProgress::Stage::Backup || progress.phase != BackupProgress::Phase::Reading
                || !fs::exists(f.stick)) {
                return;
            }
            if (!pulled) {
                cancel.cancel();
            } else if (progress.filesDone == 2 && !pull.waits) {
                pull.now();
            }
        };
        clone.backup = f.options;
        clone.targetRoot = f.root / "target";
        fs::create_directories(clone.targetRoot);
        const CloneStickOutcome cloned = CloneStick::execute(clone);
        expect(pulled ? cloned.status == CloneStickOutcome::Status::BackupIncomplete
                       && cloned.message.starts_with("The stick could not be read to the end.")
                      : cloned.status == CloneStickOutcome::Status::Cancelled
                       && cloned.message
                           == "Stopped during the backup step. No new file was finished yet, so the backup is as it was. The "
                              "target was not touched.",
               std::string(pulled ? "a clone whose source is pulled" : "a clone cancelled at once") + ": " + cloned.message);
    }
}

// Full, or failing, at every file: rolled back at once.
void writingFails()
{
    for (const bool first : {false, true}) {
        bool failed = true;
        for (int at = 1; failed; ++at) {
            Fixture f;
            std::string before;
            if (!first) {
                f.backUp();
                before = readFile(f.archive);
            }
            f.change();
            int writes = 0;
            failed = false;
            archiveWriteForTesting = [&] {
                if (++writes == at) {
                    failed = true;
                    throw ArchiveDiskFullError("no space left");
                }
            };
            const BackupStickOutcome outcome = BackupStick::execute(f.options);
            archiveWriteForTesting = {};
            if (!failed) {
                assert(outcome.status == BackupOutcomeStatus::Complete);
                break;
            }
            const std::string what = std::string(first ? "a first backup" : "an update") + ", disk full at write " + std::to_string(at) + ": ";
            expect(outcome.status == BackupOutcomeStatus::Failed
                       && outcome.message
                           == std::string("The disk with the backups is full, so ")
                               + (first ? "no backup was made" : "the backup was not changed")
                               + ". Free up some space and try again.",
                   what + "said (" + outcome.message + ")");
            expect(first ? !fs::exists(f.archive) : readFile(f.archive) == before, what + "nothing is left of the run");
            expect(!fs::exists(BackupStick::journalPathFor(f.archive)) || fs::is_empty(BackupStick::journalPathFor(f.archive)),
                   what + "nor in the journal");
        }
    }
}

// A database that cannot be read keeps the copy it had, so the backup says
// which libraries are in it; one that never had any says none. And no run
// claims to know why: DJ software, a database that kept changing and a read
// error all end in the same status.
void saysWhichLibrariesItHolds()
{
    const std::string db = "Engine Library/Database2/m.db";
    using Names = std::vector<std::string>;
    for (const bool first : {false, true}) {
        Fixture f;
        if (!first) {
            f.backUp();
            f.change();
        }
        f.options.readLimitForTesting = [&db](const std::string &file) {
            return file == db ? std::optional<std::uint64_t>(0) : std::nullopt;
        };
        BackupStick::execute(f.options);
        f.options.readLimitForTesting = {};
        const std::string what = first ? "a first backup without its database: " : "an update that could not read the database: ";
        expect(manifestOf(f.archive).status == BackupStatus::PartialConflict, what + "the status");
        const Names expected = first ? Names{"DeviceLibrary"} : Names{"Engine DJ library", "DeviceLibrary"};
        expect(RestoreStickBackup::describe(f.archive).librariesHeld == expected, what + "the list of backups names what is in it");
        expect(BackupStick::preview(f.options).previousLibrariesHeld == expected, what + "the backup page too");
        RestoreOptions restore;
        restore.archivePath = f.archive;
        restore.targetRoot = f.root / "target";
        restore.exact = true;
        fs::create_directories(restore.targetRoot);
        const RestorePreview preview = RestoreStickBackup::preview(restore);
        expect(preview.librariesHeld == expected, what + "the restore page too");
        expect(preview.extrasStay == "the backup could not read every library", what + "exact: " + preview.extrasStay);
    }
}

}  // namespace

int main()
{
    stickWaitForTesting = [] {};
    cancelAndKeep();
    pulledOrDjSoftware(true);
    pulledOrDjSoftware(false);
    keepsDroppingOut();
    lacksFiles();
    exchangedForAnother();
    oneFileNotRead();
    databaseAndItsLogStayTogether();
    everySetIsOfOneRun();
    firstBackupHasNoLogAlone();
    firstBackupHasNoDatabaseWithoutItsLog();
    firstBackupHasNoLogOfADatabaseNotLookedAt();
    afterAStoppedRestore();
    updateKeepsASetPartlyNotLookedAt();
    firstBackupInAPartlyListedFolder();
    cloneOfAStickARestoreLeft();
    cloneSaysWhy();
    writingFails();
    saysWhichLibrariesItHolds();
    if (failures > 0) {
        return 1;
    }
    std::cout << "backup_unfinished_update_test: ok\n";
    return 0;
}
