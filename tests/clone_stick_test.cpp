// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <atomic>
#include <fstream>
#include <utility>
#include <chrono>
#include <algorithm>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "application/bounded_look.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "stick_fixture.hpp"

#include "hang_limit.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
using seabass::infrastructure::stick_backup::BackupStatus;
namespace fs = std::filesystem;

namespace
{

struct Fixture
{
    fs::path root;
    fs::path source;
    fs::path archive;
    fs::path target;
    CloneStickOptions options;

    explicit Fixture(const std::string &name)
        : root(seabass::testing::scratchRoot() / ("seabass_clone_stick_test_" + name)), source(root / "source"),
          archive(root / "Seabass Backups" / "SOURCE.zip"), target(root / "target")
    {
        fs::remove_all(root);
        writeFile(source / "Contents" / "a.mp3", pseudoRandom(90'000, 1), 1'700'000'000);
        writeFile(source / "Contents" / "Sub" / "b.mp3", pseudoRandom(40'000, 2), 1'700'000'001);
        writeFile(source / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 4), 1'700'000'003);
        createEngineDb(source / "Engine Library" / "Database2" / "m.db");
        fs::create_directories(source / "Engine Library" / "Music");
        fs::create_directories(target);
        options.backup.stickRoot = source;
        options.backup.archivePath = archive;
        options.backup.stickIdentifier = "uuid-source";
        options.backup.stickLabel = "SOURCE";
        options.targetRoot = target;
        // A target with the source's own label, so the cases that are not
        // about covers get the library exactly as it is: the fixture's
        // m.db is a single table, not an Engine library a cover could be
        // looked up in. The cover cases set the label they are about.
        options.targetLabel = "SOURCE";
    }
    ~Fixture()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();  // the fake sticks are bare scratch folders
    // ---- First clone onto an empty target: archive created, target equals source ----
    {
        Fixture f("first");
        CloneStickPreview preview = CloneStick::preview(f.options);
        assert(preview.error.empty());
        assert(!preview.backup.archiveExists);
        assert(!preview.archiveCurrent);
        assert(!preview.restore.has_value());
        assert(preview.sourceBytes > 130'000);
        assert(preview.bytesToTarget == preview.sourceBytes);
        assert(preview.enoughTargetSpace);
        assert(!preview.targetHasEngineLibrary);

        int backupTicks = 0;
        int restoreTicks = 0;
        f.options.onProgress = [&](const CloneProgress &p) {
            (p.stage == CloneProgress::Stage::Backup ? backupTicks : restoreTicks)++;
        };
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.backupStatus == BackupOutcomeStatus::Complete);
        assert(outcome.restoreStarted);
        assert(outcome.restore.status == RestoreSummary::Status::Restored);
        assert(outcome.restore.filesWritten >= 4);
        assert(backupTicks > 0 && restoreTicks > 0);
        assert(fs::exists(f.archive));
        assert(snapshot(f.target) == snapshot(f.source));

        // ---- Second run with nothing changed: backup skipped, nothing written ----
        preview = CloneStick::preview(f.options);
        assert(preview.error.empty());
        assert(preview.archiveCurrent);
        assert(preview.restore.has_value());
        assert(preview.restore->filesToWrite == 0);
        assert(preview.bytesToTarget == 0);
        assert(preview.targetHasEngineLibrary);

        outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.backupStatus == BackupOutcomeStatus::NothingToDo);
        assert(outcome.restore.filesWritten == 0);
        assert(outcome.restore.filesUnchanged >= 4);

        // ---- Source changes (a file and the database): target follows ----
        writeFile(f.source / "Contents" / "a.mp3", pseudoRandom(95'000, 9), 1'700'000'500);
        writeFile(f.source / "Contents" / "c.mp3", pseudoRandom(1'000, 10), 1'700'000'501);
        appendEngineDbRow(f.source / "Engine Library" / "Database2" / "m.db", "Contents/c.mp3");
        preview = CloneStick::preview(f.options);
        assert(!preview.archiveCurrent);
        assert(preview.backup.added == 1);
        assert(preview.backup.changed >= 1);
        assert(preview.backup.databaseChanged);
        assert(preview.bytesToTarget >= 96'000);

        outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.backupStatus == BackupOutcomeStatus::Complete);
        assert(outcome.restore.filesWritten >= 3);  // a.mp3, c.mp3, m.db
        assert(snapshot(f.target) == snapshot(f.source));
        std::cout << "case 1 (first clone, no-op rerun, update after source change) OK\n";
    }

    // ---- Overlay keeps a stray file on the target; exact removes it ----
    {
        Fixture f("modes");
        writeFile(f.target / "holiday-photos.txt", "keep me", 1'700'000'100);
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.extrasRemoved == 0);
        assert(fs::exists(f.target / "holiday-photos.txt"));

        f.options.exact = true;
        outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.extrasRemoved == 1);
        assert(!fs::exists(f.target / "holiday-photos.txt"));
        assert(snapshot(f.target) == snapshot(f.source));
        std::cout << "case 2 (overlay keeps extras, exact removes them) OK\n";
    }

    // ---- Exact removes only what was counted when it was confirmed (#631) ----
    {
        Fixture f("confirmed");
        writeFile(f.target / "holiday-photos.txt", "counted", 1'700'000'100);
        writeFile(f.target / "Notes" / "set.txt", "counted", 1'700'000'100);
        // Known before there is any backup: the source itself is asked.
        CloneStickPreview preview = CloneStick::preview(f.options);
        assert(!preview.restore);
        assert((preview.extras.paths == std::set<std::string>{"Notes", "Notes/set.txt", "holiday-photos.txt"}));

        // After the confirmation: one file more, and one counted file is another.
        writeFile(f.target / "Notes" / "new.txt", "copied meanwhile", 1'700'000'200);
        writeFile(f.target / "holiday-photos.txt", "changed since", 1'700'000'300);
        f.options.exact = true;
        f.options.confirmedExtras = preview.extras;
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.extrasRemoved == 1);
        assert(!fs::exists(f.target / "Notes" / "set.txt"));
        assert(readFile(f.target / "Notes" / "new.txt") == "copied meanwhile");
        assert(readFile(f.target / "holiday-photos.txt") == "changed since");
        assert(outcome.restore.keptAddedAfterStop == std::vector<std::string>{"Notes/new.txt"});
        assert(outcome.restore.keptChangedAfterStop == std::vector<std::string>{"holiday-photos.txt"});

        // Counted now, with the backup there as well, and copied again: gone.
        preview = CloneStick::preview(f.options);
        assert(preview.restore && preview.restore->extras == 3 && preview.extras.paths.size() == 3);
        f.options.confirmedExtras = preview.extras;
        outcome = CloneStick::execute(f.options);
        assert(outcome.restore.keptAddedAfterStop.empty() && outcome.restore.keptChangedAfterStop.empty());
        assert(snapshot(f.target) == snapshot(f.source));
        std::cout << "case 2b (exact removes only what was counted at the confirmation) OK\n";
    }

    // ---- The count asks the source as it is, not its older backup (#631) ----
    {
        Fixture f("counted");
        assert(CloneStick::execute(f.options).status == CloneStickOutcome::Status::Cloned);
        // Deleted on the source since the backup: an exact copy removes it.
        fs::remove(f.source / "Contents" / "a.mp3");
        const CloneStickPreview preview = CloneStick::preview(f.options);
        assert(preview.extras.paths == std::set<std::string>{"Contents/a.mp3"});
        f.options.exact = true;
        f.options.confirmedExtras = preview.extras;
        const CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.restore.extrasRemoved == 1);
        assert(outcome.restore.keptAddedAfterStop.empty());
        assert(snapshot(f.target) == snapshot(f.source));
        std::cout << "case 2c (the count asks the source itself) OK\n";
    }

    // ---- An exact restore with files it did not count asks again (#631) ----
    {
        Fixture f("restore_confirmed");
        assert(CloneStick::execute(f.options).status == CloneStickOutcome::Status::Cloned);
        const fs::path other = f.root / "other";
        writeFile(other / "old.txt", "counted", 1'700'000'100);
        RestoreOptions restore;
        restore.archivePath = f.archive;
        restore.targetRoot = other;
        restore.targetLabel = "SOURCE";
        restore.exact = true;
        restore.confirmedExtras = RestoreStickBackup::preview(restore).extrasSeen;
        assert(restore.confirmedExtras->paths == std::set<std::string>{"old.txt"});

        writeFile(other / "new.txt", "copied meanwhile", 1'700'000'200);
        std::map<std::string, std::string> before = snapshot(other);
        RestoreSummary summary = RestoreStickBackup::execute(restore);
        assert(summary.extrasNotConfirmed == 1);
        assert(summary.stickUntouched && summary.filesWritten == 0 && summary.extrasRemoved == 0);
        assert(snapshot(other) == before);

        // With another stick in its place there is nothing to ask again about.
        restore.targetRefusal = [] { return std::string("Another stick is there."); };
        summary = RestoreStickBackup::execute(restore);
        assert(summary.notTheTarget && summary.extrasNotConfirmed == 0 && summary.message == "Another stick is there.");
        assert(snapshot(other) == before);
        restore.targetRefusal = {};

        // A counted file with another time is another file.
        fs::remove(other / "new.txt");
        writeFile(other / "old.txt", "counted", 1'700'000'300);
        before = snapshot(other);
        summary = RestoreStickBackup::execute(restore);
        assert(summary.extrasNotConfirmed == 1 && snapshot(other) == before);

        // One that went since is no reason to ask, nor is a new empty folder.
        const RestorePreview again = RestoreStickBackup::preview(restore);
        restore.confirmedExtras = again.extrasSeen;
        restore.confirmedExtras->paths.insert("gone.txt");
        restore.confirmedExtras->stamps["gone.txt"] = {1, 1};
        fs::create_directories(other / "Empty");

        // Changed while the restore runs: kept, and said.
        bool changed = false;
        restore.onProgress = [&](const RestoreProgress &progress) {
            if (progress.phase == RestoreProgress::Phase::Writing && !changed) {
                changed = true;
                writeFile(other / "old.txt", "written while it ran", 1'700'000'400);
            }
        };
        summary = RestoreStickBackup::execute(restore);
        assert(changed);
        assert(summary.extrasNotConfirmed == 0 && summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(readFile(other / "old.txt") == "written while it ran");
        assert(std::any_of(summary.warnings.begin(), summary.warnings.end(), [](const std::string &warning) {
            return warning.starts_with("old.txt was kept: it changed while the restore ran");
        }));

        // Counted as it is now: it goes.
        restore.onProgress = {};
        restore.confirmedExtras = RestoreStickBackup::preview(restore).extrasSeen;
        summary = RestoreStickBackup::execute(restore);
        assert(summary.extrasNotConfirmed == 0 && summary.extrasRemoved == 1);
        assert(snapshot(other) == snapshot(f.source));
        std::cout << "case 2d (an exact restore asks again before it removes more than was confirmed) OK\n";
    }

    // ---- Pulled while the extras go (#631): what stayed on the stick is not counted ----
    for (const bool mountPointStays : {false, true}) {
        Fixture f("pulled-removing");
        assert(CloneStick::execute(f.options).status == CloneStickOutcome::Status::Cloned);
        const fs::path away = f.root / "target-pulled";
        for (const char *name : {"extra-1.txt", "extra-2.txt", "extra-3.txt"}) {
            writeFile(f.target / name, "not in the backup", 1'700'000'100);
        }
        RestoreOptions restore;
        restore.archivePath = f.archive;
        restore.targetRoot = f.target;
        restore.targetLabel = "SOURCE";
        restore.exact = true;
        int asked = 0;
        restoreBeforeRemovingExtraHookForTesting = [&](const fs::path &) {
            if (++asked == 2) {
                fs::rename(f.target, away);
                if (mountPointStays) {
                    fs::create_directories(f.target);
                }
            }
        };
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        restoreBeforeRemovingExtraHookForTesting = nullptr;
        assert(asked == 2 && "nothing more is removed");
        assert(summary.status == RestoreSummary::Status::Failed);
        assert(summary.driveRemoved);
        assert(summary.extrasRemoved == 1);
        int left = 0;
        for (const char *name : {"extra-1.txt", "extra-2.txt", "extra-3.txt"}) {
            left += fs::exists(away / name) ? 1 : 0;
        }
        assert(left == 2);
        assert(mountPointStays ? fs::is_empty(f.target) : !fs::exists(f.target));
        std::cout << "case 2e (pulled while the extras go: the run ends as a pull) OK\n";
    }

    // ---- A program opens a counted database while the restore runs (#631): it stays with its new log ----
    for (const std::string log : {"old.db-wal", "old.db-journal"}) {
        Fixture f("new_log");
        assert(CloneStick::execute(f.options).status == CloneStickOutcome::Status::Cloned);
        RestoreOptions restore;
        restore.archivePath = f.archive;
        restore.targetRoot = f.target;
        restore.targetLabel = "SOURCE";
        restore.exact = true;
        const fs::path old = f.target / "Old";
        writeFile(old / "old.db", "counted", 1'700'000'100);
        writeFile(old / "notes.txt", "counted", 1'700'000'100);
        restore.confirmedExtras = RestoreStickBackup::preview(restore).extrasSeen;
        bool opened = false;
        restore.onProgress = [&](const RestoreProgress &progress) {
            if (progress.phase == RestoreProgress::Phase::Writing && !std::exchange(opened, true)) {
                writeFile(old / log, "written while it ran", 1'700'000'400);
            }
        };
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        assert(opened && summary.status == RestoreSummary::Status::RestoredWithProblems);
        assert(readFile(old / "old.db") == "counted" && readFile(old / log) == "written while it ran");
        assert(!fs::exists(old / "notes.txt") && summary.extrasRemoved == 1);
        assert(std::count(summary.warnings.begin(), summary.warnings.end(),
                          "Old/old.db and Old/" + log + " were kept: a program wrote to them while the restore ran. "
                          "Remove both by hand if they should go") == 1);
        std::cout << "case (a database with a new log is kept whole) OK\n";
    }

    // ---- The same while a copy runs: it is called a copy ----
    for (const std::string changed : {"old.db-wal", "notes.txt"}) {
        Fixture f("new_log_copy");
        assert(CloneStick::execute(f.options).status == CloneStickOutcome::Status::Cloned);
        const fs::path old = f.target / "Old";
        writeFile(old / "old.db", "counted", 1'700'000'100);
        writeFile(old / "notes.txt", "counted", 1'700'000'100);
        f.options.exact = true;
        f.options.confirmedExtras = CloneStick::preview(f.options).extras;
        bool wrote = false;
        f.options.onProgress = [&](const CloneProgress &progress) {
            if (progress.stage == CloneProgress::Stage::Restore && progress.restore.phase == RestoreProgress::Phase::Writing
                && !std::exchange(wrote, true)) {
                writeFile(old / changed, "written while it ran", 1'700'000'400);
            }
        };
        const CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(wrote && readFile(old / changed) == "written while it ran");
        const std::string said = changed == "notes.txt"
            ? "Old/notes.txt was kept: it changed while the copy ran. Remove it by hand if it should go"
            : "Old/old.db and Old/old.db-wal were kept: a program wrote to them while the copy ran. Remove both by hand if "
              "they should go";
        assert(std::count(outcome.restore.warnings.begin(), outcome.restore.warnings.end(), said) == 1);
        std::cout << "case (what a copy keeps, it says as a copy) OK\n";
    }

    // ---- Two counted files whose names differ only in case (#631): both go, nothing is asked ----
    for (const bool clone : {false, true}) {
        Fixture f("case_twins");
        assert(CloneStick::execute(f.options).status == CloneStickOutcome::Status::Cloned);
        RestoreOptions restore;
        restore.archivePath = f.archive;
        restore.targetRoot = f.target;
        restore.targetLabel = "SOURCE";
        restore.exact = true;
        writeFile(f.target / "Set.txt", "one", 1'700'000'100);
        if (fs::exists(f.target / "set.txt")) {
            std::cout << "case (names that differ only in case) NOT CHECKED here: this disk keeps them as one\n";
            break;
        }
        writeFile(f.target / "set.txt", "the other", 1'700'000'300);
        if (clone) {
            f.options.exact = true;
            f.options.confirmedExtras = CloneStick::preview(f.options).extras;
            const CloneStickOutcome outcome = CloneStick::execute(f.options);
            assert(outcome.status == CloneStickOutcome::Status::Cloned && outcome.restore.extrasRemoved == 2);
        } else {
            restore.confirmedExtras = RestoreStickBackup::preview(restore).extrasSeen;
            const RestoreSummary summary = RestoreStickBackup::execute(restore);
            assert(summary.extrasNotConfirmed == 0 && summary.extrasRemoved == 2);
        }
        assert(snapshot(f.target) == snapshot(f.source));
        std::cout << "case (names that differ only in case are two counted files) OK\n";
    }

    // ---- Changed right after the list was compared (#631): it is not the file that was confirmed ----
    {
        Fixture f("changed_after_check");
        assert(CloneStick::execute(f.options).status == CloneStickOutcome::Status::Cloned);
        RestoreOptions restore;
        restore.archivePath = f.archive;
        restore.targetRoot = f.target;
        restore.targetLabel = "SOURCE";
        restore.exact = true;
        writeFile(f.target / "old.txt", "counted", 1'700'000'100);
        restore.confirmedExtras = RestoreStickBackup::preview(restore).extrasSeen;
        restoreAfterExtrasCheckHookForTesting = [&] {
            writeFile(f.target / "old.txt", "written since", 1'700'000'400);
        };
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        restoreAfterExtrasCheckHookForTesting = nullptr;
        assert(summary.status == RestoreSummary::Status::RestoredWithProblems && summary.extrasRemoved == 0);
        assert(readFile(f.target / "old.txt") == "written since");
        assert(summary.extraStamps.at("old.txt").mtimeUnix == 1'700'000'100 && "a run that carries on keeps it too");
        std::cout << "case (changed right after the check: kept) OK\n";
    }

    // ---- Cancel during the backup step: partial backup kept, target untouched ----
    {
        Fixture f("cancel");
        f.options.cancel = CancellationToken();
        f.options.onProgress = [&](const CloneProgress &p) {
            if (p.stage == CloneProgress::Stage::Backup && p.backup.phase == BackupProgress::Phase::Reading
                && p.backup.filesDone >= 1) {
                f.options.cancel.cancel();
            }
            assert(p.stage == CloneProgress::Stage::Backup);  // the restore step must never start
        };
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cancelled);
        assert(outcome.backupStatus == BackupOutcomeStatus::Cancelled);
        assert(!outcome.restoreStarted);
        assert(snapshot(f.target).empty());
        assert(fs::exists(f.archive));
        assert(RestoreStickBackup::describe(f.archive).status == BackupStatus::PartialCancelled);

        // A fresh run resumes and completes.
        f.options.cancel = CancellationToken::none();
        f.options.onProgress = {};
        outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(snapshot(f.target) == snapshot(f.source));
        std::cout << "case 3 (cancel during backup keeps the partial, rerun completes) OK\n";
    }

    // ---- DJ software appears during the backup step: no restore ----
    {
        Fixture f("conflict");
        f.options.backup.conflictingProcessProbe = [] { return true; };
        f.options.backup.probeInterval = std::chrono::milliseconds(0);
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::BackupIncomplete);
        assert(outcome.backupStatus == BackupOutcomeStatus::ConflictAborted);
        assert(!outcome.restoreStarted);
        assert(snapshot(f.target).empty());
        assert(outcome.message.find("not touched") != std::string::npos);
        std::cout << "case 4 (conflicting DJ software: backup incomplete, target untouched) OK\n";
    }

    // ---- Source and target are the same drive: refused before anything runs ----
    {
        Fixture f("same");
        f.options.targetRoot = f.source;
        assert(!CloneStick::preview(f.options).error.empty());
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Refused);
        assert(!fs::exists(f.archive));
        std::cout << "case 5 (source is target: refused) OK\n";
    }

    // ---- Another stick is where the target was once the backup step is over (#626) ----
    {
        Fixture f("exchanged");
        writeFile(f.target / "of-the-other.txt", "keep me", 1'700'000'100);
        f.options.exact = true;
        bool backupWasThere = false;
        f.options.targetRefusal = [&]() -> std::string {
            backupWasThere = fs::exists(f.archive);
            return "Another stick is there.";
        };
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Refused);
        assert(outcome.message == "Another stick is there.");
        assert(!outcome.restoreStarted && backupWasThere);
        assert(fs::exists(f.target / "of-the-other.txt") && !fs::exists(f.target / "Contents"));

        f.options.targetRefusal = [] { return std::string(); };
        outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        std::cout << "case 5b (another target after the backup step: not touched) OK\n";
    }

    // ---- And while the backup is opened and compared, or while it is written (#626) ----
    for (const int exchangedAt : {2, 3}) {
        Fixture f("exchanged-at-" + std::to_string(exchangedAt));
        writeFile(f.target / "not-in-the-source.txt", "keep me", 1'700'000'100);
        f.options.exact = true;
        int asked = 0;
        f.options.targetRefusal = [&]() -> std::string { return ++asked >= exchangedAt ? "Another stick is there." : ""; };
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(asked == exchangedAt);
        assert(fs::exists(f.target / "not-in-the-source.txt"));
        if (exchangedAt == 2) {
            assert(outcome.status == CloneStickOutcome::Status::Refused && !outcome.restoreStarted);
            assert(outcome.message == "Another stick is there." && !fs::exists(f.target / "Contents"));
        } else {
            assert(outcome.status == CloneStickOutcome::Status::RestoreFailed && outcome.restoreStarted);
            assert(outcome.restore.extrasRemoved == 0 && outcome.message.find("Nothing was removed") == 0);
        }
        f.options.targetRefusal = [] { return std::string(); };
        outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned && !fs::exists(f.target / "not-in-the-source.txt"));
        std::cout << "case 5c (another target at look " << exchangedAt << ": nothing is removed) OK\n";
    }

    // ---- Gone at one of the looks: that is said, and nothing counts as removed (#626) ----
    for (const int goneAt : {1, 2, 3}) {
        Fixture f("gone-at-" + std::to_string(goneAt));
        writeFile(f.target / "not-in-the-source.txt", "keep me", 1'700'000'100);
        f.options.exact = true;
        const fs::path away = f.root / "away";
        int asked = 0;
        f.options.targetRefusal = [&]() -> std::string {
            if (++asked < goneAt) {
                return "";
            }
            fs::rename(f.target, away);
            return "Not known which stick is there.";
        };
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(asked == goneAt);
        assert(!fs::exists(f.target) && fs::exists(away / "not-in-the-source.txt"));
        assert(fs::exists(away / "Contents") == (goneAt == 3));
        assert(outcome.restore.extrasRemoved == 0 && !outcome.restore.notTheTarget);
        assert(outcome.message.find("Reconnect it") != std::string::npos);
        assert(outcome.status == (goneAt == 1 ? CloneStickOutcome::Status::Refused : CloneStickOutcome::Status::RestoreFailed));
        assert(outcome.restoreStarted == (goneAt > 1));
        assert(outcome.restore.driveRemoved == (goneAt > 1) && outcome.restore.stickUntouched == (goneAt == 2));
        std::cout << "case 5d (the target gone at look " << goneAt << ": said, nothing counted as removed) OK\n";
    }

    // ---- The target does not answer at one of the looks (#637): said, and nothing is written or removed after it ----
    for (const bool stopped : {false, true}) {
        for (const int silentAt : {1, 2, 3}) {
            Fixture f("silent-at-" + std::to_string(silentAt) + (stopped ? "-stopped" : ""));
            writeFile(f.target / "not-in-the-source.txt", "keep me", 1'700'000'100);
            f.options.exact = true;
            f.options.targetLabel = "TARGET";
            // Held by value: the look that hangs outlives the copy.
            struct Looks
            {
                std::atomic<int> asked{0};
                std::atomic<bool> letGo{false};
                std::atomic<bool> over{false};
            };
            const auto looks = std::make_shared<Looks>();
            f.options.targetRefusal = [looks, silentAt, stopped, cancel = f.options.cancel]() mutable -> std::string {
                if (++looks->asked == silentAt) {
                    if (stopped) {
                        cancel.cancel();
                    }
                    seabass::tests::holdUntil("the look at the silent target", [&] { return looks->letGo.load(); });
                    looks->over = true;
                }
                return "";
            };
            // Stopped by the user, the limit has no part in it.
            driveAnswersWithinMs = stopped ? seabass::tests::HangLimitMs : 1000;
            CloneStickOutcome outcome = CloneStick::execute(f.options);
            assert(!looks->over && "the copy ended while the drive still hung");
            assert(looks->asked == silentAt);
            assert(fs::exists(f.target / "not-in-the-source.txt"));
            assert(fs::exists(f.target / "Contents") == (silentAt == 3));
            assert(outcome.restore.extrasRemoved == 0);
            if (stopped) {
                assert(outcome.status == CloneStickOutcome::Status::Cancelled);
            } else {
                assert(outcome.status == (silentAt == 3 ? CloneStickOutcome::Status::RestoreFailed : CloneStickOutcome::Status::Refused));
                assert(outcome.restoreStarted == (silentAt == 3));
                assert(outcome.message.find("USB stick TARGET doesn't answer.") == 0);
                assert(outcome.message.find("Try again in a moment. If it still doesn't answer and nothing is being copied to it, unplug it") != std::string::npos);
                assert(outcome.message.find(silentAt == 3 ? "Nothing was removed" : "Nothing was written") != std::string::npos);
            }
            looks->letGo = true;
            seabass::tests::holdUntil("the look that was left behind ends", [&] { return looks->over.load(); });
            std::cout << "case 5e (the target silent at look " << silentAt << (stopped ? ", stopped" : "") << ") OK\n";
        }
    }
    driveAnswersWithinMs = 30000;

    // ---- Target is not a directory: preview says so ----
    {
        Fixture f("notarget");
        f.options.targetRoot = f.root / "missing";
        assert(!CloneStick::preview(f.options).error.empty());
        std::cout << "case 6 (missing target: preview error) OK\n";
    }

    // ---- Onto a stick with another label: the player's cover links become stored covers ----
    //
    // A Denon player's import writes covers as links to /media/<label>/, so
    // a clone onto a stick called something else would show none of them
    // (WS_NEW, cloned from WHALESHARK: 1361 dead links, 186 covers shown).
    // Three links with their image on the stick are copied into the
    // Engine library; the one whose image is gone is renamed to the new
    // label, the one thing a player can still follow.
    {
        Fixture f("labelproof");
        const std::vector<std::int64_t> tracks = plantPlayerCoverLinks(f.source, "SOURCE", 4, 3);
        // Long ago, so a database written just now would tell.
        fs::last_write_time(f.source / "Engine Library" / "Database2" / "m.db",
                            seabass::infrastructure::stick_backup::fromUnixSeconds(1'700'000'300));
        f.options.targetLabel = "C";
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        if (outcome.status != CloneStickOutcome::Status::Cloned) {
            std::cerr << outcome.message << "\n";
            for (const std::string &warning : outcome.restore.warnings) {
                std::cerr << "  " << warning << "\n";
            }
        }
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.coversCopied == 3);
        assert(outcome.restore.coverLinksRenamed == 1);
        assert(outcome.restore.coverLinksLabel == "C");
        assert(coverLinksSentence(outcome.restore) == "3 covers copied into the Engine DJ library, 1 renamed to C.");
        for (int i = 0; i < 3; ++i) {
            assert(isStoredCoverFile(f.target, coverOf(f.target, tracks[i])) && "a stored cover, file present");
        }
        const CoverRow renamed = coverOf(f.target, tracks[3]);
        assert(renamed.hashType == SQLITE_BLOB);
        assert(renamed.hash == "image://fileart//media/C/PIONEER/Artwork/00001/cover3.jpg");
        // The database keeps the source's mtime: the stick list would
        // otherwise call the target the newer library and offer to copy
        // it back over the source.
        using seabass::infrastructure::stick_backup::toUnixSeconds;
        assert(toUnixSeconds(fs::last_write_time(f.target / "Engine Library" / "Database2" / "m.db"))
               == toUnixSeconds(fs::last_write_time(f.source / "Engine Library" / "Database2" / "m.db")));
        // The source and its backup are what they were.
        assert(coverOf(f.source, tracks[0]).hash == "image://fileart//media/SOURCE/PIONEER/Artwork/00001/cover0.jpg");

        // Run again: the target holds what the first run left, which the
        // run recorded, so nothing is written and there is nothing left
        // to make label-proof (clone_target_state_test has the rest).
        outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.filesWritten == 0);
        assert(outcome.restore.coversCopied == 0 && outcome.restore.coverLinksRenamed == 0);
        for (int i = 0; i < 3; ++i) {
            assert(isStoredCoverFile(f.target, coverOf(f.target, tracks[i])));
        }
        std::cout << "case 7 (another label: links become stored covers, the imageless one is renamed) OK\n";
    }

    // ---- Onto a stick with the same label, in another case: nothing is done ----
    {
        Fixture f("samelabel");
        const std::vector<std::int64_t> tracks = plantPlayerCoverLinks(f.source, "SOURCE", 2, 2);
        f.options.targetLabel = "source";
        CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.coverLinksLabel.empty());
        assert(coverLinksSentence(outcome.restore).empty());
        assert(snapshot(f.target) == snapshot(f.source) && "byte for byte the source");
        std::cout << "case 8 (same label: the library is copied as it is) OK\n";
    }

    // ---- The source's links name a third stick: they are left as they are (#641) ----
    //
    // rekordbox numbers its pictures per export. A link to ELSEWHERE names a
    // picture of ELSEWHERE's export; the one with that number on SOURCE may
    // be another song's. It is neither copied nor renamed to C, which would
    // make it look like C's own. Cover Art finds each song's cover.
    {
        Fixture f("thirdlabel");
        const std::vector<std::int64_t> tracks = plantPlayerCoverLinks(f.source, "ELSEWHERE", 4, 3);
        f.options.targetLabel = "C";
        const CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.status == CloneStickOutcome::Status::Cloned);
        assert(outcome.restore.coversCopied == 0);
        assert(outcome.restore.coverLinksRenamed == 0);
        for (int i = 0; i < 4; ++i) {
            assert(coverOf(f.target, tracks[i]).hash
                   == "image://fileart//media/ELSEWHERE/PIONEER/Artwork/00001/cover" + std::to_string(i) + ".jpg");
        }
        assert(outcome.restore.coverLinksUnknown == 4);
        assert(coverLinksSentence(outcome.restore)
               == "4 covers were left as before, because nothing on this drive says which picture belongs to the song. "
                  "Library Health > Cover Art looks for them in rekordbox's own list and in the songs themselves.");
        std::cout << "case 9 (links to a third stick's name are left as they are) OK\n";
    }

    // ---- Onto a stick without a label: the covers are copied, nothing can be renamed ----
    //
    // Nothing was done at all for a target without a label, so every
    // link went on naming the source. The images that are on the stick
    // are copied into the Engine DJ library as for any other target; the
    // link without an image has no name to be renamed to, stays as it
    // was, and the clone says so.
    {
        Fixture f("nolabel");
        const std::vector<std::int64_t> tracks = plantPlayerCoverLinks(f.source, "SOURCE", 4, 3);
        f.options.targetLabel.clear();
        const CloneStickOutcome outcome = CloneStick::execute(f.options);
        assert(outcome.restore.coversCopied == 3);
        assert(outcome.restore.coverLinksRenamed == 0);
        assert(outcome.restore.coverLinksLeft == 1);
        assert(outcome.restore.coverLinksLabel.empty());
        assert(coverLinksSentence(outcome.restore)
               == "3 covers copied into the Engine DJ library, 1 left naming another drive.");
        for (int i = 0; i < 3; ++i) {
            assert(isStoredCoverFile(f.target, coverOf(f.target, tracks[i])) && "a stored cover, file present");
        }
        assert(coverOf(f.target, tracks[3]).hash == "image://fileart//media/SOURCE/PIONEER/Artwork/00001/cover3.jpg");
        bool said = false;
        for (const std::string &warning : outcome.restore.warnings) {
            said = said || warning.find("no name") != std::string::npos;
        }
        assert(said && "the clone says a cover is left that a player will not show");
        assert(outcome.restore.status == seabass::application::RestoreSummary::Status::RestoredWithProblems);
        std::cout << "case 10 (a stick without a label: covers stored, the imageless link left and said) OK\n";
    }

    assert(toString(CloneStickOutcome::Status::Cloned) == "cloned");
    assert(toString(CloneStickOutcome::Status::BackupIncomplete) == "backup-incomplete");

    std::cout << "All clone_stick tests passed." << std::endl;
    return 0;
}
