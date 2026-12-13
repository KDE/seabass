// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Full Stick Backup and Clone after an update of the backup that did not
// finish: the backup is as good as before that update, and both say so
// (#255). "Cannot be recovered" is only for one that really is damaged.

#include <QCoreApplication>
#include <QThread>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_backup_controller.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using seabass::gui::pathToQString;
using seabass::gui::StickBackupController;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

// Every case runs, so a failure says which ones.
void expect(bool ok, const std::string &what, const std::string &got = {})
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << (ok || got.empty() ? "" : ", got: " + got) << std::endl;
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

bool has(const std::string &text, const char *part)
{
    return text.find(part) != std::string::npos;
}

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "stick_backup_interrupted_test";
    fs::path stick = root / "MYSTICK";
    fs::path backups = root / "Backups";
    fs::path archive = backups / "MYSTICK.zip";
    fs::path journal = BackupStick::journalPathFor(archive);
    std::unique_ptr<StickBackupController> page;
    int previews = 0;

    Fixture()
    {
        fs::remove_all(root);
        writeFile(stick / "Contents" / "a.mp3", std::string(200'000, 'a'));
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", std::string(4096, 'p'));
        StickBackupController::setStickReaderForTesting([](const QString &) {
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = "uuid-A";
            return info;
        });
    }
    ~Fixture()
    {
        page.reset();
        StickBackupController::setStickReaderForTesting({});
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    BackupStickOptions options() const
    {
        BackupStickOptions options;
        options.stickRoot = stick;
        options.archivePath = archive;
        options.stickIdentifier = "uuid-A";
        options.stickLabel = "MYSTICK";
        return options;
    }
    void backUpOnce(const std::string &name = {}) const
    {
        BackupStickOptions run = options();
        if (!name.empty()) {
            run.userName = name;
        }
        assert(BackupStick::execute(run).status == BackupOutcomeStatus::Complete);
    }
    void addMusic() const
    {
        for (const char *name : {"b.mp3", "c.mp3", "d.mp3"}) {
            writeFile(stick / "Contents" / name, std::string(300'000, name[0]));
        }
    }
    // A run stopped after its first files. Dropping what this returns is what
    // a crash leaves: the appended files and the journal.
    std::unique_ptr<PendingBackup> interrupt() const
    {
        BackupStickOptions run = options();
        run.onProgress = [cancel = run.cancel](const BackupProgress &progress) mutable {
            if (progress.phase == BackupProgress::Phase::Reading && progress.bytesDone > 350'000) {
                cancel.cancel();
            }
        };
        BackupStickOutcome outcome = BackupStick::execute(run);
        assert(outcome.status == BackupOutcomeStatus::Cancelled && outcome.pending);
        return std::move(outcome.pending);
    }
    void open()
    {
        page = std::make_unique<StickBackupController>();
        QObject::connect(page.get(), &StickBackupController::previewChanged, [this] { ++previews; });
        page->configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(backups));
        settle();
    }
    void settle()
    {
        const int before = previews;
        for (int i = 0; i < 6000; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents);
            QThread::msleep(10);
            if (previews > before && !page->previewing() && !page->busy()) {
                return;
            }
        }
        assert(false && "the controller never settled");
    }
    void addLongMusic() const
    {
        for (int i = 0; i < 24; ++i) {
            writeFile(stick / "Contents" / ("long" + std::to_string(i) + ".mp3"), std::string(2'000'000, char('a' + i)));
        }
    }
    // Leaves the Keep or Discard question open.
    // The cancel is made on the worker thread at the first bytes read: from
    // the page's queued progress it came after the end of a run fast enough
    // (hardware SHA-256) to finish 48 MB between two updates.
    void backUpAndCancel()
    {
        StickBackupController::setBackupProgressHookForTesting(
            [](const BackupProgress &progress, CancellationToken &cancel) {
                if (progress.phase == BackupProgress::Phase::Reading && progress.bytesDone > 0) {
                    cancel.cancel();
                }
            });
        page->backUp();
        settle();
        StickBackupController::setBackupProgressHookForTesting({});
        assert(page->pendingCancelDecision());
    }
    std::string pageError() const { return page->lastBackup().value("error").toString().toStdString(); }
    std::string clonePreviewError() const
    {
        fs::create_directories(root / "TARGET");
        CloneStickOptions clone;
        clone.backup = options();
        clone.targetRoot = root / "TARGET";
        return CloneStick::preview(clone).error;
    }
    // Restored, the backup is the stick.
    bool restoresTheStick() const
    {
        const fs::path target = root / "restored";
        fs::remove_all(target);
        fs::create_directories(target);
        RestoreOptions restore;
        restore.archivePath = archive;
        restore.targetRoot = target;
        if (RestoreStickBackup::execute(restore).status != RestoreSummary::Status::Restored) {
            return false;
        }
        for (const fs::directory_entry &entry : fs::recursive_directory_iterator(stick)) {
            if (entry.is_regular_file() && readFile(target / fs::relative(entry.path(), stick)) != readFile(entry.path())) {
                return false;
            }
        }
        return true;
    }
};

void afterAnInterruptedUpdate()
{
    Fixture f;
    f.backUpOnce();
    const auto settledSize = fs::file_size(f.archive);
    f.addMusic();
    f.interrupt().reset();
    assert(fs::file_size(f.journal) > 0 && fs::file_size(f.archive) > settledSize + 65'600);
    const std::string archiveBefore = readFile(f.archive);
    const std::string journalBefore = readFile(f.journal);

    f.open();
    expect(f.pageError().empty() && f.page->errorMessage().isEmpty(), "interrupted update: the page has no error", f.pageError());
    expect(f.page->lastBackup().value("exists").toBool() && f.page->sinceLastBackup().value("added").toInt() == 3
               && f.page->sinceLastBackup().value("removed").toInt() == 0
               && f.page->lastBackup().value("archiveBytes").toULongLong() == settledSize,
           "interrupted update: the page compares with the backup as it was before");
    expect(f.clonePreviewError().empty(), "interrupted update: a clone has no error", f.clonePreviewError());
    const VerifyOutcome verified = BackupStick::verify(f.archive);
    expect(verified.ok && verified.entriesChecked == 2, "interrupted update: Verify checks the backup as it was before",
           verified.error);
    expect(readFile(f.archive) == archiveBefore && readFile(f.journal) == journalBefore,
           "interrupted update: looking changes nothing");
    f.page->backUp();
    f.settle();
    expect(f.page->errorMessage().isEmpty() && f.pageError().empty() && f.restoresTheStick(),
           "interrupted update: Back Up Now finishes, and the backup restores the stick", f.page->errorMessage().toStdString());
}

void afterAnInterruptedFirstBackup()
{
    Fixture f;
    f.addMusic();
    f.interrupt().reset();
    f.open();
    expect(f.pageError().empty() && !f.page->lastBackup().value("exists").toBool(),
           "interrupted first backup: the page has no backup yet, and no error", f.pageError());
    f.page->backUp();
    f.settle();
    expect(f.restoresTheStick(), "interrupted first backup: Back Up Now finishes, and the backup restores the stick");
}

// The app closed with the Keep or Discard question open.
void closedWithTheQuestionOpen()
{
    Fixture f;
    f.backUpOnce();
    f.addLongMusic();
    f.open();
    f.backUpAndCancel();
    expect(f.page->errorMessage().isEmpty() && f.pageError().empty(), "the question open: the page has no error", f.pageError());
    f.page.reset();
    expect(fs::file_size(f.journal) > 0, "closed with the question open: the update is left for the next run");
    f.open();
    expect(f.pageError().empty() && f.page->lastBackup().value("exists").toBool(),
           "closed with the question open: the next visit has no error", f.pageError());
    f.page->backUp();
    f.settle();
    expect(f.restoresTheStick(), "closed with the question open: Back Up Now finishes, and the backup restores the stick");
}

void heldByAnotherTask()
{
    Fixture f;
    f.backUpOnce();
    f.addMusic();
    const std::unique_ptr<PendingBackup> other = f.interrupt();
    const std::string before = readFile(f.archive);
    f.open();
    const std::string inUse = "Something is writing to this backup right now (a backup, a restore or a compaction). "
                              "Open this page again once that has finished.";
    expect(f.pageError() == inUse && f.page->errorMessage().toStdString() == inUse, "held by another task: the page says that", f.pageError());
    expect(f.clonePreviewError() == inUse, "held by another task: a clone says that", f.clonePreviewError());
    expect(readFile(f.archive) == before, "held by another task: looking changes nothing");
    assert(other->keep().status == BackupOutcomeStatus::KeptPartial);
    f.open();
    expect(f.pageError().empty(), "held by another task: gone once that has finished", f.pageError());
}

// The page calls MYSTICK.zip after its name, GIG, but never while something
// writes to it: the lock would stay behind with the old name.
void notRenamedWhileHeld()
{
    const std::string busy = "Something is writing to this backup right now";
    {
        Fixture f;
        const fs::path named = f.backups / "GIG.zip";
        f.backUpOnce("GIG");
        f.addMusic();
        const std::unique_ptr<PendingBackup> other = f.interrupt();
        f.open();
        expect(fs::exists(f.archive) && !fs::exists(named), "held by another task: not renamed");
        f.page->backUp();
        f.settle();
        expect(f.page->errorMessage().toStdString().starts_with(busy), "held by another task, with a name: Back Up Now says that",
               f.page->errorMessage().toStdString());
        expect(other->keep().status == BackupOutcomeStatus::KeptPartial && BackupStick::verify(fs::exists(named) ? named : f.archive).ok,
               "held by another task, with a name: Keep there leaves a good backup");
        f.open();
        expect(fs::exists(named) && !fs::exists(f.archive), "held by another task: renamed once that has finished");
    }
    {
        Fixture f;
        const fs::path named = f.backups / "GIG.zip";
        f.backUpOnce("GIG");
        f.addLongMusic();
        // The name is taken until the page has looked.
        writeFile(named, "x");
        f.open();
        assert(fs::exists(f.archive));
        fs::remove(named);
        f.backUpAndCancel();
        expect(fs::exists(f.archive) && !fs::exists(named), "the question open: not renamed");
        f.page->keepPartial();
        f.settle();
        expect(BackupStick::verify(fs::exists(named) ? named : f.archive).ok && f.page->errorMessage().isEmpty(),
               "the question open, with a name: Keep leaves a good backup", f.page->errorMessage().toStdString());
        expect(fs::exists(named) && !fs::exists(f.archive), "the question open: renamed after Keep");
    }
}

// The archive is opened while a run still adds to it, and its journal is read
// when that run has finished.
void finishedWhileLooking()
{
    Fixture f;
    f.backUpOnce();
    f.addMusic();
    const std::unique_ptr<PendingBackup> other = f.interrupt();
    archiveOpenedForTesting = [&other] {
        if (!other->decided()) {
            other->keep();
        }
    };
    const BackupPreview preview = BackupStick::preview(f.options());
    archiveOpenedForTesting = {};
    assert(other->decided());
    expect(preview.error.empty() && preview.archiveExists, "finished while looking: no error", preview.error);
}

void reallyDamaged()
{
    Fixture f;
    f.backUpOnce();
    const auto settledSize = fs::file_size(f.archive);
    f.addMusic();
    f.interrupt().reset();
    const std::string interrupted = readFile(f.archive);

    writeFile(f.archive, std::string(settledSize, 'x') + interrupted.substr(settledSize));
    f.open();
    expect(has(f.pageError(), "unreadable") && !has(f.pageError(), "Delete it") && !has(f.pageError(), "cannot be recovered"),
           "damaged before an interrupted update as well: said, without advice to delete", f.pageError());

    fs::remove(f.journal);
    f.open();
    expect(has(f.pageError(), "unreadable") && has(f.pageError(), "Delete it") && has(f.pageError(), "cannot be recovered"),
           "damaged, and no journal: still said, with what helps", f.pageError());
    // Nor is a journal that was never finished a reason to hope.
    writeFile(f.journal, "SBJ1");
    f.open();
    expect(has(f.pageError(), "cannot be recovered"), "damaged, and half a journal: the same", f.pageError());
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path sandbox = seabass::testing::scratchRoot() / "stick_backup_interrupted_test_home";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    seabass::testing::sandboxSeabassHome(sandbox / "home");
    seabass::testing::sandboxSettings(sandbox / "config");
    QCoreApplication app(argc, argv);

    afterAnInterruptedUpdate();
    afterAnInterruptedFirstBackup();
    closedWithTheQuestionOpen();
    heldByAnotherTask();
    notRenamedWhileHeld();
    finishedWhileLooking();
    reallyDamaged();

    fs::remove_all(sandbox, ec);
    if (failures > 0) {
        return 1;
    }
    std::cout << "stick_backup_interrupted_test: ok\n";
    return 0;
}
