// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// StickJobs (#342): the window's full stick backups and restores outlive
// their page. A backup that runs when its page gives the controller back
// goes on, the page opened again gets the same one with what it said
// meanwhile, a controller with nothing left to show and no page is let
// go of, and a second backup or restore, of any stick, is refused with
// what runs and what to do next. Real controllers on folders in scratch,
// a backup held at its first read by the controller's progress hook, a
// restore at its first step by the restore controller's.

#include <QCoreApplication>
#include <QPointer>
#include <QSignalSpy>
#include <QThread>

#include <sqlite3.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "application/ports/removable_media_locator.hpp"
#include "application/prefetch_registry.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "gui/clone_stick_controller.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/dj_software_guard_controller.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/stick_write_costs.hpp"
#include "gui/qt_path.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "gui/stick_backup_controller.hpp"
#include "gui/stick_events.hpp"
#include "gui/stick_jobs.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_open_for_reading.hpp"
#include "infrastructure/engine/engine_pending_journals.hpp"
#include "infrastructure/local/app_data_directory.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/sqlite_pending_journal.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/system/rekordbox_process_detector.hpp"
#include "infrastructure/track_import/stick_import_marks.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
#include "wrong_checksum_backup.hpp"

using namespace seabass::application;
using seabass::gui::EditSessionRegistry;
using seabass::gui::pathToQString;
using seabass::gui::RestoreStickBackupController;
using seabass::gui::StickBackupController;
using seabass::gui::StickJobs;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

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

// Events, deferred deletes included, until `done`. The limit only ends a
// hang, which is a failure whether or not the caller looks at the answer:
// the last line said before it tells where.
template <typename Done>
bool spinUntil(Done done)
{
    QElapsedTimer waited;
    waited.start();
    while (waited.elapsed() < seabass::tests::HangLimitMs) {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        if (done()) {
            return true;
        }
        QThread::msleep(10);
    }
    expect(false, "a wait ends before its limit");
    return false;
}

void spinABit()
{
    for (int i = 0; i < 20; ++i) {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(5);
    }
}

// The backup's first read (or, with holdAfterFiles, its read once that
// many files are in) waits here until let go, or until cancelled.
std::atomic<bool> letGo{false};
std::atomic<bool> held{false};
std::atomic<std::size_t> holdAfterFiles{0};

void holdBackupsAtTheirFirstRead()
{
    letGo = false;
    held = false;
    holdAfterFiles = 0;
    StickBackupController::setBackupProgressHookForTesting([](const BackupProgress &progress, CancellationToken &cancel) {
        if (progress.phase != BackupProgress::Phase::Reading || progress.filesDone < holdAfterFiles) {
            return;
        }
        held = true;
        while (!letGo && !cancel.cancelled()) {
            QThread::msleep(5);
        }
    });
}

// The restore's first step waits here until let go, or until cancelled.
std::atomic<bool> letRestoreGo{false};
std::atomic<bool> restoreHeld{false};

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "stick_jobs_test";
    fs::path stickA = root / "STICKA";
    fs::path stickB = root / "STICKB";
    fs::path backups = root / "Backups";

    Fixture()
    {
        fs::remove_all(root);
        for (const fs::path &stick : {stickA, stickB}) {
            writeFile(stick / "Contents" / "a.mp3", std::string(300'000, 'a'));
            writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", std::string(4096, 'p'));
        }
        StickBackupController::setStickReaderForTesting([](const QString &stickRoot) {
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = stickRoot.endsWith(QStringLiteral("STICKA")) ? "uuid-A" : "uuid-B";
            return info;
        });
        holdBackupsAtTheirFirstRead();
        letRestoreGo = false;
        restoreHeld = false;
        RestoreStickBackupController::setRestoreProgressHookForTesting(
            [](const RestoreProgress &, CancellationToken &cancel) {
                restoreHeld = true;
                while (!letRestoreGo && !cancel.cancelled()) {
                    QThread::msleep(5);
                }
            });
    }
    ~Fixture()
    {
        letGo = true;
        letRestoreGo = true;
        StickBackupController::setBackupProgressHookForTesting({});
        RestoreStickBackupController::setRestoreProgressHookForTesting({});
        StickBackupController::setStickReaderForTesting({});
        seabass::gui::CloneStickController::setStickReaderForTesting({});
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    QString pioneer(const fs::path &stick) const { return pathToQString(stick / "PIONEER"); }

    // What a page does on load: its controller, configured, with the
    // preview back.
    StickBackupController *open(const fs::path &stick, const char *label) const
    {
        auto *controller = qobject_cast<StickBackupController *>(StickJobs::instance()->openBackup(pioneer(stick), {}));
        if (controller && !controller->busy()) {
            int previews = 0;
            const auto connection =
                QObject::connect(controller, &StickBackupController::previewChanged, [&previews] { ++previews; });
            controller->configure(QString::fromLatin1(label), pioneer(stick), QString(), pathToQString(backups));
            spinUntil([&] { return previews > 0 && !controller->previewing(); });
            QObject::disconnect(connection);
        }
        return controller;
    }
};

void aRunningBackupOutlivesItsPage()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    QPointer<StickBackupController> controller(page);
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs and is held at its first read");
    expect(spinUntil([jobs] { return jobs->running(); }), "StickJobs says a job runs");

    // The page goes: the controller does not, and the run goes on.
    jobs->close(page);
    spinABit();
    expect(!controller.isNull() && controller->backingUp(), "the page gone, the backup still runs on its controller");
    expect(jobs->countForTesting() == 1 && jobs->jobs().size() == 1 && jobs->running(), "and StickJobs keeps it");

    // Opened again on the same stick: the same controller, live.
    auto *again = qobject_cast<StickBackupController *>(jobs->openBackup(f.pioneer(f.stickA), {}));
    expect(again == controller.data(), "the page opened again gets the same live controller");
    expect(again && again->backingUp(), "still backing up");
    jobs->close(again);

    // It ends with no page: kept, with what it said, until a page saw it.
    letGo = true;
    expect(spinUntil([&] { return controller && !controller->busy() && !jobs->running(); }), "the backup ends");
    spinABit();
    expect(!controller.isNull() && jobs->countForTesting() == 1, "an outcome no page saw keeps the controller");
    auto *seeing = jobs->openBackup(f.pioneer(f.stickA), {});
    expect(seeing == controller.data(), "the page opened then gets that controller");
    const QVariantList unseen = jobs->takeUnseen(seeing);
    const QString said = unseen.isEmpty() ? QString() : unseen.front().toMap().value("message").toString();
    expect(unseen.size() == 1 && unseen.front().toMap().value("kind").toString() == QStringLiteral("feedback")
               && !said.isEmpty(),
           "and what the backup said meanwhile", said.toStdString());
    jobs->close(seeing);
    expect(spinUntil([&] { return controller.isNull(); }) && jobs->countForTesting() == 0,
           "seen, idle and with no page: let go of");
}

// The bar's model (step 4): a job's item gets how the run ended only while
// no page has it; a result the bar showed is not given to the page again
// (takeUnseen), and Close lets the job go. A page that has it says it
// itself, so the bar gets nothing.
seabass::gui::StickJobItem *itemOf(StickJobs *jobs, QObject *controller)
{
    for (const QVariant &value : jobs->items()) {
        auto *item = qobject_cast<seabass::gui::StickJobItem *>(value.value<QObject *>());
        if (item && item->controller() == controller) {
            return item;
        }
    }
    return nullptr;
}

void theBarGetsTheResultAPageDidNotSee()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    QPointer<StickBackupController> controller(page);
    spinABit();
    seabass::gui::StickJobItem *item = itemOf(jobs, page);
    expect(item != nullptr && item->kind() == QStringLiteral("backup") && item->hasPage()
               && item->stickName() == QStringLiteral("STICKA") && item->rekordboxPath() == f.pioneer(f.stickA),
           "the job has its item, with its page, its stick and the paths to open it again");

    // With its page: the page says it, the bar gets nothing.
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs");
    letGo = true;
    expect(spinUntil([&] { return !controller->busy() && !jobs->running(); }), "and ends with its page");
    spinABit();
    expect(item && item->result().isEmpty(), "a page had it: no result for the bar");
    if (!item) {
        return;
    }

    // Without: the bar gets it, and the job stays for it. Something new on
    // the stick, so the update has a file to read (and be held at).
    holdBackupsAtTheirFirstRead();
    writeFile(f.stickA / "Contents" / "b.mp3", std::string(300'000, 'b'));
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the next backup runs");
    jobs->close(page);
    spinABit();
    expect(!item->hasPage(), "its page gone");
    letGo = true;
    expect(spinUntil([&] { return controller && !controller->busy() && !jobs->running(); }), "it ends with no page");
    spinABit();
    expect(item->result().value(QStringLiteral("kind")).toString() == QStringLiteral("done")
               && !item->result().value(QStringLiteral("message")).toString().isEmpty(),
           "the bar gets how it ended", item->result().value(QStringLiteral("kind")).toString().toStdString());

    // Shown on the bar: the page opened later does not say it again.
    item->resultShown();
    spinABit();
    expect(!controller.isNull(), "kept while its line shows");
    auto *seeing = jobs->openBackup(f.pioneer(f.stickA), {});
    expect(seeing == controller.data() && jobs->takeUnseen(seeing).isEmpty(), "said on the bar: not said by the page");
    expect(item->result().isEmpty(), "and off the bar once its page has it");
    jobs->close(seeing);
    expect(spinUntil([&] { return controller.isNull(); }), "then let go of");

    // Close lets go of a job whose line is all it has left.
    holdBackupsAtTheirFirstRead();
    writeFile(f.stickA / "Contents" / "c.mp3", std::string(300'000, 'c'));
    page = f.open(f.stickA, "STICKA");
    controller = page;
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "a third backup runs");
    jobs->close(page);
    letGo = true;
    expect(spinUntil([&] { return controller && !controller->busy() && !jobs->running(); }), "it ends with no page");
    spinABit();
    item = itemOf(jobs, page);
    expect(item && !item->result().isEmpty(), "its line");
    if (item) {
        item->dismiss();
    }
    expect(spinUntil([&] { return controller.isNull(); }) && jobs->countForTesting() == 0, "Close: let go of");
}

void anIdleControllerGoesWithItsPage()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    QPointer<StickBackupController> backup(f.open(f.stickB, "STICKB"));
    QPointer<QObject> restore(jobs->openRestore(pathToQString(f.backups)));
    QPointer<QObject> secondRestore(jobs->openRestore(pathToQString(f.backups)));
    expect(!backup.isNull() && !restore.isNull() && jobs->countForTesting() == 3, "each page has its controller");
    expect(restore != secondRestore, "an idle restore controller is a page's own");
    expect(qobject_cast<RestoreStickBackupController *>(restore.data())->defaultBackupDirectory()
               == pathToQString(f.backups),
           "a restore controller gets the backup folder");
    expect(!jobs->running(), "nothing runs");
    jobs->close(backup);
    jobs->close(restore);
    jobs->close(secondRestore);
    expect(spinUntil([&] { return backup.isNull() && restore.isNull() && secondRestore.isNull(); })
               && jobs->countForTesting() == 0,
           "idle, their pages gone: let go of");
}

// Verify found a backup damaged with its page away, and the page asks when
// it is opened again (#649). By then it points at the stick's usual backup:
// yes deletes the one that was verified, only while it is still that file,
// and the question comes up only for the stick it was asked for.
void aVerifyQuestionKeepsItsBackupAndItsStick()
{
    Fixture f;
    letGo = true;
    StickJobs *jobs = StickJobs::instance();
    // The stick at the place, for every page opened from here on.
    QString idThere = QStringLiteral("uuid-A");
    bool certain = true;
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [&idThere, &certain](const QString &) -> EditSessionRegistry::ProbedIdentity {
            return {certain ? idThere : QString(), certain};
        });
    const fs::path usual = f.backups / "STICKA.zip";
    const fs::path gig = f.backups / "Before the gig.zip";
    const QString gigName = QStringLiteral("Before the gig");
    const auto settled = [](StickBackupController *c) {
        spinUntil([c] { return !c->busy() && !c->previewing(); });
    };
    const auto makeGig = [&](StickBackupController *c) {
        c->setBackupName(gigName);
        settled(c);
        c->backUp();
        settled(c);
        expect(fs::exists(gig) && seabass::testing::breakOneChecksum(gig), "a second backup, damaged",
               c->errorMessage().toStdString());
    };
    const auto verifyAndLeave = [&](StickBackupController *c) {
        c->verify();
        jobs->close(c);
        settled(c);
        spinABit();
    };
    const auto ofKind = [](const QVariantList &list, const QString &kind) {
        for (const QVariant &value : list) {
            const QVariantMap item = value.toMap();
            if (item.value(QStringLiteral("kind")).toString() == kind
                && item.value(QStringLiteral("message")).toString().contains(QStringLiteral("Before the gig.zip"))) {
                return item;
            }
        }
        return QVariantMap();
    };
    const QString asks = QStringLiteral("verifyFailed");

    StickBackupController *page = f.open(f.stickA, "STICKA");
    page->backUp();
    settled(page);
    expect(fs::exists(usual), "the usual backup");
    makeGig(page);
    verifyAndLeave(page);

    // Another stick at the place: not asked there, and kept for its own.
    idThere = QStringLiteral("uuid-other");
    page = f.open(f.stickA, "OTHER");
    expect(ofKind(jobs->takeUnseen(page), asks).isEmpty(), "another stick's page does not ask it");
    jobs->close(page);
    spinABit();

    // Its own stick: asked, about the file that was verified.
    idThere = QStringLiteral("uuid-A");
    page = f.open(f.stickA, "STICKA");
    const QVariantMap question = ofKind(jobs->takeUnseen(page), asks);
    QVariantMap backup = question.value(QStringLiteral("backup")).toMap();
    expect(page->archivePath().endsWith(QStringLiteral("STICKA.zip")), "the page is back on the usual backup",
           page->archivePath().toStdString());
    expect(backup.value(QStringLiteral("path")).toString().endsWith(QStringLiteral("Before the gig.zip")),
           "its own stick's page asks, naming the backup that was verified");
    page->deleteBackup(backup.value(QStringLiteral("path")).toString(), backup.value(QStringLiteral("stamp")).toString());
    expect(!fs::exists(gig) && fs::exists(usual), "yes deletes that one, and the usual one stays",
           page->errorMessage().toStdString());
    settled(page);

    // Nobody can tell the sticks apart: told, not asked.
    makeGig(page);
    verifyAndLeave(page);
    certain = false;
    page = f.open(f.stickA, "STICKA");
    const QVariantList told = jobs->takeUnseen(page);
    expect(ofKind(told, asks).isEmpty(), "with no certain stick it is no question");
    expect(ofKind(told, QStringLiteral("feedback")).value(QStringLiteral("message")).toString().contains(
               QStringLiteral("open Manage Backups")),
           "but said, with where to delete it");
    certain = true;

    // Asked on the page that is open; and from another stick's page, that
    // typed the name, no delete is offered.
    StickBackupController *other = f.open(f.stickB, "STICKB");
    for (StickBackupController *asking : {page, other}) {
        backup.clear();
        const auto heard = QObject::connect(asking, &StickBackupController::verifyFailed, asking,
                                            [&backup](const QString &, const QVariantMap &verified) { backup = verified; });
        asking->setBackupName(gigName);
        asking->verify();
        settled(asking);
        QObject::disconnect(heard);
        const QString refusal = backup.value(QStringLiteral("deleteRefusal")).toString();
        expect(backup.value(QStringLiteral("path")).toString().endsWith(QStringLiteral("Before the gig.zip")),
               "the name just typed is the backup verified");
        expect(asking == page ? refusal.isEmpty() : refusal.contains(QStringLiteral("another stick, \"STICKA\"")),
               "deleted only from its own stick's page", refusal.toStdString());
    }
    jobs->takeUnseen(other);
    jobs->close(other);

    // Written since: no longer the file that was verified.
    std::ofstream(gig, std::ios::binary | std::ios::app) << "a newer backup";
    page->deleteBackup(backup.value(QStringLiteral("path")).toString(), backup.value(QStringLiteral("stamp")).toString());
    expect(fs::exists(gig) && page->errorMessage().contains(QStringLiteral("\"Before the gig.zip\" was not deleted"))
               && page->errorMessage().contains(QStringLiteral("choose \"Before the gig\" again under Name")),
           "a file written since is not deleted, and it says why", page->errorMessage().toStdString());
    settled(page);
    jobs->takeUnseen(page);
    jobs->close(page);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    EditSessionRegistry::setStickIdentityProbeForTesting({});
}

// Ordinary damage in a backup (#654): Verify says so, with the files, and
// what to do. It may have been a bad read, so no delete is offered.
void verifySaysWhatToDoAboutOrdinaryDamage()
{
    Fixture f;
    letGo = true;
    for (const char *name : {"b.mp3", "c.mp3", "d.mp3"}) {
        writeFile(f.stickA / "Contents" / name, std::string(200'000, name[0]));
    }
    StickJobs *jobs = StickJobs::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    const fs::path archive = f.backups / "STICKA.zip";
    int asked = 0;
    QObject::connect(page, &StickBackupController::verifyFailed, page, [&asked] { ++asked; });
    const auto settled = [page] { spinUntil([page] { return !page->busy() && !page->previewing(); }); };
    page->backUp();
    settled();
    // A folder's entry, whose name ends in "/", is named too.
    expect(seabass::testing::flipAByteOf(archive, "Contents/"), "a folder's entry is damaged");
    page->verify();
    settled();
    expect(page->errorMessage().contains(QStringLiteral("1 folder in it is not as it was written (Contents). Run")),
           "a damaged folder's entry is named", page->errorMessage().toStdString());
    // The preview after it fails on the same entry. It covers nothing that
    // was said, a refusal neither, and says it itself when nothing was.
    const auto previewsOwn = [page] {
        return page->errorMessage().startsWith(QStringLiteral("Could not read the stick or its backup: "));
    };
    page->deleteBackup(pathToQString(archive), QStringLiteral("another stamp"));
    settled();
    expect(fs::exists(archive) && page->errorMessage().contains(QStringLiteral("\"STICKA.zip\" was not deleted")),
           "a refusal stays when the preview after it fails", page->errorMessage().toStdString());
    page->setBackupName(QStringLiteral("Another Name"));
    settled();
    expect(page->errorMessage().isEmpty(), "another name: what was said of the backup before it is gone",
           page->errorMessage().toStdString());
    page->setBackupName(QStringLiteral("STICKA"));
    settled();
    expect(previewsOwn(), "with nothing said, the preview says it", page->errorMessage().toStdString());
    page->verify();
    settled();
    const QString advice = page->errorMessage();
    expect(advice.contains(QStringLiteral("(Contents). Run")), "Verify Backup says more, and that stays", advice.toStdString());
    page->refresh();
    settled();
    expect(page->errorMessage() == advice, "also when the page looks again", page->errorMessage().toStdString());
    page->configure(QStringLiteral("STICKB"), f.pioneer(f.stickB), QString(), pathToQString(f.backups));
    settled();
    expect(page->errorMessage().isEmpty(), "another stick: gone", page->errorMessage().toStdString());
    page->configure(QStringLiteral("STICKA"), f.pioneer(f.stickA), QString(), pathToQString(f.backups));
    settled();
    expect(previewsOwn(), "back on the first: the preview's own", page->errorMessage().toStdString());
    expect(seabass::testing::flipAByteOf(archive, "Contents/"), "and mended again");
    page->refresh();
    settled();
    expect(page->errorMessage().isEmpty(), "read well again: the preview's own message goes", page->errorMessage().toStdString());
    // The backup's own entries are no files of the person's.
    const std::string own(seabass::infrastructure::stick_backup::ManifestEntryName);
    const QString path = pathToQString(archive);
    const QString list = StickBackupController::damagedBackupMessage(path, {own});
    expect(list.contains(QStringLiteral("is damaged: the backup's own list is not as it was written. Run")),
           "the manifest is the backup's own list", list.toStdString());
    const QString both = StickBackupController::damagedBackupMessage(
        path, {"Contents/a.mp3", std::string(seabass::infrastructure::stick_backup::SalvageLogEntryName), "Contents/"});
    expect(both.contains(QStringLiteral("2 files and folders in it are not as they were written (a.mp3, Contents), nor is "
                                        "the backup's own list. Run")),
           "and is told beside the files", both.toStdString());

    expect(seabass::testing::flipAByteOf(archive, "Contents/b.mp3"), "one file in the backup is damaged");
    page->verify();
    settled();
    const QString one = page->errorMessage();
    expect(one.contains(QStringLiteral("\"STICKA.zip\" is damaged: 1 file in it is not as it was written (b.mp3)."))
               && one.contains(QStringLiteral("Run Verify Backup again")) && one.contains(QStringLiteral("Manage Backups")),
           "it says which file, and what to do", one.toStdString());

    for (const char *name : {"Contents/a.mp3", "Contents/c.mp3", "Contents/d.mp3"}) {
        expect(seabass::testing::flipAByteOf(archive, name), "another file is damaged");
    }
    page->verify();
    settled();
    const QString four = page->errorMessage();
    expect(four.contains(QStringLiteral("4 files in it are not as they were written (")) && four.contains(QStringLiteral(" and 1 more).")),
           "of many files it names the first few", four.toStdString());
    expect(asked == 0 && fs::exists(archive), "no delete is offered");
    // The preview reads well, and never took back what Verify Backup said.
    page->refresh();
    settled();
    expect(page->errorMessage() == four, "a preview that reads well leaves it", page->errorMessage().toStdString());
    page->backUp();
    settled();
    expect(page->errorMessage().isEmpty(), "after the next backup it is gone",
           page->errorMessage().toStdString());
    jobs->takeUnseen(page);
    jobs->close(page);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
}

// #232 S6 review: a backup that waits to run again after a pull keeps that
// only while its page is open. Closed, nothing runs by itself later, and the
// user is told so instead of the job going quietly.
const QString closedPageTold = QStringLiteral("With its page closed, the backup of USB Stick STICKA does not run again by "
                                              "itself: open Full Stick Backup to start it again.");

// The rerun of a run that just ended, its stick pulled and waited for.
void waitForAPulledStick(seabass::gui::PulledTaskRerun &rerun)
{
    rerun.begin(QStringLiteral("The backup of USB Stick STICKA"), {});
    rerun.end(true);
    rerun.watchForTesting().arm(QStringLiteral("/media/STICKA"), QStringLiteral("strong"), QStringLiteral("library"),
                                QString(), QString());
}

void aClosedBackupPageDropsItsRerun()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    QPointer<StickBackupController> backup(f.open(f.stickA, "STICKA"));
    // A run just ended and its stick was pulled: it waits for the stick.
    waitForAPulledStick(backup->rerunForTesting());
    spinABit();
    expect(backup && backup->rerunPending(), "page open: the run waits for its stick");
    jobs->close(backup);
    spinABit();
    expect(backup && !backup->rerunPending(), "page closed: nothing is left to run again");
    // Said on the bar, where the user is: the page had nothing open to say
    // it on (its result, if any, was shown on the page).
    seabass::gui::StickJobItem *item = backup ? itemOf(jobs, backup) : nullptr;
    const QVariantMap row = item ? item->result() : QVariantMap();
    expect(row.value(QStringLiteral("kind")).toString() == QStringLiteral("notRerun")
               && row.value(QStringLiteral("message")).toString() == closedPageTold,
           "the bar's row says it will not run again by itself", row.value(QStringLiteral("message")).toString().toStdString());
    const QVariantList unseen = backup ? jobs->takeUnseen(backup) : QVariantList();
    const QString message = unseen.isEmpty() ? QString() : unseen.first().toMap().value(QStringLiteral("message")).toString();
    expect(unseen.size() == 1 && message == closedPageTold, "and the page says it when opened again", message.toStdString());
    expect(jobs->countForTesting() == 1, "the row keeps the job");
    if (item) {
        item->dismiss();
    }
    expect(spinUntil([&] { return backup.isNull(); }) && jobs->countForTesting() == 0, "Closed, the job goes");
}

// #232 S6b: a restore cut off by a pull offers Carry On only on its page.
// Closed, nothing waits, and the bar says how to restore it again.
void aClosedRestorePageDropsItsRerun()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    QPointer<RestoreStickBackupController> restore(
        qobject_cast<RestoreStickBackupController *>(jobs->openRestore(pathToQString(f.backups))));
    seabass::gui::PulledTaskRerun &rerun = restore->rerunForTesting();
    rerun.begin(QStringLiteral("The restore onto STICKB"), {});
    rerun.end(false, true, false);
    rerun.watchForTesting().arm(QStringLiteral("/media/STICKB"), QStringLiteral("strong"), QString(), QString(), QString());
    spinABit();
    expect(restore && restore->rerunPending(), "page open: the restore waits for its stick");
    jobs->close(restore);
    spinABit();
    expect(restore && !restore->rerunPending(), "page closed: nothing is left to carry on");
    seabass::gui::StickJobItem *item = restore ? itemOf(jobs, restore) : nullptr;
    const QVariantMap row = item ? item->result() : QVariantMap();
    const QString told = row.value(QStringLiteral("message")).toString();
    expect(row.value(QStringLiteral("kind")).toString() == QStringLiteral("notRerun")
               && told.startsWith(QStringLiteral("With its page closed, the restore onto"))
               && told.contains(QStringLiteral("open Restore a Stick Backup to restore it again")),
           "the bar's row says it is not carried on and how to restore again", told.toStdString());
    if (item) {
        item->dismiss();
    }
    expect(spinUntil([&] { return restore.isNull(); }) && jobs->countForTesting() == 0, "Closed, the job goes");
}

// A write that failed on a stick that was not pulled: the run listened a
// moment for a late pull that never came. The bar keeps how it ended.
void aClosedBackupPageKeepsAPlainFailure()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    QPointer<StickBackupController> backup(f.open(f.stickA, "STICKA"));
    seabass::gui::PulledTaskRerun &rerun = backup->rerunForTesting();
    rerun.setSettleMsForTesting(60'000);
    rerun.begin(QStringLiteral("The backup of USB Stick STICKA"), {});
    rerun.end(false);
    spinABit();
    expect(backup && backup->rerunPending(), "page open: the run listens a moment for a late pull");
    const QString failed = QStringLiteral("The backup could not be written, so it was not changed: Input/output error");
    jobs->close(backup);
    // How the run ended, said while no page has it.
    emit backup->outcome(QStringLiteral("failed"), failed, 0);
    spinABit();
    expect(backup && !backup->rerunPending(), "page closed: nothing is left to run again");
    seabass::gui::StickJobItem *item = backup ? itemOf(jobs, backup) : nullptr;
    const QVariantMap row = item ? item->result() : QVariantMap();
    expect(row.value(QStringLiteral("kind")).toString() == QStringLiteral("failed")
               && row.value(QStringLiteral("message")).toString() == failed,
           "the bar still says it failed and why, and nothing about running again",
           row.value(QStringLiteral("message")).toString().toStdString());
    expect(jobs->countForTesting() == 1, "the row keeps the job");
    if (item) {
        item->dismiss();
    }
    expect(spinUntil([&] { return backup.isNull(); }) && jobs->countForTesting() == 0, "Closed, the job goes");
}

// A pull, and the bar already shows how the run ended: that stays, and the
// sentence comes after it.
void aClosedBackupPageAddsToAShownResult()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    QPointer<StickBackupController> backup(f.open(f.stickA, "STICKA"));
    waitForAPulledStick(backup->rerunForTesting());
    spinABit();
    const QString failed = QStringLiteral("The backup could not be written, so it was not changed: Input/output error");
    jobs->close(backup);
    emit backup->outcome(QStringLiteral("failed"), failed, 0);
    spinABit();
    expect(backup && !backup->rerunPending(), "page closed: nothing is left to run again");
    seabass::gui::StickJobItem *item = backup ? itemOf(jobs, backup) : nullptr;
    const QVariantMap row = item ? item->result() : QVariantMap();
    expect(row.value(QStringLiteral("kind")).toString() == QStringLiteral("failed")
               && row.value(QStringLiteral("message")).toString() == failed + QLatin1Char(' ') + closedPageTold,
           "the result and its reason stay, the sentence follows", row.value(QStringLiteral("message")).toString().toStdString());
    if (item) {
        item->dismiss();
    }
    expect(spinUntil([&] { return backup.isNull(); }) && jobs->countForTesting() == 0, "Closed, the job goes");
}

void aSecondJobIsRefused()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    StickBackupController *first = f.open(f.stickA, "STICKA");
    StickBackupController *second = f.open(f.stickB, "STICKB");
    expect(jobs->startRefusal().isEmpty(), "nothing runs: a backup may start");
    first->backUp();
    expect(spinUntil([] { return held.load(); }), "the first backup runs");
    spinABit();
    const QString sentence = QStringLiteral(
        "Not started: Seabass is backing up STICKA right now. One backup or restore runs at a time. Start this one "
        "when that one is done.");
    expect(jobs->startRefusal() == sentence, "the page's reason names the backup and what to do",
           jobs->startRefusal().toStdString());

    // Pressed all the same (another path than the page's button): refused
    // in code, with the same sentence, and the window shows it.
    QSignalSpy refused(registry, &EditSessionRegistry::directWriteRefused);
    second->backUp();
    spinABit();
    expect(!second->busy(), "the second backup does not start");
    expect(refused.count() == 1 && refused.front().at(1).toString() == sentence
               && refused.front().at(2).toString() == QStringLiteral("oneAtATime"),
           "refused with the sentence", refused.isEmpty() ? std::string() : refused.front().at(1).toString().toStdString());
    expect(!seabass::infrastructure::StickJobGate::instance().holds(f.stickB), "and stick B is not held");

    // A restore is refused as well, at the hold every restore takes.
    seabass::gui::DirectWriteHold restore;
    const auto restoreRefused = restore.acquire({QString()}, QString(), {}, {}, {},
                                                seabass::gui::DirectWriteHold::Kind::Exclusive, {},
                                                QStringLiteral("restore"), pathToQString(f.stickB));
    expect(restoreRefused.has_value() && restoreRefused->message == sentence, "a restore is refused too");

    // Cancelled, the first one ends (asking keep or discard); then one may start.
    first->cancel();
    expect(spinUntil([&] { return !first->busy(); }), "the first backup stops");
    if (first->pendingCancelDecision()) {
        first->discardPartial();
        spinUntil([&] { return !first->busy(); });
    }
    expect(jobs->startRefusal().isEmpty(), "done: another may start");
    jobs->close(first);
    jobs->close(second);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
}

// Stop and close: every run stops, and a backup so cancelled keeps what it
// copied without asking keep or discard.
void stopAllKeepsWhatWasCopied()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    holdAfterFiles = 1;  // one file copied: there is something to keep
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs");
    jobs->close(page);
    QPointer<StickBackupController> controller(page);
    jobs->stopAll();
    expect(spinUntil([&] { return !jobs->running(); }), "Stop and close: it stops");
    expect(!controller.isNull() && !controller->pendingCancelDecision(), "with no keep or discard left to ask");
    expect(controller && controller->statusMessage() == QStringLiteral("Kept. The next backup continues from here."),
           "kept, not discarded", controller ? controller->statusMessage().toStdString() : std::string());
    expect(jobs->closeNotice().isEmpty(), "and nothing to say on the way out");
    const fs::path archive = f.backups / "STICKA.zip";
    expect(fs::exists(archive), "and the copied part is kept as the backup");
    spinUntil([jobs] { return jobs->countForTesting() == 0 || !jobs->running(); });
    // What it said is kept for a page; take it so the controller goes.
    if (controller) {
        auto *seeing = jobs->openBackup(f.pioneer(f.stickA), {});
        jobs->takeUnseen(seeing);
        jobs->close(seeing);
    }
    expect(spinUntil([&] { return controller.isNull(); }), "and then let go of");
}

// Stop and close with the keep refused (another task of the window holds
// the library for a write): the job no longer holds the window, the copied
// part is left to the archive's journal recovery, and one line says so.
void aRefusedKeepStillLetsTheWindowClose()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    QPointer<StickBackupController> controller(page);
    holdAfterFiles = 1;
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs");
    jobs->close(page);
    // Cancelled on its page, the question left open.
    page->cancel();
    expect(spinUntil([&] { return controller && !controller->busy() && controller->pendingCancelDecision(); }),
           "cancelled: keep or discard is asked");
    const QString libraryId = registry->libraryIdForPath(pathToQString(f.stickA));
    expect(!libraryId.isEmpty(), "the stick has a library id");
    seabass::gui::DirectWriteHold other;
    expect(!other.acquire({libraryId}, QStringLiteral("STICKA"), {}).has_value(), "another task holds it for a write");
    jobs->stopAll();
    expect(spinUntil([&] { return !jobs->running(); }), "the refused keep holds the window no longer");
    expect(controller && controller->pendingCancelDecision(), "nothing decided: left to journal recovery");
    expect(jobs->closeNotice() == QStringLiteral(
               "The backup of STICKA stopped, but what it copied this time could not be kept now: another Seabass "
               "task is writing to the stick. Seabass drops that part the next time it opens this backup; back up "
               "again then."),
           "and the window has one line saying the refusal's reason", jobs->closeNotice().toStdString());

    // The close is refused after all (that other write still runs): the
    // window stays. Once the write is done, Stop and close again asks the
    // keep again, rather than closing at once and dropping the copied part.
    other.release();
    jobs->stopAll();
    expect(spinUntil([&] { return controller && !controller->busy() && !controller->pendingCancelDecision(); })
               && controller->statusMessage() == QStringLiteral("Kept. The next backup continues from here."),
           "Stop and close again keeps what was copied",
           controller ? controller->statusMessage().toStdString() : std::string());
    expect(spinUntil([&] { return !jobs->running(); }) && jobs->closeNotice().isEmpty(), "and nothing to say");
    if (controller) {
        auto *seeing = jobs->openBackup(f.pioneer(f.stickA), {});
        jobs->takeUnseen(seeing);
        jobs->close(seeing);
    }
    expect(spinUntil([&] { return controller.isNull(); }), "and then let go of");
}

// A refused keep answered on the page (here: discard) is forgotten, so a
// new backup cancelled by a later Stop and close is kept, not dropped.
void aRefusedKeepIsForgottenOnceAnswered()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    QPointer<StickBackupController> controller(page);
    holdAfterFiles = 1;
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs");
    page->cancel();
    expect(spinUntil([&] { return controller && !controller->busy() && controller->pendingCancelDecision(); }),
           "cancelled: keep or discard is asked");
    seabass::gui::DirectWriteHold other;
    expect(!other.acquire({registry->libraryIdForPath(pathToQString(f.stickA))}, QStringLiteral("STICKA"), {})
                .has_value(),
           "another task holds it for a write");
    jobs->stopAll();
    expect(spinUntil([&] { return !jobs->running(); }) && jobs->forTestingKeepRefused(page), "the keep is refused");
    other.release();
    page->discardPartial();
    expect(spinUntil([&] { return !page->busy() && !page->pendingCancelDecision(); }), "the page answers discard");
    spinABit();
    expect(!jobs->forTestingKeepRefused(page), "nothing left to decide: the refusal is forgotten");

    // A new backup, cancelled, then Stop and close: kept.
    held = false;
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "a new backup runs");
    page->cancel();
    expect(spinUntil([&] { return !page->busy() && page->pendingCancelDecision(); }), "cancelled on its page");
    jobs->stopAll();
    expect(spinUntil([&] { return !jobs->running(); }) && !page->pendingCancelDecision()
               && page->statusMessage() == QStringLiteral("Kept. The next backup continues from here."),
           "Stop and close keeps it", page->statusMessage().toStdString());
    jobs->close(page);
    if (controller) {
        auto *seeing = jobs->openBackup(f.pioneer(f.stickA), {});
        jobs->takeUnseen(seeing);
        jobs->close(seeing);
    }
    expect(spinUntil([&] { return controller.isNull(); }), "and then let go of");
}

// The same, answered keep (as the page's dialog and the bar's "Keep what
// was copied" both do, through keepPartial), and seen only through what
// the window does: a later cancelled backup's open question holds the
// window again (closing asks), and Close when done keeps it.
void aRefusedKeepAnsweredKeepIsAskedAboutAgain()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    QPointer<StickBackupController> controller(page);
    holdAfterFiles = 1;
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs");
    jobs->close(page);
    page->cancel();
    expect(spinUntil([&] { return controller && !controller->busy() && controller->pendingCancelDecision(); }),
           "cancelled with no page: the bar asks keep or discard");
    seabass::gui::DirectWriteHold other;
    expect(!other.acquire({registry->libraryIdForPath(pathToQString(f.stickA))}, QStringLiteral("STICKA"), {})
                .has_value(),
           "another task holds it for a write");
    jobs->stopAll();
    expect(spinUntil([&] { return !jobs->running(); }) && controller && controller->pendingCancelDecision(),
           "the automatic keep is refused: the window would go");
    other.release();
    controller->keepPartial();
    expect(spinUntil([&] { return controller && !controller->busy() && !controller->pendingCancelDecision(); })
               && controller->statusMessage() == QStringLiteral("Kept. The next backup continues from here."),
           "answered keep: kept");
    spinABit();

    writeFile(f.stickA / "Contents" / "d.mp3", std::string(300'000, 'd'));
    writeFile(f.stickA / "Contents" / "e.mp3", std::string(300'000, 'e'));
    held = false;
    controller->backUp();
    expect(spinUntil([] { return held.load(); }), "a new backup runs");
    controller->cancel();
    expect(spinUntil([&] { return controller && !controller->busy() && controller->pendingCancelDecision(); }),
           "cancelled again: its question is open");
    spinABit();
    expect(jobs->running() && jobs->runningKind() == QStringLiteral("pending"),
           "it holds the window: closing asks about it", jobs->runningKind().toStdString());
    jobs->setCloseWhenDone(true);
    expect(spinUntil([&] { return !jobs->running(); }) && controller && !controller->pendingCancelDecision()
               && controller->statusMessage() == QStringLiteral("Kept. The next backup continues from here."),
           "and Close when done keeps it", controller ? controller->statusMessage().toStdString() : std::string());
    jobs->setCloseWhenDone(false);
    for (const QVariant &value : jobs->items()) {
        if (auto *item = qobject_cast<seabass::gui::StickJobItem *>(value.value<QObject *>())) {
            item->dismiss();
        }
    }
    if (controller) {
        auto *seeing = jobs->openBackup(f.pioneer(f.stickA), {});
        jobs->takeUnseen(seeing);
        jobs->close(seeing);
    }
    expect(spinUntil([&] { return controller.isNull(); }), "and then let go of");
}

// A cancelled backup whose keep or discard waits on its page holds the
// window as a run does: closing asks first. Close when done then keeps it.
void anOpenQuestionHoldsTheWindow()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    QPointer<StickBackupController> controller(page);
    holdAfterFiles = 1;
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs");
    page->cancel();
    expect(spinUntil([&] { return !page->busy() && page->pendingCancelDecision(); }), "cancelled: the question is open");
    spinABit();
    expect(jobs->running() && jobs->runningKind() == QStringLiteral("pending")
               && jobs->runningName() == QStringLiteral("STICKA"),
           "it holds the window, as a backup waiting for an answer", jobs->runningKind().toStdString());
    jobs->setCloseWhenDone(true);
    expect(spinUntil([&] { return !jobs->running(); }) && !page->pendingCancelDecision()
               && page->statusMessage() == QStringLiteral("Kept. The next backup continues from here."),
           "Close when done keeps what was copied, then lets the window go", page->statusMessage().toStdString());
    jobs->setCloseWhenDone(false);
    jobs->close(page);
    if (controller) {
        auto *seeing = jobs->openBackup(f.pioneer(f.stickA), {});
        jobs->takeUnseen(seeing);
        jobs->close(seeing);
    }
    expect(spinUntil([&] { return controller.isNull(); }), "and then let go of");
}

// Close when done, then Cancel on the page: the window is about to go, so
// the copied part is kept by itself, as with Stop and close, and the job
// holds the window until it is.
void closeWhenDoneKeepsACancelledBackup()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    StickBackupController *page = f.open(f.stickA, "STICKA");
    QPointer<StickBackupController> controller(page);
    holdAfterFiles = 1;
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs");
    jobs->setCloseWhenDone(true);
    page->cancel();
    expect(spinUntil([&] { return controller && !controller->busy() && !controller->pendingCancelDecision(); }),
           "cancelled: no question, it decides by itself");
    expect(controller && controller->statusMessage() == QStringLiteral("Kept. The next backup continues from here."),
           "and keeps what was copied", controller ? controller->statusMessage().toStdString() : std::string());
    expect(spinUntil([&] { return !jobs->running(); }), "then the window may close");
    jobs->setCloseWhenDone(false);
    jobs->close(page);
    if (controller) {
        auto *seeing = jobs->openBackup(f.pioneer(f.stickA), {});
        jobs->takeUnseen(seeing);
        jobs->close(seeing);
    }
    expect(spinUntil([&] { return controller.isNull(); }), "and then let go of");
}

// A restore outlives its page as a backup does: opened again it is the same
// live controller, and what it said with no page is replayed once.
void aRunningRestoreOutlivesItsPage()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    // A backup of stick A to restore onto stick B.
    letGo = true;
    StickBackupController *backup = f.open(f.stickA, "STICKA");
    backup->backUp();
    expect(spinUntil([&] { return !backup->busy() && !jobs->running(); }), "a backup to restore from");
    // It ended with its page open: nothing is left unseen that would keep it.
    jobs->takeUnseen(backup);
    jobs->close(backup);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    const fs::path archive = f.backups / "STICKA.zip";
    expect(fs::exists(archive), "the backup is there");

    auto *page = qobject_cast<RestoreStickBackupController *>(jobs->openRestore(pathToQString(f.backups)));
    QPointer<RestoreStickBackupController> controller(page);
    const QString target = pathToQString(f.stickB);
    page->setArchivePath(pathToQString(archive));
    page->analyze(target);
    expect(spinUntil([&] { return !page->busy() && !page->preview().isEmpty(); }), "the restore is previewed");
    page->restore(target, false);
    expect(spinUntil([] { return restoreHeld.load(); }), "the restore runs and is held");
    expect(spinUntil([jobs] { return jobs->running(); }) && jobs->runningKind() == QStringLiteral("restore"),
           "StickJobs says a restore runs");
    jobs->close(page);
    spinABit();
    expect(!controller.isNull() && controller->restoring(), "the page gone, the restore still runs");
    auto *again = qobject_cast<RestoreStickBackupController *>(jobs->openRestore(pathToQString(f.backups)));
    expect(again == controller.data() && again->restoring(), "the page opened again gets the same live restore");
    jobs->close(again);

    letRestoreGo = true;
    expect(spinUntil([&] { return controller && !controller->busy() && !jobs->running(); }), "the restore ends");
    spinABit();
    expect(!controller.isNull(), "an outcome no page saw keeps the controller");
    auto *seeing = jobs->openRestore(pathToQString(f.backups));
    expect(seeing == controller.data(), "the page opened then gets that controller");
    const QVariantList unseen = jobs->takeUnseen(seeing);
    const QString said = unseen.isEmpty() ? QString() : unseen.front().toMap().value("message").toString();
    expect(unseen.size() == 1 && !said.isEmpty(), "and what the restore said meanwhile", said.toStdString());
    expect(jobs->takeUnseen(seeing).isEmpty(), "said once");
    jobs->close(seeing);
    expect(spinUntil([&] { return controller.isNull(); }) && jobs->countForTesting() == 0, "then let go of");
}

// An import copies to the stick (#342): its copy holds the stick's
// .write.lock, which a backup or a restore does not take. Both refuse to
// start, before the hold, the gate or a file is touched, with what, why
// and what next; the pages say the same beside their buttons. Once the
// import is done both start. The import's mark stands in for the import
// (track_import_controller_test case 33t holds a real one mid-copy).
void aJobWaitsForAnImport()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    auto &gate = seabass::infrastructure::StickJobGate::instance();
    // A backup of stick A to restore onto stick B, made first.
    letGo = true;
    StickBackupController *backup = f.open(f.stickA, "STICKA");
    backup->backUp();
    expect(spinUntil([&] { return !backup->busy() && !jobs->running(); }), "a backup to restore from");
    const fs::path archive = f.backups / "STICKA.zip";
    expect(fs::exists(archive), "the backup is there");
    auto *restore = qobject_cast<RestoreStickBackupController *>(jobs->openRestore(pathToQString(f.backups)));
    const QString target = pathToQString(f.stickB);
    restore->setArchivePath(pathToQString(archive));
    restore->analyze(target);
    expect(spinUntil([&] { return !restore->busy() && !restore->preview().isEmpty(); }), "the restore is previewed");

    const QString backupSentence = QStringLiteral(
        "Not started: Seabass is importing tracks to STICKA. Back up when the import is done, or cancel it.");
    const QString restoreSentence = QStringLiteral(
        "Not started: Seabass is importing tracks to STICKB. Restore when the import is done, or cancel it.");
    {
        auto onA = seabass::infrastructure::track_import::StickImportMarks::instance().mark(f.stickA);
        auto onB = seabass::infrastructure::track_import::StickImportMarks::instance().mark(f.stickB);
        registry->announceStickJobChange();
        spinABit();
        expect(jobs->importing(), "StickJobs says an import writes");
        expect(jobs->importRefusal(QStringLiteral("backup"), pathToQString(f.stickA)) == backupSentence,
               "the backup page's reason", jobs->importRefusal(QStringLiteral("backup"), pathToQString(f.stickA)).toStdString());
        expect(jobs->importRefusal(QStringLiteral("restore"), target) == restoreSentence,
               "the restore page's reason", jobs->importRefusal(QStringLiteral("restore"), target).toStdString());
        expect(jobs->startRefusal().isEmpty(), "not the one-at-a-time reason: no backup or restore runs");

        const auto archiveTime = fs::last_write_time(archive);
        const auto archiveSize = fs::file_size(archive);
        QSignalSpy refused(registry, &EditSessionRegistry::directWriteRefused);
        backup->backUp();
        spinABit();
        expect(!backup->busy() && !jobs->running(), "the backup does not start");
        expect(refused.count() == 1 && refused.front().at(1).toString() == backupSentence,
               "refused with the sentence, shown by the window",
               refused.isEmpty() ? std::string() : refused.front().at(1).toString().toStdString());
        expect(!gate.holds(f.stickA) && !registry->stickJobRunning(), "stick A is not taken into the gate");
        expect(fs::last_write_time(archive) == archiveTime && fs::file_size(archive) == archiveSize,
               "and the backup is not written");

        refused.clear();
        const auto contentsB = fs::file_size(f.stickB / "Contents" / "a.mp3");
        restore->restore(target, false);
        spinABit();
        expect(!restore->restoring() && !restoreHeld.load() && !jobs->running(), "the restore does not start");
        expect(refused.count() == 1 && refused.front().at(1).toString() == restoreSentence,
               "refused with the sentence, shown by the window",
               refused.isEmpty() ? std::string() : refused.front().at(1).toString().toStdString());
        expect(!gate.holds(f.stickB) && !gate.holds(f.backups), "neither stick B nor the backup is in the gate");
        expect(fs::file_size(f.stickB / "Contents" / "a.mp3") == contentsB, "and nothing is written to stick B");
    }
    registry->announceStickJobChange();
    spinABit();
    expect(!jobs->importing() && jobs->importRefusal(QStringLiteral("backup"), pathToQString(f.stickA)).isEmpty()
               && jobs->importRefusal(QStringLiteral("restore"), target).isEmpty(),
           "the import done: the pages offer both again");
    backup->backUp();
    expect(spinUntil([&] { return !backup->busy() && !jobs->running(); }) && backup->errorMessage().isEmpty(),
           "a backup starts and finishes", backup->errorMessage().toStdString());
    letRestoreGo = true;
    restore->analyze(target);
    expect(spinUntil([&] { return !restore->busy() && !restore->preview().isEmpty(); }), "previewed again");
    restore->restore(target, false);
    expect(spinUntil([] { return restoreHeld.load(); }), "a restore starts");
    expect(spinUntil([&] { return !restore->busy() && !jobs->running(); }), "and ends");
    jobs->close(backup);
    jobs->close(restore);
    for (int i = 0; i < 3 && jobs->countForTesting() != 0; ++i) {
        for (const QVariant &job : jobs->jobs()) {
            QObject *seeing = job.value<QObject *>();
            jobs->takeUnseen(seeing);
        }
        spinABit();
    }
}

// A save of a stick no backup or restore has goes through while one runs
// (#342): only the stick being backed up or restored to is off limits
// (and a stick a restore reads its backup from, by design). Real sessions
// on the fixture's sticks, each with one change staged that writes
// nothing, saved while the job is held at its first step.
class NothingChange : public seabass::gui::PendingChange
{
public:
    explicit NothingChange(QString id) : m_id(std::move(id)) {}
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("nothing"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_id;
};

class FailingChange : public seabass::gui::PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:fails"); }
    QString description() const override { return QStringLiteral("fails"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        return seabass::gui::ChangeOutcome::failure(QStringLiteral("The stick could not be written"));
    }
};

// The library id of a fixture stick, as a save and a job's hold key it.
QString libraryIdOf(const fs::path &stick)
{
    return EditSessionRegistry::instance()->libraryIdForPath(pathToQString(stick));
}

// A change staged on the stick's session and saved: what the save said
// ("" when it went through) and how many changes it wrote.
std::pair<QString, int> stageAndSave(const fs::path &stick, const char *label, const QString &changeId)
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString id = libraryIdOf(stick);
    seabass::gui::LibraryEditSession *session =
        registry->openSession(id, QString::fromLatin1(label), pathToQString(stick / "PIONEER"));
    if (!session->stage(std::make_unique<NothingChange>(changeId))) {
        return {QStringLiteral("not staged"), 0};
    }
    QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
    session->save();
    spinUntil([&] { return finished.count() > 0; });
    if (finished.isEmpty()) {
        return {QStringLiteral("the save never ended"), 0};
    }
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    return {summary.value("error").toString(), summary.value("written").toInt()};
}

void closeSessions(std::initializer_list<const fs::path *> sticks)
{
    // What a refused save left staged goes first: a dirty session stays
    // open, and the window would count it as an edit after this test.
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    for (const fs::path *stick : sticks) {
        if (registry->hasSession(libraryIdOf(*stick))) {
            registry->sessionFor(libraryIdOf(*stick), QString())->discard();
        }
        registry->closeSession(libraryIdOf(*stick));
    }
}

// A backup of a fixture stick on the computer, whose archive carries the
// stick's library id as the registry knows it (the stick list's id, in
// the app). That is the label and the size here, as a folder has no volume
// id, and a copy cannot tell by it, nor by these stand-ins for a library,
// whose backup it is: `volumeId` gives the stick one, as a real stick has,
// for the backup and for a copy that updates it.
fs::path backUpToTheComputer(Fixture &f, const fs::path &stick, const char *label, bool volumeId = false)
{
    const auto reader = [volumeId](const QString &stickRoot) {
        seabass::infrastructure::system::StickHardwareInfo info;
        info.stickIdentifier = volumeId ? (stickRoot.endsWith(QStringLiteral("STICKA")) ? "uuid-A" : "uuid-B")
                                        : EditSessionRegistry::libraryIdReadFromMount(stickRoot).toStdString();
        return info;
    };
    StickBackupController::setStickReaderForTesting(reader);
    if (volumeId) {
        seabass::gui::CloneStickController::setStickReaderForTesting(reader);
    }
    StickJobs *jobs = StickJobs::instance();
    letGo = true;
    StickBackupController *backup = f.open(stick, label);
    backup->backUp();
    spinUntil([&] { return !backup->busy() && !jobs->running(); });
    // It ended with its page open: nothing is left unseen that would keep it.
    jobs->takeUnseen(backup);
    jobs->close(backup);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    letGo = false;
    return f.backups / (std::string(label) + ".zip");
}

fs::path backUpStickAToTheComputer(Fixture &f)
{
    return backUpToTheComputer(f, f.stickA, "STICKA");
}

// That backup moved into `folder`, with whatever lies beside it.
fs::path moveBackupInto(const fs::path &archive, const fs::path &folder)
{
    fs::create_directories(folder);
    const std::string stem = seabass::pathToUtf8(archive.filename());
    for (const auto &entry : fs::directory_iterator(archive.parent_path())) {
        if (seabass::pathToUtf8(entry.path().filename()).rfind(stem, 0) == 0) {
            fs::rename(entry.path(), folder / entry.path().filename());
        }
    }
    return folder / archive.filename();
}

// How many covers of the Engine library on `stick` go by a stick's name other
// than `label`, as a player's import leaves them. -1: not read.
int coversByAnotherName(const fs::path &stick, const std::string &label)
{
    sqlite3 *db = nullptr;
    int count = -1;
    if (sqlite3_open_v2(seabass::pathToUtf8(stick / "Engine Library" / "Database2" / "m.db").c_str(), &db,
                        SQLITE_OPEN_READONLY, nullptr)
        == SQLITE_OK) {
        const std::string sql = "SELECT count(*) FROM AlbumArt WHERE CAST(hash AS TEXT) LIKE 'image://fileart//media/%'"
                                " AND CAST(hash AS TEXT) NOT LIKE 'image://fileart//media/"
            + label + "/%'";
        sqlite3_stmt *read = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &read, nullptr) == SQLITE_OK && sqlite3_step(read) == SQLITE_ROW) {
            count = sqlite3_column_int(read, 0);
        }
        sqlite3_finalize(read);
    }
    sqlite3_close(db);
    return count;
}

// The fixture's cover links name STICK. As a player leaves them on `stick`,
// they name that stick: a link to any other is not a restore's or a copy's to
// rename, as the picture with its number may be another song's (#641).
void coversGoByTheStick(const fs::path &stick, const std::string &label)
{
    std::string error;
    const int renamed = seabass::infrastructure::engine::relabelImportedArtworkLinks(
        seabass::pathToUtf8(stick / "Engine Library" / "Database2" / "m.db"), "STICK", label, &error);
    expect(renamed > 1000 && coversByAnotherName(stick, label) == 0, "the covers go by the stick they are on",
           std::to_string(renamed) + " renamed " + error);
}

// The restore of `archive` onto `target`, held at its first step.
QPointer<RestoreStickBackupController> holdARestore(Fixture &f, const fs::path &archive, const fs::path &target)
{
    auto *page = qobject_cast<RestoreStickBackupController *>(StickJobs::instance()->openRestore(pathToQString(f.backups)));
    QPointer<RestoreStickBackupController> controller(page);
    page->setArchivePath(pathToQString(archive));
    page->analyze(pathToQString(target));
    spinUntil([&] { return !page->busy() && !page->preview().isEmpty(); });
    page->restore(pathToQString(target), false);
    spinUntil([] { return restoreHeld.load(); });
    return controller;
}

void endTheRestore(QPointer<RestoreStickBackupController> controller)
{
    StickJobs *jobs = StickJobs::instance();
    letRestoreGo = true;
    spinUntil([&] { return !controller || (!controller->busy() && !jobs->running()); });
    if (controller) {
        jobs->takeUnseen(controller.data());
        jobs->close(controller.data());
    }
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
}

// What a stick's Save padlock says (EditSessionHost.saveLockedText).
QString padlockOf(const fs::path &stick)
{
    return EditSessionRegistry::instance()->jobRefusal(libraryIdOf(stick), QStringLiteral("save"));
}

void aRestoreKeepsOnlyItsStickFromSaving()
{
    // Stick A's backup, a file on the computer, restored onto stick B:
    // the archive is stick A's library, which the restore only reads. A
    // save on stick A goes through; one on stick B, the stick restored
    // to, is refused with the restore's sentence.
    {
        Fixture f;
        const fs::path archive = backUpStickAToTheComputer(f);
        expect(fs::exists(archive), "a backup of stick A on the computer");
        QPointer<RestoreStickBackupController> controller = holdARestore(f, archive, f.stickB);
        expect(restoreHeld.load() && controller && controller->restoring(), "the restore onto stick B runs");
        expect(padlockOf(f.stickA).isEmpty(), "no padlock on stick A's Save", padlockOf(f.stickA).toStdString());
        const auto [errorA, writtenA] = stageAndSave(f.stickA, "STICKA", QStringLiteral("test:save-a"));
        expect(errorA.isEmpty() && writtenA == 1, "stick A, whose backup is restored, saves",
               errorA.toStdString());
        const auto [errorB, writtenB] = stageAndSave(f.stickB, "STICKB", QStringLiteral("test:save-b"));
        expect(errorB.startsWith(QStringLiteral("Seabass is restoring a backup to ")) && writtenB == 0,
               "stick B, restored to, does not", errorB.toStdString());
        // Asked once its session is open, which names the stick as the save does.
        const QString padlockB = padlockOf(f.stickB);
        expect(!padlockB.isEmpty() && padlockB == errorB, "its padlock says why", padlockB.toStdString());
        endTheRestore(controller);
        closeSessions({&f.stickA, &f.stickB});
    }
    // Stick A's backup restored onto stick A: stick B has nothing to do
    // with it and saves; stick A does not.
    {
        Fixture f;
        const fs::path archive = backUpStickAToTheComputer(f);
        restoreHeld = false;
        QPointer<RestoreStickBackupController> controller = holdARestore(f, archive, f.stickA);
        expect(restoreHeld.load() && controller && controller->restoring(), "the restore onto stick A runs");
        expect(padlockOf(f.stickB).isEmpty(), "no padlock on stick B's Save", padlockOf(f.stickB).toStdString());
        const auto [errorB, writtenB] = stageAndSave(f.stickB, "STICKB", QStringLiteral("test:save-b"));
        expect(errorB.isEmpty() && writtenB == 1, "stick B saves beside the restore of stick A", errorB.toStdString());
        const auto [errorA, writtenA] = stageAndSave(f.stickA, "STICKA", QStringLiteral("test:save-a"));
        expect(errorA.startsWith(QStringLiteral("Seabass is restoring a backup to ")) && writtenA == 0,
               "stick A, restored to, does not", errorA.toStdString());
        expect(padlockOf(f.stickA) == errorA, "its padlock says why", padlockOf(f.stickA).toStdString());
        endTheRestore(controller);
        closeSessions({&f.stickA, &f.stickB});
    }
}

// A playlist exported from stick A to stick B stays staged in B's session
// after its page is left (#342). A restore onto A then keeps B's save out:
// it would read A's audio, analysis and cover half rewritten, and write
// them into B. Refused up front with what, why and what next; nothing is
// written to B, and the change stays staged. Once the restore is over the
// save is no longer refused for A.
void aSaveCopyingFromARestoredStickWaits()
{
    Fixture f;
    const fs::path archive = backUpStickAToTheComputer(f);
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString idB = libraryIdOf(f.stickB);
    seabass::gui::LibraryEditSession *session =
        registry->openSession(idB, QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
    seabass::domain::ImportedTrack track;
    track.stickPath = "/Contents/From A/a.mp3";
    track.title = "a";
    track.sampleRateHz = 44100;
    track.fileSizeBytes = 300'000;
    auto change = std::make_unique<seabass::gui::ImportTrackChange>(
        seabass::pathToUtf8(f.stickA / "Contents" / "a.mp3"), pathToQString(f.stickB), pathToQString(f.stickB / "PIONEER"),
        QString(), track, QStringList{QStringLiteral("rekordbox")}, 1);
    seabass::gui::StickTrackSource source;
    source.pioneerRoot = seabass::pathToUtf8(f.stickA / "PIONEER");
    change->setStickSource(source);
    expect(change->sourcePaths().size() == 2, "the change names what it reads on stick A",
           change->sourcePaths().join(QStringLiteral(" | ")).toStdString());
    expect(session->stage(std::move(change)), "the export is staged in B's session");

    QPointer<RestoreStickBackupController> controller = holdARestore(f, archive, f.stickA);
    expect(restoreHeld.load() && controller && controller->restoring(), "the restore onto stick A runs");
    QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
    session->save();
    spinUntil([&] { return finished.count() > 0; });
    const QVariantMap summary = finished.isEmpty() ? QVariantMap() : finished.takeFirst().at(0).toMap();
    const QString error = summary.value("error").toString();
    const QString expected = QStringLiteral("Seabass is restoring a backup to STICKA right now. Your changes copy "
                                            "tracks from it, so they stay staged; press Save when the restore is "
                                            "done.");
    expect(error == expected, "B's save is refused, saying why", error.toStdString());
    expect(summary.value("written").toInt() == 0 && !fs::exists(f.stickB / "Contents" / "From A"),
           "nothing is written to B");
    expect(session->dirty(), "the export stays staged");
    endTheRestore(controller);
    expect(registry->readRefusal(pathToQString(f.stickA / "PIONEER"), QStringLiteral("saveFrom")).isEmpty(),
           "the restore is over: stick A is read again");
    closeSessions({&f.stickA, &f.stickB});
}

// A change copying a file of another stick, held inside its copy until the
// test lets it go: what an export's ImportTrackChange does while it reads
// stick A.
std::atomic<bool> copyEntered{false};
std::atomic<bool> letCopyGo{false};
// What it read of the file (the session lets go of the change once saved).
std::atomic<std::uintmax_t> copyBytesRead{0};
// The copy fails once let go, as a save that meets a full stick does.
std::atomic<bool> copyFails{false};
class HeldCopyChange : public seabass::gui::PendingChange
{
public:
    explicit HeldCopyChange(fs::path source) : m_source(std::move(source)) {}
    QString id() const override { return QStringLiteral("test:copy-from-a"); }
    QString description() const override { return QStringLiteral("copy from A"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    QStringList sourcePaths() const override { return {pathToQString(m_source)}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        copyEntered = true;
        while (!letCopyGo) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        copyBytesRead = fs::file_size(m_source);
        if (copyFails) {
            return seabass::gui::ChangeOutcome::failure(QStringLiteral("The test copy fails."));
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    fs::path m_source;
};

// A save on stick B copying from stick A keeps a restore onto A out for as
// long as it runs (#342): refused up front, as the Restore button says it,
// and the save reads the A it began with. Once the save is over the
// restore may start.
void aRestoreWaitsForASaveCopyingFromIt()
{
    Fixture f;
    const fs::path archive = backUpStickAToTheComputer(f);
    restoreHeld = false;
    letRestoreGo = true;
    copyEntered = false;
    letCopyGo = false;
    copyBytesRead = 0;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    StickJobs *jobs = StickJobs::instance();
    QPointer<RestoreStickBackupController> page(
        qobject_cast<RestoreStickBackupController *>(jobs->openRestore(pathToQString(f.backups))));
    page->setArchivePath(pathToQString(archive));
    page->analyze(pathToQString(f.stickA));
    spinUntil([&] { return !page->busy() && !page->preview().isEmpty(); });
    expect(page->copyRefusal(pathToQString(f.stickA)).isEmpty(), "before the save, the restore onto A may start",
           page->copyRefusal(pathToQString(f.stickA)).toStdString());

    seabass::gui::LibraryEditSession *session =
        registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
    const fs::path fileOnA = f.stickA / "Contents" / "a.mp3";
    const auto sizeBefore = fs::file_size(fileOnA);
    auto held = std::make_unique<HeldCopyChange>(fileOnA);
    expect(session->stage(std::move(held)), "B's change copying from A is staged");
    QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
    session->save();
    expect(spinUntil([] { return copyEntered.load(); }), "B's save copies from A");

    const QString expected = QStringLiteral("Not started: Seabass is saving changes that copy tracks from STICKA "
                                            "right now. Restore a backup onto it when the save is done.");
    expect(page->copyRefusal(pathToQString(f.stickA)) == expected, "the Restore button says why it waits",
           page->copyRefusal(pathToQString(f.stickA)).toStdString());
    expect(page->copyRefusal(pathToQString(f.stickB)).isEmpty(), "a restore onto another stick is not held by it",
           page->copyRefusal(pathToQString(f.stickB)).toStdString());
    QSignalSpy refused(registry, &EditSessionRegistry::directWriteRefused);
    page->restore(pathToQString(f.stickA), false);
    spinABit();
    expect(!page->restoring() && !restoreHeld.load() && !jobs->running(), "the restore onto A does not start");
    expect(refused.count() == 1 && refused.front().at(1).toString() == expected,
           "refused with the sentence, shown by the window",
           refused.isEmpty() ? std::string() : refused.front().at(1).toString().toStdString());
    expect(!seabass::infrastructure::StickJobGate::instance().holds(f.stickA), "stick A is not taken into the gate");

    letCopyGo = true;
    spinUntil([&] { return finished.count() > 0; });
    const QVariantMap summary = finished.isEmpty() ? QVariantMap() : finished.takeFirst().at(0).toMap();
    expect(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1,
           "B's save completes", summary.value("error").toString().toStdString());
    expect(copyBytesRead.load() == sizeBefore, "from the A it began with",
           std::to_string(copyBytesRead.load()) + " bytes read, " + std::to_string(sizeBefore) + " before");
    expect(page->copyRefusal(pathToQString(f.stickA)).isEmpty(), "the save over, the restore onto A may start",
           page->copyRefusal(pathToQString(f.stickA)).toStdString());
    if (page) {
        jobs->close(page.data());
    }
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    closeSessions({&f.stickA, &f.stickB});
}

// A save copying from stick A that fails leaves a restore onto A free to
// start: the mark goes with every end of the save, not only a good one
// (#342).
void aFailedSaveCopyingFromALetsARestoreStart()
{
    Fixture f;
    const fs::path archive = backUpStickAToTheComputer(f);
    letRestoreGo = true;
    copyEntered = false;
    letCopyGo = false;
    copyFails = true;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    StickJobs *jobs = StickJobs::instance();
    QPointer<RestoreStickBackupController> page(
        qobject_cast<RestoreStickBackupController *>(jobs->openRestore(pathToQString(f.backups))));
    page->setArchivePath(pathToQString(archive));
    page->analyze(pathToQString(f.stickA));
    spinUntil([&] { return !page->busy() && !page->preview().isEmpty(); });

    seabass::gui::LibraryEditSession *session =
        registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
    expect(session->stage(std::make_unique<HeldCopyChange>(f.stickA / "Contents" / "a.mp3")),
           "B's change copying from A is staged");
    QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
    session->save();
    expect(spinUntil([] { return copyEntered.load(); }), "B's save copies from A");
    expect(!page->copyRefusal(pathToQString(f.stickA)).isEmpty(), "while it copies, the restore onto A waits");
    letCopyGo = true;
    spinUntil([&] { return finished.count() > 0; });
    const QVariantMap summary = finished.isEmpty() ? QVariantMap() : finished.takeFirst().at(0).toMap();
    expect(!summary.value("error").toString().isEmpty(), "B's save fails",
           summary.value("error").toString().toStdString());
    expect(page->copyRefusal(pathToQString(f.stickA)).isEmpty(), "the failed save lets the restore onto A start",
           page->copyRefusal(pathToQString(f.stickA)).toStdString());

    copyFails = false;
    if (page) {
        jobs->close(page.data());
    }
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    closeSessions({&f.stickA, &f.stickB});
}

// The sticks a test lists, for where a backup lies: a folder under one of
// them is on that stick, any other on the computer's own disk
// (EditSessionRegistry::setStickRootOfFolderForTesting).
void listTheSticks(const std::vector<fs::path> &sticks)
{
    QStringList roots;
    for (const fs::path &stick : sticks) {
        roots << pathToQString(stick);
    }
    EditSessionRegistry::setStickRootOfFolderForTesting([roots](const QString &folder) {
        for (const QString &root : roots) {
            if (folder == root || folder.startsWith(root + QLatin1Char('/'))) {
                return root;
            }
        }
        return QString();
    });
}

// A Clone of `source` onto `target`, configured as its page does, its
// preview back.
std::unique_ptr<seabass::gui::CloneStickController> configureAClone(Fixture &f, const fs::path &source,
                                                                    const char *sourceLabel, const fs::path &target,
                                                                    const char *targetLabel)
{
    auto clone = std::make_unique<seabass::gui::CloneStickController>();
    clone->configure(QString::fromLatin1(sourceLabel), f.pioneer(source), QString(), pathToQString(target),
                     QString::fromLatin1(targetLabel), pathToQString(f.backups));
    spinUntil([&] { return !clone->busy(); });
    return clone;
}

void makeStick(const fs::path &stick)
{
    writeFile(stick / "Contents" / "a.mp3", std::string(300'000, 'a'));
    writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", std::string(4096, 'p'));
}

// A restore reading stick A's backup from the computer leaves stick A free
// to save, but a Clone or an Update from stick A would back it up into
// that very backup first: refused at once, with what, why and what next,
// as the card says it, and not halfway with words about a lock.
void aCopyFromAStickWaitsForARestoreOfItsBackup()
{
    Fixture f;
    const fs::path stickC = f.root / "STICKC";
    makeStick(stickC);
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const fs::path archive = backUpStickAToTheComputer(f);
    std::unique_ptr<seabass::gui::CloneStickController> clone =
        configureAClone(f, f.stickA, "STICKA", stickC, "STICKC");
    expect(registry->copyFromRefusal(libraryIdOf(f.stickA), pathToQString(f.stickA)).isEmpty(),
           "nothing runs: a copy from stick A may start");
    QPointer<RestoreStickBackupController> controller = holdARestore(f, archive, f.stickB);
    expect(restoreHeld.load() && controller && controller->restoring(), "stick A's backup is restored onto stick B");
    const QString sentence = QStringLiteral(
        "Seabass is restoring a backup of STICKA right now. A copy from STICKA first brings that backup up to date. "
        "Copy from it when the restore is done.");
    const QString said = registry->copyFromRefusal(QString(), pathToQString(f.stickA));
    expect(said == sentence, "the card on the stick copied to says why it waits", said.toStdString());
    QSignalSpy refused(registry, &EditSessionRegistry::directWriteRefused);
    clone->start(false);
    spinABit();
    expect(!clone->cloning(), "a copy from stick A does not start");
    expect(refused.count() == 1 && refused.front().at(1).toString() == sentence,
           "refused at once with the same sentence",
           refused.isEmpty() ? std::string() : refused.front().at(1).toString().toStdString());
    spinUntil([&] { return !clone->busy(); });
    expect(registry->copyFromRefusal(libraryIdOf(stickC), pathToQString(stickC)).isEmpty(),
           "a copy from another stick may start");
    endTheRestore(controller);
    expect(registry->copyFromRefusal(libraryIdOf(f.stickA), pathToQString(f.stickA)).isEmpty(),
           "the restore done: a copy from stick A may start");
    clone.reset();
}

// Where the backup lies decides what the restore holds, through the
// controller: a backup on its own stick is written there (its journal,
// its lock), so that stick waits too; one on a third stick holds that
// stick as the restore's source; the stick it is a backup of saves.
void aBackupOnAStickKeepsThatStickFromSaving()
{
    // Stick B's backup on stick B, restored onto stick A.
    {
        Fixture f;
        listTheSticks({f.stickA, f.stickB});
        const fs::path archive =
            moveBackupInto(backUpToTheComputer(f, f.stickB, "STICKB"), f.stickB / "Seabass Backups");
        expect(fs::exists(archive), "a backup of stick B on stick B");
        QPointer<RestoreStickBackupController> controller = holdARestore(f, archive, f.stickA);
        expect(restoreHeld.load() && controller && controller->restoring(), "the restore onto stick A runs");
        // Its library's lock, which another Seabass and the command line
        // keep off it by, not only this window's hold of the stick.
        expect(EditSessionRegistry::instance()->hasDirectHold(libraryIdOf(f.stickB)),
               "the restore holds stick B's library: it writes the backup's journal and lock there");
        const auto [errorB, writtenB] = stageAndSave(f.stickB, "STICKB", QStringLiteral("test:save-b"));
        expect(errorB == QStringLiteral("Seabass is restoring a backup from STICKB right now. Your changes stay "
                                        "staged; press Save when the restore is done.")
                   && writtenB == 0,
               "stick B, which holds the backup, does not save", errorB.toStdString());
        expect(padlockOf(f.stickB) == errorB, "its padlock says why", padlockOf(f.stickB).toStdString());
        const auto [errorA, writtenA] = stageAndSave(f.stickA, "STICKA", QStringLiteral("test:save-a"));
        expect(errorA.startsWith(QStringLiteral("Seabass is restoring a backup to ")) && writtenA == 0,
               "stick A, restored to, does not", errorA.toStdString());
        const QString copyFromB = EditSessionRegistry::instance()->copyFromRefusal(libraryIdOf(f.stickB),
                                                                                   pathToQString(f.stickB));
        expect(copyFromB == QStringLiteral("Seabass is restoring a backup from STICKB right now. Copy from it when "
                                           "the restore is done."),
               "a copy from stick B waits", copyFromB.toStdString());
        endTheRestore(controller);
        closeSessions({&f.stickA, &f.stickB});
        EditSessionRegistry::setStickRootOfFolderForTesting({});
    }
    // Stick B's backup on stick C, restored onto stick A.
    {
        Fixture f;
        const fs::path stickC = f.root / "STICKC";
        makeStick(stickC);
        listTheSticks({f.stickA, f.stickB, stickC});
        const fs::path archive =
            moveBackupInto(backUpToTheComputer(f, f.stickB, "STICKB"), stickC / "Seabass Backups");
        expect(fs::exists(archive), "a backup of stick B on stick C");
        QPointer<RestoreStickBackupController> controller = holdARestore(f, archive, f.stickA);
        expect(restoreHeld.load() && controller && controller->restoring(), "the restore onto stick A runs");
        expect(!EditSessionRegistry::instance()->hasDirectHold(libraryIdOf(f.stickB)),
               "stick B's library is not held: nothing of it is written");
        const auto [errorC, writtenC] = stageAndSave(stickC, "STICKC", QStringLiteral("test:save-c"));
        expect(errorC == QStringLiteral("Seabass is restoring a backup from STICKC right now. Your changes stay "
                                        "staged; press Save when the restore is done.")
                   && writtenC == 0,
               "stick C, which holds the backup, does not save", errorC.toStdString());
        expect(padlockOf(stickC) == errorC, "its padlock says why", padlockOf(stickC).toStdString());
        expect(padlockOf(f.stickB).isEmpty(), "no padlock on stick B's Save", padlockOf(f.stickB).toStdString());
        const auto [errorB, writtenB] = stageAndSave(f.stickB, "STICKB", QStringLiteral("test:save-b"));
        expect(errorB.isEmpty() && writtenB == 1, "stick B, whose backup it is, saves", errorB.toStdString());
        const auto [errorA, writtenA] = stageAndSave(f.stickA, "STICKA", QStringLiteral("test:save-a"));
        expect(errorA.startsWith(QStringLiteral("Seabass is restoring a backup to ")) && writtenA == 0,
               "stick A, restored to, does not", errorA.toStdString());
        const QString copyFromB = EditSessionRegistry::instance()->copyFromRefusal(libraryIdOf(f.stickB),
                                                                                   pathToQString(f.stickB));
        expect(copyFromB.startsWith(QStringLiteral("Seabass is restoring a backup of STICKB right now.")),
               "a copy from stick B waits for the restore of its backup", copyFromB.toStdString());
        endTheRestore(controller);
        closeSessions({&f.stickA, &f.stickB, &stickC});
        EditSessionRegistry::setStickRootOfFolderForTesting({});
    }
}

// A copy held after it has started, where it reads the source stick's
// identity, until let go of or cancelled.
std::atomic<bool> holdCopies{false};
std::atomic<bool> copyHeld{false};

void holdCopiesAtTheSourceRead()
{
    holdCopies = false;
    copyHeld = false;
    seabass::gui::CloneStickController::setStickReaderForTesting([](const QString &stickRoot) {
        while (holdCopies) {
            copyHeld = true;
            QThread::msleep(5);
        }
        seabass::infrastructure::system::StickHardwareInfo info;
        info.stickIdentifier = EditSessionRegistry::libraryIdReadFromMount(stickRoot).toStdString();
        return info;
    });
}

// The restore of `archive` onto `target` asked for, previewed first, and
// whatever it did about it.
QPointer<RestoreStickBackupController> askForARestore(Fixture &f, const fs::path &archive, const fs::path &target)
{
    auto *page = qobject_cast<RestoreStickBackupController *>(StickJobs::instance()->openRestore(pathToQString(f.backups)));
    QPointer<RestoreStickBackupController> controller(page);
    page->setArchivePath(pathToQString(archive));
    page->analyze(pathToQString(target));
    spinUntil([&] { return !page->busy() && !page->preview().isEmpty(); });
    page->restore(pathToQString(target), false);
    spinABit();
    return controller;
}

void letTheRestoreGo(QPointer<RestoreStickBackupController> controller)
{
    if (controller && controller->restoring()) {
        endTheRestore(controller);
        return;
    }
    StickJobs *jobs = StickJobs::instance();
    if (controller) {
        jobs->takeUnseen(controller.data());
        jobs->close(controller.data());
    }
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
}

// The other order (#342): a Clone or an Update copying from stick A runs,
// and a restore that would read stick A's backup, write to stick A or read
// a backup lying on stick A is asked for. Refused before it locks, holds
// or opens anything, through the window's dialog, with what runs, why
// and what to do next, and the Restore button says it first. A backup or
// a restore beside another backup or restore is refused as one at a time
// already (aSecondJobIsRefused).
void aRestoreWaitsForACopyFromAStickItTouches()
{
    struct Case
    {
        const char *what;
        bool archiveOnStickA;  // stick B's backup, lying on stick A
        bool ontoStickA;
        const char *sentence;
    };
    const Case cases[] = {
        {"stick A's backup onto stick B", false, false,
         "Seabass is copying STICKA to another stick right now. The copy first brings the backup of STICKA up to "
         "date. Restore that backup when the copy is done, or cancel the copy."},
        {"stick A's backup onto stick A", false, true,
         "Seabass is copying STICKA to another stick right now. Restore a backup onto it when the copy is done, or "
         "cancel the copy."},
        {"stick B's backup, lying on stick A, onto stick B", true, false,
         "Seabass is copying STICKA to another stick right now. Restore the backup on it when the copy is done, or "
         "cancel the copy."},
    };
    for (const Case &c : cases) {
        Fixture f;
        const fs::path stickC = f.root / "STICKC";
        makeStick(stickC);
        listTheSticks({f.stickA, f.stickB, stickC});
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const fs::path archive = c.archiveOnStickA
            ? moveBackupInto(backUpToTheComputer(f, f.stickB, "STICKB"), f.stickA / "Seabass Backups")
            : backUpStickAToTheComputer(f);
        const fs::path target = c.ontoStickA ? f.stickA : f.stickB;
        holdCopiesAtTheSourceRead();
        std::unique_ptr<seabass::gui::CloneStickController> clone =
            configureAClone(f, f.stickA, "STICKA", stickC, "STICKC");
        holdCopies = true;
        clone->start(false);
        expect(spinUntil([] { return copyHeld.load(); }) && clone->cloning(),
               std::string(c.what) + ": a copy from stick A runs");
        QSignalSpy refused(registry, &EditSessionRegistry::directWriteRefused);
        QPointer<RestoreStickBackupController> controller = askForARestore(f, archive, target);
        expect(controller && !controller->restoring() && !restoreHeld.load(),
               std::string(c.what) + ": the restore does not start");
        expect(!seabass::infrastructure::StickJobGate::instance().holds(target),
               std::string(c.what) + ": and holds nothing");
        const QString said = refused.isEmpty() ? QString() : refused.front().at(1).toString();
        expect(refused.count() == 1 && said == QString::fromLatin1(c.sentence),
               std::string(c.what) + ": refused at once, saying why", said.toStdString());
        const QString button = controller ? controller->copyRefusal(pathToQString(target)) : QString();
        expect(button == QString::fromLatin1(c.sentence), std::string(c.what) + ": the Restore button says it first",
               button.toStdString());
        letTheRestoreGo(controller);
        clone->cancel();
        holdCopies = false;
        spinUntil([&] { return !clone->busy(); });
        expect(registry->copyRunningRefusal(libraryIdOf(f.stickA), pathToQString(f.stickA), QStringLiteral("restore"))
                   .isEmpty(),
               std::string(c.what) + ": the copy done, a restore may start");
        clone.reset();
        seabass::gui::CloneStickController::setStickReaderForTesting({});
        EditSessionRegistry::setStickRootOfFolderForTesting({});
    }
}

void aBackupKeepsOnlyItsStickFromSaving()
{
    Fixture f;
    StickJobs *jobs = StickJobs::instance();
    StickBackupController *backup = f.open(f.stickA, "STICKA");
    backup->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup of stick A runs");
    expect(padlockOf(f.stickB).isEmpty(), "no padlock on stick B's Save", padlockOf(f.stickB).toStdString());
    const auto [errorB, writtenB] = stageAndSave(f.stickB, "STICKB", QStringLiteral("test:save-b"));
    expect(errorB.isEmpty() && writtenB == 1, "stick B saves beside the backup of stick A", errorB.toStdString());
    const auto [errorA, writtenA] = stageAndSave(f.stickA, "STICKA", QStringLiteral("test:save-a"));
    expect(errorA.startsWith(QStringLiteral("Seabass is backing up STICKA right now.")) && writtenA == 0,
           "stick A, backed up, does not", errorA.toStdString());
    expect(padlockOf(f.stickA) == errorA, "its padlock says why", padlockOf(f.stickA).toStdString());
    letGo = true;
    spinUntil([&] { return !backup->busy() && !jobs->running(); });
    jobs->takeUnseen(backup);
    jobs->close(backup);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    closeSessions({&f.stickA, &f.stickB});
}

// A change held inside its save until the test lets it go: a long save
// that is writing, as a Sync's is (#371).
std::atomic<bool> heldSaveEntered{false};
std::atomic<bool> letHeldSaveGo{false};
std::atomic<bool> failHeldSave{false};
class HeldSaveChange : public seabass::gui::PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:held-save"); }
    QString description() const override { return QStringLiteral("held save"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        heldSaveEntered = true;
        while (!letHeldSaveGo) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return failHeldSave ? seabass::gui::ChangeOutcome::failure(QStringLiteral("the held save failed"))
                            : seabass::gui::ChangeOutcome::success();
    }
};

// A save of `stick` started in the background as the Sync page will start
// it (#371): tagged `tag`, held writing until letHeldSaveGo. The session,
// or null when it did not start writing.
seabass::gui::LibraryEditSession *startHeldBackgroundSave(const fs::path &stick, const char *label, const QString &tag)
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    seabass::gui::LibraryEditSession *session =
        registry->openSession(libraryIdOf(stick), QString::fromLatin1(label), pathToQString(stick / "PIONEER"));
    heldSaveEntered = false;
    letHeldSaveGo = false;
    if (!session->stage(std::make_unique<HeldSaveChange>())) {
        return nullptr;
    }
    session->setBackgroundTag(tag);
    session->saveInBackground();
    if (!spinUntil([] { return heldSaveEntered.load(); })) {
        return nullptr;
    }
    return session;
}

// A backup whose archive goes onto another stick touches that stick too
// (#371): the stick it writes the backup to does not save, and is not
// ejected, until the backup is done. A third stick saves all along.
void aBackupKeepsTheStickItWritesToFromSaving()
{
    Fixture f;
    const fs::path stickC = f.root / "STICKC";
    makeStick(stickC);
    std::error_code ec;
    fs::create_directories(stickC / "Seabass Backups", ec);
    listTheSticks({f.stickA, f.stickB, stickC});
    StickJobs *jobs = StickJobs::instance();
    auto *backup = qobject_cast<StickBackupController *>(jobs->openBackup(f.pioneer(f.stickA), {}));
    {
        int previews = 0;
        const auto connection =
            QObject::connect(backup, &StickBackupController::previewChanged, [&previews] { ++previews; });
        backup->configure(QStringLiteral("STICKA"), f.pioneer(f.stickA), QString(),
                          pathToQString(stickC / "Seabass Backups"));
        spinUntil([&] { return previews > 0 && !backup->previewing(); });
        QObject::disconnect(connection);
    }
    backup->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup of stick A onto stick C runs");
    const QString saveC = QStringLiteral("Seabass is writing a backup to STICKC right now. Your changes stay staged; "
                                         "press Save when the backup is done, or cancel the backup.");
    const auto [errorC, writtenC] = stageAndSave(stickC, "STICKC", QStringLiteral("test:save-c"));
    expect(errorC == saveC && writtenC == 0, "stick C, which the backup goes to, does not save", errorC.toStdString());
    expect(padlockOf(stickC) == saveC, "its padlock says why", padlockOf(stickC).toStdString());
    const QString ejectC = EditSessionRegistry::instance()->ejectRefusal(pathToQString(stickC));
    expect(ejectC
               == QStringLiteral("Seabass is writing a backup to STICKC right now. Eject it when the backup is done, "
                                 "or cancel the backup."),
           "nor is it ejected", ejectC.toStdString());
    const auto [errorB, writtenB] = stageAndSave(f.stickB, "STICKB", QStringLiteral("test:save-b"));
    expect(errorB.isEmpty() && writtenB == 1, "stick B, untouched, saves", errorB.toStdString());
    expect(EditSessionRegistry::instance()->ejectRefusal(pathToQString(f.stickB)).isEmpty(), "and may go");
    letGo = true;
    spinUntil([&] { return !backup->busy() && !jobs->running(); });
    expect(EditSessionRegistry::instance()->ejectRefusal(pathToQString(stickC)).isEmpty(),
           "the backup done, stick C may go");
    closeSessions({&stickC});  // what the refused save left staged goes first
    const auto [errorAfter, writtenAfter] = stageAndSave(stickC, "STICKC", QStringLiteral("test:save-c2"));
    expect(errorAfter.isEmpty() && writtenAfter == 1, "and saves", errorAfter.toStdString());
    jobs->takeUnseen(backup);
    jobs->close(backup);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    closeSessions({&f.stickA, &f.stickB, &stickC});
    EditSessionRegistry::setStickRootOfFolderForTesting({});
}

bool rekordboxRuns(const std::string &name);

// A backup of stick A onto the drive at `archiveDrive` (its "Seabass
// Backups" folder), configured and started as its page does, held at its
// first read.
StickBackupController *startABackupOnto(Fixture &f, const fs::path &archiveDrive)
{
    StickJobs *jobs = StickJobs::instance();
    auto *backup = qobject_cast<StickBackupController *>(jobs->openBackup(f.pioneer(f.stickA), {}));
    int previews = 0;
    const auto connection = QObject::connect(backup, &StickBackupController::previewChanged, [&previews] { ++previews; });
    backup->configure(QStringLiteral("STICKA"), f.pioneer(f.stickA), QString(),
                      pathToQString(archiveDrive / "Seabass Backups"));
    spinUntil([&] { return previews > 0 && !backup->previewing(); });
    QObject::disconnect(connection);
    backup->backUp();
    return backup;
}

void closeTheBackup(StickBackupController *backup)
{
    StickJobs *jobs = StickJobs::instance();
    spinUntil([&] { return !backup->busy() && !jobs->running(); });
    jobs->takeUnseen(backup);
    jobs->close(backup);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
}

// The drive a backup writes to is held by where it is (#371), not only by
// its library: a twin of the stick backed up (an exact clone shares its
// id) is neither ejected nor formatted until the backup is done, and the
// drive is free again after it.
void theDriveABackupWritesToIsHeldByWhereItIs()
{
    Fixture f;
    const fs::path twin = f.root / "twin" / "STICKA";
    makeStick(twin);
    std::error_code ec;
    fs::create_directories(twin / "Seabass Backups", ec);
    expect(libraryIdOf(twin) == libraryIdOf(f.stickA), "the twin shares stick A's library id",
           libraryIdOf(twin).toStdString());
    listTheSticks({f.stickA, f.stickB, twin});
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    StickBackupController *backup = startABackupOnto(f, twin);
    expect(spinUntil([] { return held.load(); }), "the backup of stick A onto its twin runs");
    const QString eject = registry->ejectRefusal(pathToQString(twin));
    expect(eject
               == QStringLiteral("Seabass is writing a backup to STICKA right now. Eject it when the backup is done, "
                                 "or cancel the backup."),
           "the twin it writes to is not ejected", eject.toStdString());
    const QString format = registry->formatRefusal(pathToQString(twin));
    expect(format
               == QStringLiteral("Seabass is writing a backup to STICKA right now. Format it when the backup is done, "
                                 "or cancel the backup."),
           "nor formatted", format.toStdString());
    expect(registry->ejectRefusal(pathToQString(f.stickB)).isEmpty(), "stick B, untouched, may go");
    letGo = true;
    closeTheBackup(backup);
    expect(registry->ejectRefusal(pathToQString(twin)).isEmpty(), "the backup done, the twin may go",
           registry->ejectRefusal(pathToQString(twin)).toStdString());
    expect(registry->formatRefusal(pathToQString(twin)).isEmpty(), "and be formatted");
    closeSessions({&f.stickA, &f.stickB, &twin});
    EditSessionRegistry::setStickRootOfFolderForTesting({});
}

// The stick a backup writes to (#371): not formatted, and no write of any
// task (a clone onto it) lands there while the backup runs. Free again,
// to save to, eject and format, after a cancelled backup and after a
// failed one, not only after one that finished.
void theDriveABackupWritesToIsFreeAfterACancelAndAFailure()
{
    Fixture f;
    const fs::path stickC = f.root / "STICKC";
    makeStick(stickC);
    std::error_code ec;
    fs::create_directories(stickC / "Seabass Backups", ec);
    listTheSticks({f.stickA, f.stickB, stickC});
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString formatSentence = QStringLiteral("Seabass is writing a backup to STICKC right now. Format it when the "
                                                  "backup is done, or cancel the backup.");
    const auto free = [&](const char *after) {
        expect(registry->ejectRefusal(pathToQString(stickC)).isEmpty(), std::string("stick C may go ") + after,
               registry->ejectRefusal(pathToQString(stickC)).toStdString());
        expect(registry->formatRefusal(pathToQString(stickC)).isEmpty(), std::string("and be formatted ") + after);
        closeSessions({&stickC});
        const auto [error, written] = stageAndSave(stickC, "STICKC", QStringLiteral("test:save-c-after"));
        expect(error.isEmpty() && written == 1, std::string("and saves ") + after, error.toStdString());
        closeSessions({&stickC});
    };
    {
        StickBackupController *backup = startABackupOnto(f, stickC);
        expect(spinUntil([] { return held.load(); }), "the backup of stick A onto stick C runs");
        const QString format = registry->formatRefusal(pathToQString(stickC));
        expect(format == formatSentence, "stick C is not formatted", format.toStdString());
        seabass::gui::DirectWriteHold clone;
        clone.setActivity(QStringLiteral("clone"));
        const auto refused = clone.acquire({QStringLiteral("clone-onto-c")}, QStringLiteral("STICKC"), {},
                                           {pathToQString(stickC)});
        expect(refused.has_value(), "nor is a library copied onto it");
        clone.releaseNothingWritten();
        backup->cancel();
        spinUntil([&] { return !backup->busy(); });
        if (backup->pendingCancelDecision()) {
            backup->discardPartial();
        }
        closeTheBackup(backup);
        free("after a cancelled backup");
    }
    {
        // rekordbox is found running once the backup has the sticks: it
        // fails without reading anything.
        letGo = true;
        seabass::infrastructure::system::setProcessScanForTesting(&rekordboxRuns);
        StickBackupController *backup = startABackupOnto(f, stickC);
        spinUntil([&] { return !backup->busy(); });
        seabass::tests::assumeNothingElseRunning();
        expect(!backup->errorMessage().isEmpty(), "the backup failed", backup->errorMessage().toStdString());
        closeTheBackup(backup);
        free("after a failed backup");
    }
    closeSessions({&f.stickA, &f.stickB, &stickC});
    EditSessionRegistry::setStickRootOfFolderForTesting({});
}

// A backup of stick A whose archive goes onto stick C waits while C saves
// in the background (#371), saying so; and once a backup there is done, a
// check of that archive (which holds both sticks) runs once and lets go.
void aBackupWaitsForTheSaveOfTheStickItWritesTo()
{
    Fixture f;
    const fs::path stickC = f.root / "STICKC";
    makeStick(stickC);
    std::error_code ec;
    fs::create_directories(stickC / "Seabass Backups", ec);
    listTheSticks({f.stickA, f.stickB, stickC});
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    seabass::gui::LibraryEditSession *save = startHeldBackgroundSave(stickC, "STICKC", QStringLiteral("sync"));
    expect(save != nullptr, "stick C syncs in the background");
    QString said;
    const auto connection = QObject::connect(registry, &EditSessionRegistry::directWriteRefused,
                                             [&said](const QString &, const QString &message) { said = message; });
    StickBackupController *backup = startABackupOnto(f, stickC);
    QObject::disconnect(connection);
    expect(!backup->busy(), "the backup onto stick C does not start");
    expect(said.contains(QStringLiteral("syncing cue points on")), "and says what runs there", said.toStdString());
    letHeldSaveGo = true;
    spinUntil([&] { return !save->writing(); });
    closeSessions({&stickC});
    letGo = true;
    backup->backUp();
    spinUntil([&] { return !backup->busy() && !StickJobs::instance()->running(); });
    expect(backup->errorMessage().isEmpty(), "the backup runs once C is done", backup->errorMessage().toStdString());
    backup->verify();
    spinUntil([&] { return !backup->busy(); });
    expect(backup->errorMessage().isEmpty(), "the check of the archive on C runs", backup->errorMessage().toStdString());
    expect(registry->ejectRefusal(pathToQString(stickC)).isEmpty(), "and lets C go");
    expect(registry->heldLibraries() == 0, "nothing is held after it");
    closeTheBackup(backup);
    closeSessions({&f.stickA, &f.stickB, &stickC});
    EditSessionRegistry::setStickRootOfFolderForTesting({});
}

// Managing the backups on a drive (deleting or compacting one), not
// writing a backup, holds the drive by where it is too (#371), and Eject
// and Format name that task, not "a backup".
void managingBackupsOnADriveIsNamedAsSuch()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString c = pathToQString(f.root / "STICKC");
    const auto check = [&](const QString &purpose, const QString &eject, const QString &format) {
        seabass::gui::DirectWriteHold hold;
        hold.setJobPlaces(purpose, {c}, QStringLiteral("STICKC"));
        expect(!hold.acquire({QStringLiteral("manage-") + purpose}, QStringLiteral("STICKA")).has_value(),
               "the task holds the drive");
        expect(registry->ejectRefusal(c) == eject, "Eject names " + purpose.toStdString(),
               registry->ejectRefusal(c).toStdString());
        expect(registry->formatRefusal(c) == format, "Format names " + purpose.toStdString(),
               registry->formatRefusal(c).toStdString());
        hold.release();
        expect(registry->ejectRefusal(c).isEmpty() && registry->formatRefusal(c).isEmpty(), "and frees it after");
    };
    check(QStringLiteral("archive-delete"),
          QStringLiteral("Seabass is deleting a backup on STICKC right now. Eject it when that is done."),
          QStringLiteral("Seabass is deleting a backup on STICKC right now. Format it when that is done."));
    check(QStringLiteral("archive-compact"),
          QStringLiteral("Seabass is compacting a backup on STICKC right now. Eject it when that is done."),
          QStringLiteral("Seabass is compacting a backup on STICKC right now. Format it when that is done."));
}

// The bar's words for a long save in the background (#371), from one
// table: what runs, and how it ended, whole, in part, failed, cancelled or
// with its stick pulled, each with what happened, why and what next.
void theBarSaysWhatALongSaveDoesAndHowItEnded()
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString blue = QStringLiteral("USB Stick BLUE");
    const auto said = [&](const QString &tag, const QString &want) {
        const QString got = registry->backgroundSaveSummary(tag, blue);
        expect(got == want, "the bar row of " + tag.toStdString(), got.toStdString());
    };
    said(QStringLiteral("sync"), QStringLiteral("Syncing cue points on USB Stick BLUE. Do not remove the stick."));
    said(QStringLiteral("rekordbox-export-sync"),
         QStringLiteral("Syncing the rekordbox export to Engine DJ on USB Stick BLUE. Do not remove the stick."));
    said(QStringLiteral("beat-grids"),
         QStringLiteral("Copying beat grids and waveforms on USB Stick BLUE. Do not remove the stick."));
    said(QStringLiteral("dedup"), QStringLiteral("Cleaning up duplicates on USB Stick BLUE. Do not remove the stick."));
    expect(registry->backgroundSaveSummary(QStringLiteral("sync"), QString())
               == QStringLiteral("Syncing cue points on the stick. Do not remove the stick."),
           "a stick with no name");
    expect(registry->backgroundSaveCloseQuestion(QStringLiteral("sync"), blue)
               == QStringLiteral("Seabass is syncing cue points on USB Stick BLUE. Close the window when the sync is "
                                 "done, or stop it now?"),
           "the close question of a Sync", registry->backgroundSaveCloseQuestion(QStringLiteral("sync"), blue).toStdString());
    expect(registry->backgroundSaveCloseQuestion(QStringLiteral("beat-grids"), blue)
               == QStringLiteral("Seabass is copying beat grids and waveforms on USB Stick BLUE. Close the window when "
                                 "the copy of beat grids and waveforms is done, or stop it now?"),
           "the close question of beat grids",
           registry->backgroundSaveCloseQuestion(QStringLiteral("beat-grids"), blue).toStdString());
    expect(registry->backgroundSaveStopping(QStringLiteral("sync")) == QStringLiteral("Stopping after this item..."),
           "a Sync stops after the item in hand");
    expect(registry->backgroundSaveStopping(QStringLiteral("dedup")) == QStringLiteral("Stopping after this group..."),
           "a clean-up after the group");
    expect(registry->backgroundSavePage(QStringLiteral("sync")) == QStringLiteral("Sync Cue Points")
               && registry->backgroundSavePage(QStringLiteral("rekordbox-export-sync"))
                      == QStringLiteral("Sync after rekordbox Export")
               && registry->backgroundSavePage(QStringLiteral("beat-grids")) == QStringLiteral("Beat Grids & Waveforms"),
           "the pages are named as the user knows them");

    const QVariantMap base{{"unit", QStringLiteral("cue points")}, {"verb", QStringLiteral("synced")},
                           {"backgroundTag", QStringLiteral("sync")}};
    const auto with = [&](std::initializer_list<std::pair<const char *, QVariant>> more) {
        QVariantMap m = base;
        for (const auto &[key, value] : more) {
            m[QLatin1String(key)] = value;
        }
        return m;
    };
    const auto result = [&](const QVariantMap &summary, bool pulled, bool staged, const QString &kind,
                            const QString &text, bool interrupted = false) {
        const QVariantMap r = EditSessionRegistry::backgroundSaveResult(summary, blue, pulled, staged, interrupted);
        expect(r.value("kind").toString() == kind, "kind " + kind.toStdString(), r.value("kind").toString().toStdString());
        expect(r.value("text").toString() == text, "the line for " + kind.toStdString(),
               r.value("text").toString().toStdString());
    };
    result(with({{"written", 120}, {"total", 120}}), false, false, QStringLiteral("whole"),
           QStringLiteral("120 cue points synced on USB Stick BLUE."));
    result(with({{"written", 1}, {"total", 1}}), false, false, QStringLiteral("whole"),
           QStringLiteral("1 cue point synced on USB Stick BLUE."));
    result(with({{"written", 118}, {"total", 120}, {"skipped", 2}}), false, false, QStringLiteral("partial"),
           QStringLiteral("118 of 120 cue points synced on USB Stick BLUE. 2 were skipped. Show details says why."));
    result(with({{"written", 120}, {"total", 120}, {"notes", QStringLiteral("Analysis copied along.")}}), false, false,
           QStringLiteral("partial"),
           QStringLiteral("120 cue points synced on USB Stick BLUE. Show details says more."));
    result(with({{"written", 0}, {"total", 120}, {"rolledBack", true},
                 {"error", QStringLiteral("The Engine DJ database could not be opened: disk I/O error")}}),
           false, true, QStringLiteral("failed"),
           QStringLiteral("The sync on USB Stick BLUE did not finish. The Engine DJ database could not be opened: disk "
                          "I/O error. Nothing on the stick changed, and the changes are still staged. Open Sync Cue "
                          "Points to save again, or discard them there."));
    result(with({{"written", 40}, {"total", 120}, {"cancelled", true}}), false, true, QStringLiteral("cancelled"),
           QStringLiteral("The sync on USB Stick BLUE was cancelled. 40 cue points synced before it stopped, and the "
                          "rest is still staged. Open Sync Cue Points to save it, or discard the rest."));
    result(with({{"written", 0}, {"total", 120}, {"cancelled", true}}), false, true, QStringLiteral("cancelled"),
           QStringLiteral("The sync on USB Stick BLUE was cancelled before anything was written. The changes are "
                          "still staged. Open Sync Cue Points to save them, or discard them."));
    result(with({{"written", 120}, {"total", 120}, {"cancelled", true}}), false, false, QStringLiteral("cancelled"),
           QStringLiteral("The sync on USB Stick BLUE was cancelled. 120 cue points synced before it stopped."));
    result(with({{"written", 40}, {"total", 120}, {"error", QStringLiteral("The stick could not be written")}}), true,
           true, QStringLiteral("pulled"),
           QStringLiteral("USB Stick BLUE was removed during the sync. It stopped with: The stick could not be "
                          "written. What was saved before it went is kept, and the rest is still staged. Plug it back "
                          "in and press Save on Sync Cue Points."));
    // What a pull mid-write really leaves (#371 review): the save failed, it
    // could not be rolled back on a stick that is gone, part of it may be
    // there. Not "nothing changed".
    const QVariantMap cutOff = with({{"written", 0}, {"total", 120}, {"rolledBack", false},
                                     {"error", QStringLiteral("The stick could not be written")}});
    result(cutOff, true, true, QStringLiteral("pulled"),
           QStringLiteral("USB Stick BLUE was removed during the sync, partway through. It stopped with: The stick "
                          "could not be written. Part of it may be on the stick. Plug it back in and open Sync Cue Points: it offers to put the stick back as it was, and "
                          "Save there writes the rest."),
           true);
    result(cutOff, false, true, QStringLiteral("failed"),
           QStringLiteral("The sync on USB Stick BLUE did not finish. The stick could not be written. Part of it may be "
                          "on the stick. Open Sync Cue Points: it offers to put the stick back as it was, and Save "
                          "there writes the rest."),
           true);
    // Pulled before anything was written: nothing to undo.
    result(cutOff, true, true, QStringLiteral("pulled"),
           QStringLiteral("USB Stick BLUE was removed during the sync. It stopped with: The stick could not be "
                          "written. Nothing was written, and the changes are still staged. Plug it back in and press "
                          "Save on Sync Cue Points."));
    // Pulled with no error of its own (cancelled as it went): no reason
    // made up.
    result(with({{"written", 0}, {"total", 120}, {"cancelled", true}}), true, true, QStringLiteral("pulled"),
           QStringLiteral("USB Stick BLUE was removed during the sync. Nothing was written, and the changes are still "
                          "staged. Plug it back in and press Save on Sync Cue Points."));
    // The save's own error is the pull itself: said once.
    result(with({{"written", 0}, {"total", 120},
                 {"error", QStringLiteral("USB Stick BLUE was removed; nothing was changed.")}}),
           true, true, QStringLiteral("pulled"),
           QStringLiteral("USB Stick BLUE was removed during the sync. Nothing was written, and the changes are still "
                          "staged. Plug it back in and press Save on Sync Cue Points."));
    // An error of its own that only mentions something removed: kept.
    result(with({{"written", 0}, {"total", 120},
                 {"error", QStringLiteral("No playlist with id=7 any more (it was removed since it was looked up)")}}),
           true, true, QStringLiteral("pulled"),
           QStringLiteral("USB Stick BLUE was removed during the sync. It stopped with: No playlist with id=7 any more "
                          "(it was removed since it was looked up). Nothing was written, and the changes are still "
                          "staged. Plug it back in and press Save on Sync Cue Points."));
    // Every item there already: said as SaveSummary.js says it.
    result(with({{"written", 0}, {"total", 0}, {"alreadyDone", 3}}), false, false, QStringLiteral("whole"),
           QStringLiteral("3 cue points already there on USB Stick BLUE, nothing synced."));
}

// Beat Grids & Waveforms saves three kinds of batch in the background
// (#371 review 8): a copy, Restore Engine's Analysis and Let the Player
// Analyse Again. Each is said as what it does, on the row, in the close
// question, in its lines and refusals, and opens the same page again.
void eachBeatGridActionIsSaidAsWhatItDoes()
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString blue = QStringLiteral("USB Stick BLUE");
    const QString restore = QStringLiteral("beat-grids-restore");
    const QString reanalyse = QStringLiteral("beat-grids-reanalyse");
    for (const QString &tag : {restore, reanalyse}) {
        expect(EditSessionRegistry::barReportsSave(tag), "the bar reports " + tag.toStdString());
        expect(registry->backgroundSavePage(tag) == QStringLiteral("Beat Grids & Waveforms"),
               "its page is Beat Grids & Waveforms", registry->backgroundSavePage(tag).toStdString());
    }
    const auto same = [](const QString &got, const QString &want, const std::string &what) {
        expect(got == want, what, got.toStdString());
    };
    same(registry->backgroundSaveSummary(restore, blue),
         QStringLiteral("Restoring Engine's analysis on USB Stick BLUE. Do not remove the stick."), "the restore's row");
    same(registry->backgroundSaveSummary(reanalyse, blue),
         QStringLiteral("Leaving tracks for the player to analyse again on USB Stick BLUE. Do not remove the stick."),
         "the row of Let the Player Analyse Again");
    same(registry->backgroundSaveCloseQuestion(restore, blue),
         QStringLiteral("Seabass is restoring Engine's analysis on USB Stick BLUE. Close the window when the restore "
                        "of Engine's analysis is done, or stop it now?"),
         "the restore's close question");
    same(registry->backgroundSaveCloseQuestion(reanalyse, blue),
         QStringLiteral("Seabass is leaving tracks for the player to analyse again on USB Stick BLUE. Close the "
                        "window when the change for the player to analyse again is done, or stop it now?"),
         "the close question of Let the Player Analyse Again");
    const auto line = [&](const QString &tag, const QString &verb) {
        const QVariantMap summary{{"unit", QStringLiteral("tracks")}, {"verb", verb}, {"backgroundTag", tag},
                                  {"written", 40}, {"total", 200}, {"cancelled", true}};
        return EditSessionRegistry::backgroundSaveResult(summary, blue, false, true, false).value("text").toString();
    };
    same(line(restore, QStringLiteral("given back Engine's analysis")),
         QStringLiteral("The restore of Engine's analysis on USB Stick BLUE was cancelled. 40 tracks given back "
                        "Engine's analysis before it stopped, and the rest is still staged. Open Beat Grids & "
                        "Waveforms to save it, or discard the rest."),
         "the restore's cancelled line");
    same(line(reanalyse, QStringLiteral("left for the player to analyse")),
         QStringLiteral("The change for the player to analyse again on USB Stick BLUE was cancelled. 40 tracks left "
                        "for the player to analyse before it stopped, and the rest is still staged. Open Beat Grids & "
                        "Waveforms to save it, or discard the rest."),
         "the cancelled line of Let the Player Analyse Again");
    same(EditSessionRegistry::backgroundSaveDoing(restore), QStringLiteral("restoring Engine's analysis on"),
         "the restore in refusals");
    same(EditSessionRegistry::backgroundSaveDoing(reanalyse),
         QStringLiteral("leaving tracks for the player to analyse again on"),
         "Let the Player Analyse Again in refusals");
}

// A long save in the background leaves how it ended on the bar (#371),
// with or without its page: kept until Close. A cancelled one leaves the
// rest staged, which the bar can discard. A pulled stick is said on the
// bar, not in the window's modal notice, and is not run again.
void aLongSaveLeavesItsResultOnTheBar()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString id = libraryIdOf(f.stickB);
    const auto results = [registry] { return registry->backgroundResults(); };
    // The lines earlier cases left, closed.
    for (const QVariant &line : results()) {
        registry->dismissBackgroundResult(line.toMap().value("id").toInt());
    }
    {
        seabass::gui::LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("STICKB"), f.pioneer(f.stickB));
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:whole"))), "a change on B");
        session->setBackgroundTag(QStringLiteral("sync"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        spinUntil([&] { return finished.count() > 0; });
        const QVariantList now = results();
        expect(now.size() == 1, "one line on the bar", std::to_string(now.size()));
        const QVariantMap line = now.value(0).toMap();
        expect(line.value("kind").toString() == QStringLiteral("whole"), "a whole save",
               line.value("kind").toString().toStdString());
        expect(line.value("text").toString() == QStringLiteral("1 thing written on USB Stick STICKB."), "its line",
               line.value("text").toString().toStdString());
        expect(line.value("page").toString() == QStringLiteral("Sync Cue Points") && line.value("tag") == "sync"
                   && line.value("libraryId").toString() == id,
               "with its page, tag and stick");
        registry->dismissBackgroundResult(line.value("id").toInt());
        expect(results().isEmpty(), "Close takes it off");
        closeSessions({&f.stickB});
    }
    {
        seabass::gui::LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("STICKB"), f.pioneer(f.stickB));
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:dedup"))), "a change on B");
        session->setBackgroundTag(QStringLiteral("dedup"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        spinUntil([&] { return finished.count() > 0; });
        expect(results().isEmpty(), "a clean-up keeps its own report");
        expect(registry->longBackgroundSaves().isEmpty(), "and its own close question");
        session->setBackgroundTag({});
        closeSessions({&f.stickB});
    }
    {
        seabass::gui::LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("STICKB"), f.pioneer(f.stickB));
        heldSaveEntered = false;
        letHeldSaveGo = false;
        expect(session->stage(std::make_unique<HeldSaveChange>()), "a held change");
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:after"))), "and one after it");
        session->setBackgroundTag(QStringLiteral("sync"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        expect(spinUntil([] { return heldSaveEntered.load(); }), "the save writes");
        expect(results().isEmpty(), "no line while it runs");
        expect(registry->longBackgroundSaves().size() == 1, "the window's close asks about it",
               std::to_string(registry->longBackgroundSaves().size()));
        session->cancelWrite();
        letHeldSaveGo = true;
        spinUntil([&] { return finished.count() > 0; });
        const QVariantMap line = results().value(0).toMap();
        expect(line.value("kind").toString() == QStringLiteral("cancelled") && line.value("staged").toBool(),
               "cancelled, the rest staged", line.value("text").toString().toStdString());
        // The rest discarded on its page, and the same id staged again (ids
        // are keyed on what they change, #371 review round 2): a new
        // staging, not the save's rest.
        session->discard();
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:after"))), "test:after again");
        const QVariantMap again = results().value(0).toMap();
        expect(again.value("id").toInt() == line.value("id").toInt(), "the same line");
        expect(!again.value("staged").toBool(), "a change staged again under its id is not the rest",
               again.value("text").toString().toStdString());
        // And another page's edit staged since (#371 review): the line has
        // nothing of its own left, and its Discard the rest leaves that
        // edit alone.
        session->discard();
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("addcue:browse-edit"))),
               "a Browse edit staged later");
        const QVariantMap later = results().value(0).toMap();
        expect(!later.value("staged").toBool(), "the line no longer counts it as its rest",
               later.value("text").toString().toStdString());
        registry->discardBackgroundRest(later.value("id").toInt());
        expect(session->pendingIds() == QStringList{QStringLiteral("addcue:browse-edit")},
               "Discard the rest keeps the Browse edit", session->pendingIds().join(QLatin1Char(',')).toStdString());
        session->discard();
        closeSessions({&f.stickB});
    }
    {
        // The rest still the save's own: Discard the rest takes only that.
        seabass::gui::LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("STICKB"), f.pioneer(f.stickB));
        heldSaveEntered = false;
        letHeldSaveGo = false;
        expect(session->stage(std::make_unique<HeldSaveChange>()), "a held change");
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:rest"))), "and its rest");
        session->setBackgroundTag(QStringLiteral("sync"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        expect(spinUntil([] { return heldSaveEntered.load(); }), "the save writes");
        session->cancelWrite();
        letHeldSaveGo = true;
        spinUntil([&] { return finished.count() > 0; });
        const QVariantMap line = results().value(0).toMap();
        expect(line.value("staged").toBool(), "its rest is staged");
        QSignalSpy discarded(session, &seabass::gui::LibraryEditSession::changesDiscarded);
        registry->discardBackgroundRest(line.value("id").toInt());
        expect(!session->dirty(), "Discard the rest discards it");
        expect(discarded.count() == 1, "and tells the pages, as a discard does");
        expect(results().isEmpty(), "and takes the line off");
        closeSessions({&f.stickB});
    }
    {
        // A failed save whose stick is reported gone only afterwards: the
        // line says the stick went, and no modal notice is raised as well.
        seabass::gui::LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("STICKB"), f.pioneer(f.stickB));
        expect(session->stage(std::make_unique<FailingChange>()), "a change that fails");
        session->setBackgroundTag(QStringLiteral("sync"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        spinUntil([&] { return finished.count() > 0; });
        expect(results().value(0).toMap().value("kind").toString() == QStringLiteral("failed"), "it failed",
               results().value(0).toMap().value("text").toString().toStdString());
        registry->onStickRemoved(id, QStringLiteral("STICKB"));
        expect(registry->stickRemovedSession() == nullptr, "the bar says it, not a modal notice");
        expect(results().value(0).toMap().value("kind").toString() == QStringLiteral("pulled"),
               "the line says the stick went", results().value(0).toMap().value("text").toString().toStdString());
        // And why the save failed: the pull may not have been the reason
        // (#371 review, z8 SHOULD).
        expect(results().value(0).toMap().value("text").toString().contains(QStringLiteral("The stick could not be written")),
               "and keeps the save's own error", results().value(0).toMap().value("text").toString().toStdString());
        registry->dismissBackgroundResult(results().value(0).toMap().value("id").toInt());
        registry->onStickReturned(id, QStringLiteral("hardware"), pathToQString(f.stickB));
        session->discard();
        closeSessions({&f.stickB});
    }
    {
        // A failed line left on the bar, and later a Browse edit staged and
        // the stick pulled (#371 review round 2): that pull is not the
        // save's. The notice is raised for the edit, and the line stays as
        // it was.
        seabass::gui::LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("STICKB"), f.pioneer(f.stickB));
        expect(session->stage(std::make_unique<FailingChange>()), "a change that fails");
        session->setBackgroundTag(QStringLiteral("sync"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        spinUntil([&] { return finished.count() > 0; });
        session->discard();
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("addcue:browse-edit"))),
               "a Browse edit staged later");
        registry->onStickRemoved(id, QStringLiteral("STICKB"));
        expect(registry->stickRemovedSession() == session, "the notice is raised for the Browse edit");
        expect(results().value(0).toMap().value("kind").toString() == QStringLiteral("failed"), "the line stays failed",
               results().value(0).toMap().value("text").toString().toStdString());
        registry->dismissBackgroundResult(results().value(0).toMap().value("id").toInt());
        registry->onStickReturned(id, QStringLiteral("hardware"), pathToQString(f.stickB));
        session->discard();
        closeSessions({&f.stickB});
    }
    {
        // Pulled while the save still waits for the stick's background
        // reads (#229): it has written nothing and waits for the stick to
        // come back, so the notice, with its question about the stick that
        // returns, is raised; the row says the wait.
        auto &prefetch = seabass::application::PrefetchRegistry::instance();
        seabass::application::CancellationToken readCancel;
        int reader = 0;
        auto ticket = prefetch.begin(seabass::pathToUtf8(f.stickB / "PIONEER"), readCancel, &reader, "test", nullptr);
        expect(ticket.admitted(), "a background read of B");
        seabass::gui::LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("STICKB"), f.pioneer(f.stickB));
        heldSaveEntered = false;
        letHeldSaveGo = false;
        expect(session->stage(std::make_unique<HeldSaveChange>()), "a held change");
        session->setBackgroundTag(QStringLiteral("sync"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        for (int i = 0; i < 3; ++i) {
            spinABit();
        }
        expect(session->writing() && !heldSaveEntered && !session->writeStarted(), "it waits for the read");
        prefetch.stickGone(seabass::pathToUtf8(f.stickB));
        registry->onStickRemoved(id, QStringLiteral("STICKB"));
        expect(registry->stickRemovedSession() == session, "the notice, during the wait");
        expect(spinUntil([&] { return session->writeLabel().contains(QStringLiteral("was removed. Nothing was changed")); }),
               "the save says it waits for the stick", session->writeLabel().toStdString());
        session->cancelWrite();
        ticket.release();
        spinUntil([&] { return finished.count() > 0; });
        prefetch.stickBack(seabass::pathToUtf8(f.stickB), {}, true);
        registry->onStickReturned(id, QStringLiteral("hardware"), pathToQString(f.stickB));
        for (const QVariant &l : results()) {
            registry->dismissBackgroundResult(l.toMap().value("id").toInt());
        }
        session->discard();
        closeSessions({&f.stickB});
    }
    {
        // A modal save of the stick later drops the old line.
        seabass::gui::LibraryEditSession *session =
            registry->openSession(id, QStringLiteral("STICKB"), f.pioneer(f.stickB));
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:bg"))), "a change");
        session->setBackgroundTag(QStringLiteral("sync"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        spinUntil([&] { return finished.count() > 0; });
        expect(results().size() == 1, "a line");
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:modal"))), "another change");
        session->setBackgroundTag({});
        session->save();
        spinUntil([&] { return finished.count() > 1; });
        expect(results().isEmpty(), "the modal save of the stick takes the old line off");
        closeSessions({&f.stickB});
    }
    {
        seabass::gui::LibraryEditSession *session = startHeldBackgroundSave(f.stickB, "STICKB", QStringLiteral("sync"));
        expect(session != nullptr, "a Sync saves B");
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        expect(session->property("writeStarted").toBool(), "it writes");
        registry->onStickRemoved(id, QStringLiteral("STICKB"));
        expect(registry->stickRemovedSession() == nullptr, "no modal notice over the window: the bar says it");
        letHeldSaveGo = true;
        spinUntil([&] { return finished.count() > 0; });
        const QVariantMap line = results().value(0).toMap();
        expect(line.value("kind").toString() == QStringLiteral("pulled"), "the bar says the stick went",
               line.value("text").toString().toStdString());
        expect(line.value("text").toString().startsWith(QStringLiteral("USB Stick STICKB was removed during the sync")),
               "in words", line.value("text").toString().toStdString());
        expect(!session->writing(), "and nothing runs again by itself");
        registry->dismissBackgroundResult(line.value("id").toInt());
        registry->onStickReturned(id, QStringLiteral("hardware"), pathToQString(f.stickB));
        closeSessions({&f.stickB});
    }
}

// Per stick, not one job for the whole window (#371): a save of stick B in
// the background goes through while stick A is backed up, and while a
// backup of stick A is refused by a Sync saving A, a backup of stick B
// starts beside it.
// A copy of a stick (Duplicate Stick) whose beat grids are being copied in
// the background (#371): refused, naming that save, until it is done. A
// copy of another stick goes on.
void aCopyFromAStickWaitsForItsBeatGridsSave()
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    Fixture f;
    seabass::gui::LibraryEditSession *session = startHeldBackgroundSave(f.stickA, "STICKA", QStringLiteral("beat-grids"));
    expect(session != nullptr, "beat grids of A copy in the background");
    const QString said = registry->copyFromRefusal(libraryIdOf(f.stickA), pathToQString(f.stickA));
    expect(said.contains(QStringLiteral("copying beat grids and waveforms on")), "a copy from A waits, naming it",
           said.toStdString());
    expect(registry->copyFromRefusal(libraryIdOf(f.stickB), pathToQString(f.stickB)).isEmpty(),
           "a copy from B goes on");
    QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
    letHeldSaveGo = true;
    spinUntil([&] { return finished.count() > 0; });
    expect(registry->copyFromRefusal(libraryIdOf(f.stickA), pathToQString(f.stickA)).isEmpty(),
           "and from A once it is done");
    for (const QVariant &l : registry->backgroundResults()) {
        registry->dismissBackgroundResult(l.toMap().value("id").toInt());
    }
    closeSessions({&f.stickA});
}

void aBackgroundSaveWaitsOnlyForItsOwnStick()
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    StickJobs *jobs = StickJobs::instance();
    {
        Fixture f;
        StickBackupController *backup = f.open(f.stickA, "STICKA");
        backup->backUp();
        expect(spinUntil([] { return held.load(); }), "the backup of stick A runs");
        seabass::gui::LibraryEditSession *session =
            registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), f.pioneer(f.stickB));
        expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:bg-b"))), "a change on B");
        session->setBackgroundTag(QStringLiteral("sync"));
        QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
        session->saveInBackground();
        spinUntil([&] { return finished.count() > 0; });
        const QVariantMap summary = finished.isEmpty() ? QVariantMap() : finished.takeFirst().at(0).toMap();
        expect(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1,
               "B's Sync saves in the background beside A's backup", summary.value("error").toString().toStdString());
        letGo = true;
        spinUntil([&] { return !backup->busy() && !jobs->running(); });
        jobs->takeUnseen(backup);
        jobs->close(backup);
        spinUntil([jobs] { return jobs->countForTesting() == 0; });
        closeSessions({&f.stickA, &f.stickB});
    }
    {
        Fixture f;
        letGo = true;
        seabass::gui::LibraryEditSession *syncA = startHeldBackgroundSave(f.stickA, "STICKA", QStringLiteral("sync"));
        expect(syncA != nullptr, "a Sync of stick A saves in the background");
        const QString busy = QStringLiteral("Seabass is syncing cue points on STICKA right now. Wait for it, or press "
                                            "Cancel on the bar at the bottom of the window.");
        QSignalSpy refused(registry, &EditSessionRegistry::directWriteRefused);
        StickBackupController *backupA = f.open(f.stickA, "STICKA");
        backupA->backUp();
        spinABit();
        expect(!backupA->busy() && !jobs->running(), "a backup of stick A does not start");
        const QString said = refused.isEmpty() ? QString() : refused.front().at(1).toString();
        expect(said == busy + QStringLiteral(" Nothing was written."), "refused naming the Sync", said.toStdString());
        const QString eject = registry->ejectRefusal(pathToQString(f.stickA));
        expect(eject
                   == QStringLiteral("USB Stick STICKA is not ejected: Seabass is syncing cue points on it. Eject it "
                                     "when it is done, or press Cancel on the bar at the bottom of the window first."),
               "Eject of stick A says what runs", eject.toStdString());
        QSignalSpy writeRefused(syncA, &seabass::gui::LibraryEditSession::writeRefused);
        expect(!syncA->stage(std::make_unique<NothingChange>(QStringLiteral("test:more-a"))), "nothing more is staged");
        const QString notChanged = writeRefused.isEmpty() ? QString() : writeRefused.front().at(0).toString();
        expect(notChanged
                   == QStringLiteral("Not changed: Seabass is syncing cue points on USB Stick STICKA and writes one "
                                     "change at a time. Try again when it is done, or press Cancel on the bar at the "
                                     "bottom of the window."),
               "a stage on stick A says why", notChanged.toStdString());
        const QString closing = registry->passiveWriteCloseText();
        expect(closing
                   == QStringLiteral("Seabass is syncing cue points on USB Stick STICKA. The window stays open until "
                                     "it is done. Close it then, or press Cancel on the bar at the bottom of the "
                                     "window first."),
               "closing the window says what runs", closing.toStdString());
        jobs->close(backupA);
        spinUntil([jobs] { return jobs->countForTesting() == 0; });
        letGo = false;
        held = false;
        StickBackupController *backupB = f.open(f.stickB, "STICKB");
        backupB->backUp();
        expect(spinUntil([] { return held.load(); }), "a backup of stick B starts beside A's Sync");
        expect(registry->ejectRefusal(pathToQString(f.stickA)).startsWith(QStringLiteral("USB Stick STICKA")),
               "A still waits for its own Sync");
        letGo = true;
        spinUntil([&] { return !backupB->busy() && !jobs->running(); });
        jobs->takeUnseen(backupB);
        jobs->close(backupB);
        letHeldSaveGo = true;
        spinUntil([&] { return !syncA->writing(); });
        spinUntil([jobs] { return jobs->countForTesting() == 0; });
        closeSessions({&f.stickA, &f.stickB});
    }
    {
        // The two other long saves say what they are.
        Fixture f;
        struct Tagged
        {
            const char *tag;
            const char *doing;
        };
        for (const Tagged &t : {Tagged{"rekordbox-export-sync", "syncing the rekordbox export to Engine DJ on"},
                                Tagged{"beat-grids", "copying beat grids and waveforms on"}}) {
            seabass::gui::LibraryEditSession *session =
                startHeldBackgroundSave(f.stickA, "STICKA", QString::fromLatin1(t.tag));
            expect(session != nullptr, std::string(t.tag) + " saves in the background");
            const QString eject = registry->ejectRefusal(pathToQString(f.stickA));
            const QString want = QStringLiteral("USB Stick STICKA is not ejected: Seabass is %1 it. Eject it when it "
                                                "is done, or press Cancel on the bar at the bottom of the window first.")
                                     .arg(QString::fromLatin1(t.doing));
            expect(eject == want, std::string(t.tag) + ": Eject says what runs", eject.toStdString());
            letHeldSaveGo = true;
            spinUntil([&] { return session && !session->writing(); });
            closeSessions({&f.stickA});  // once per open
        }
    }
    expect(registry->holdingActivity().isEmpty() && !jobs->running(), "nothing is left held",
           registry->holdingActivity().toStdString());
}

// A change that writes the stick's Engine m.db the way a long save does:
// mid-transaction, its changed pages spilled into m.db and the originals in
// a live journal, holding the lock until the test lets it go (#371).
std::atomic<bool> spillEntered{false};
std::atomic<bool> letSpillGo{false};
class SpillingChange : public seabass::gui::PendingChange
{
public:
    explicit SpillingChange(fs::path db) : m_db(std::move(db)) {}
    QString id() const override { return QStringLiteral("test:spilling-save"); }
    QString description() const override { return QStringLiteral("spilling save"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        sqlite3 *handle = nullptr;
        if (sqlite3_open(seabass::pathToUtf8(m_db).c_str(), &handle) != SQLITE_OK) {
            sqlite3_close(handle);
            return seabass::gui::ChangeOutcome::failure(QStringLiteral("could not open m.db"));
        }
        sqlite3_busy_timeout(handle, 10000);
        const auto run = [handle](const char *sql) { return sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
        const bool begun = run("PRAGMA journal_mode=DELETE") && run("PRAGMA cache_size=1") && run("PRAGMA cache_spill=1")
            && run("BEGIN EXCLUSIVE") && run("UPDATE Track SET title = 'SAVED IN THE BACKGROUND', path = hex(randomblob(400))");
        spillEntered = true;
        while (!letSpillGo) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const bool committed = begun && run("COMMIT");
        sqlite3_close(handle);
        return committed ? seabass::gui::ChangeOutcome::success()
                         : seabass::gui::ChangeOutcome::failure(QStringLiteral("the spilling save did not commit"));
    }

private:
    fs::path m_db;
};

// A save that commits a little to m.db again and again, as a direct save
// of many tracks does, until quietened, and then stays running.
std::atomic<int> trickled{0};
std::atomic<bool> trickling{false};
std::atomic<bool> letTrickleGo{false};
class TricklingChange : public seabass::gui::PendingChange
{
public:
    explicit TricklingChange(fs::path db) : m_db(std::move(db)) {}
    QString id() const override { return QStringLiteral("test:trickling-save"); }
    QString description() const override { return QStringLiteral("trickling save"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        sqlite3 *handle = nullptr;
        bool ok = sqlite3_open(seabass::pathToUtf8(m_db).c_str(), &handle) == SQLITE_OK;
        const auto run = [handle](const char *sql) { return sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
        ok = ok && sqlite3_busy_timeout(handle, 10000) == SQLITE_OK && run("PRAGMA journal_mode=WAL");
        while (!letTrickleGo) {
            if (trickling) {
                ok = ok && run("UPDATE Track SET title = 'TRICKLED ' || hex(randomblob(4))");
                ++trickled;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        sqlite3_close(handle);
        return ok ? seabass::gui::ChangeOutcome::success()
                  : seabass::gui::ChangeOutcome::failure(QStringLiteral("the trickling save failed"));
    }

private:
    fs::path m_db;
};

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// A change that reads another stick's library when it is saved, as an
// exported track does (#371), held inside its apply() until let go when it
// has a gate.
struct ReadGate
{
    std::atomic<bool> entered{false};
    std::atomic<bool> go{false};
};
class ReadsLibraryChange : public seabass::gui::PendingChange
{
public:
    ReadsLibraryChange(QString id, QStringList reads, std::shared_ptr<ReadGate> gate = {}, SourceStick from = {},
                       fs::path writes = {})
        : m_id(std::move(id)), m_reads(std::move(reads)), m_gate(std::move(gate)), m_from(std::move(from)),
          m_writes(std::move(writes))
    {
    }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &) const override
    {
        return m_writes.empty() ? std::vector<seabass::gui::BackupTarget>{}
                                : std::vector<seabass::gui::BackupTarget>{{seabass::pathToUtf8(m_writes), "Test edit"}};
    }
    SourceStick sourceStick() const override { return m_from; }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("copy with its analysis"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    QStringList sourcePaths() const override { return m_reads; }
    QStringList libraryReadPaths() const override { return m_reads; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        if (m_gate) {
            m_gate->entered = true;
            while (!m_gate->go) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_id;
    QStringList m_reads;
    std::shared_ptr<ReadGate> m_gate;
    SourceStick m_from;
    fs::path m_writes;
};

QVariantMap lastSaveSummary(QSignalSpy &finished, int count)
{
    spinUntil([&] { return finished.count() >= count; });
    return finished.count() >= count ? finished.at(count - 1).at(0).toMap() : QVariantMap();
}

// A save copying tracks with their analysis from stick A (Export Playlist,
// #371) is refused while A is being saved, in the background or not: the
// tracks would take A's library halfway written. The export itself is
// refused at the start too (copyFromRefusal, with why). The changes stay
// staged and are saved once A's save is over.
void aSaveCopyingFromAStickBeingSavedIsRefused()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    seabass::gui::LibraryEditSession *a =
        registry->openSession(libraryIdOf(f.stickA), QStringLiteral("STICKA"), pathToQString(f.stickA / "PIONEER"));
    seabass::gui::LibraryEditSession *b =
        registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
    auto gate = std::make_shared<ReadGate>();
    expect(a->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:a-saves"), QStringList{}, gate)),
           "a change of A is staged");
    a->setBackgroundTag(QStringLiteral("sync"));
    a->saveInBackground();
    expect(spinUntil([&] { return gate->entered.load(); }), "A's sync saves in the background");

    expect(b->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:b-from-a"),
                                                         QStringList{pathToQString(f.stickA / "PIONEER")})),
           "B's export from A is staged");
    QSignalSpy finished(b, &seabass::gui::LibraryEditSession::saveFinished);
    b->save();
    const QString error = lastSaveSummary(finished, 1).value("error").toString();
    const QString expected = QStringLiteral(
        "Not saved: these changes copy tracks with their cue points and analysis from STICKA, and Seabass is "
        "syncing cue points on it right now. A copy now would take a half-written library. Nothing was written: "
        "save again when that is done, or press Cancel on the bar at the bottom of the window.");
    expect(error == expected, "B's save is refused, saying why", error.toStdString());
    expect(!b->writing() && b->pendingCount() == 1, "nothing of B is written, the export stays staged");
    b->setBackgroundTag(QStringLiteral("sync"));
    b->saveInBackground();
    expect(lastSaveSummary(finished, 2).value("error").toString() == expected && !b->writing(),
           "and so is a background save of it");
    const QString copy = registry->copyFromRefusal(libraryIdOf(f.stickA), pathToQString(f.stickA));
    expect(copy == QStringLiteral("Seabass is syncing cue points on STICKA right now. A copy now would take a "
                                  "half-written library. Copy from it when that is done, or press Cancel on the bar "
                                  "at the bottom of the window."),
           "the export is refused at its start, with why", copy.toStdString());
    const auto compareA = [&] { return registry->compareRefusal(libraryIdOf(f.stickA), pathToQString(f.stickA)); };
    expect(compareA() == QStringLiteral("Seabass is syncing cue points on STICKA right now. Compare it when that is done, or "
                                        "press Cancel on the bar at the bottom of the window."),
           "A is not compared with another meanwhile", compareA().toStdString());

    gate->go = true;
    expect(spinUntil([&] { return !a->writing(); }), "A's save ends");
    expect(compareA().isEmpty(), "then it is", compareA().toStdString());
    // A save a page waits for, on no bar.
    auto plain = std::make_shared<ReadGate>();
    expect(a->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:a-saves-again"), QStringList{}, plain)),
           "another change of A is staged");
    a->save();
    expect(spinUntil([&] { return plain->entered.load(); }), "A saves");
    expect(compareA() == QStringLiteral("Seabass is saving changes to STICKA right now. Compare it when the save is done."),
           "nor during a save on no bar", compareA().toStdString());
    plain->go = true;
    expect(spinUntil([&] { return !a->writing(); }), "that save ends");
    b->save();
    const QVariantMap saved = lastSaveSummary(finished, 3);
    expect(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 1,
           "then B's export is saved", saved.value("error").toString().toStdString());
    for (const QVariant &l : registry->backgroundResults()) {
        registry->dismissBackgroundResult(l.toMap().value("id").toInt());
    }
    closeSessions({&f.stickA, &f.stickB});
}

// Two saves copying from each other's stick, pressed right after each
// other (#371): the second is refused, its changes stay staged, the first
// saves whole, and then the second may be saved. No save waits for the
// other, so neither can hang.
void twoSavesCopyingFromEachOtherDoNotBothRun()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    seabass::gui::LibraryEditSession *a =
        registry->openSession(libraryIdOf(f.stickA), QStringLiteral("STICKA"), pathToQString(f.stickA / "PIONEER"));
    seabass::gui::LibraryEditSession *b =
        registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
    auto gateA = std::make_shared<ReadGate>();
    auto gateB = std::make_shared<ReadGate>();
    expect(a->stage(std::make_unique<ReadsLibraryChange>(
               QStringLiteral("test:a-from-b"), QStringList{pathToQString(f.stickB / "PIONEER")}, gateA)),
           "A's export from B is staged");
    expect(b->stage(std::make_unique<ReadsLibraryChange>(
               QStringLiteral("test:b-from-a"), QStringList{pathToQString(f.stickA / "PIONEER")}, gateB)),
           "B's export from A is staged");
    QSignalSpy finishedA(a, &seabass::gui::LibraryEditSession::saveFinished);
    QSignalSpy finishedB(b, &seabass::gui::LibraryEditSession::saveFinished);
    a->save();
    b->save();
    expect(a->writing(), "A's save runs");
    const QString error = lastSaveSummary(finishedB, 1).value("error").toString();
    expect(error.startsWith(QStringLiteral("Not saved: ")) && !b->writing() && b->pendingCount() == 1,
           "B's is refused and stays staged", error.toStdString());
    expect(spinUntil([&] { return gateA->entered.load(); }), "A's save reads B");
    gateA->go = true;
    const QVariantMap savedA = lastSaveSummary(finishedA, 1);
    expect(savedA.value("error").toString().isEmpty() && savedA.value("written").toInt() == 1, "A's save is whole",
           savedA.value("error").toString().toStdString());
    gateB->go = true;
    b->save();
    const QVariantMap savedB = lastSaveSummary(finishedB, 2);
    expect(savedB.value("error").toString().isEmpty() && savedB.value("written").toInt() == 1,
           "then B's is saved", savedB.value("error").toString().toStdString());
    closeSessions({&f.stickA, &f.stickB});
}

// A direct write (Check and Repair, for one) and a save that copies from
// its stick keep off each other (#371), whichever began first: a copy would
// take a half-written library. One that writes nothing a reader reads
// (ExclusiveOfWrites) goes beside the save, and so does one of the stick
// that is written.
void aDirectWriteAndASaveCopyingFromItsStickKeepOffEachOther()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString idA = libraryIdOf(f.stickA);
    seabass::gui::LibraryEditSession *b =
        registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
    auto gate = std::make_shared<ReadGate>();
    expect(b->stage(std::make_unique<ReadsLibraryChange>(
               QStringLiteral("test:b-from-a"), QStringList{pathToQString(f.stickA / "PIONEER")}, gate)),
           "B's export from A is staged");
    QSignalSpy finished(b, &seabass::gui::LibraryEditSession::saveFinished);
    using Hold = seabass::gui::DirectWriteHold;

    Hold repair;
    expect(!repair.acquire({idA}, QStringLiteral("STICKA"), {}).has_value(), "a task writes to A");
    b->save();
    const QString error = lastSaveSummary(finished, 1).value("error").toString();
    expect(error == QStringLiteral("Not saved: these changes copy tracks with their cue points and analysis from STICKA, "
                                   "and another Seabass task is writing to it right now. A copy now would take a "
                                   "half-written library. Nothing was written: save again when that task is done."),
           "B's save is refused, saying why", error.toStdString());
    expect(!b->writing() && b->pendingCount() == 1, "nothing of B is written, the export stays staged");
    // Still so once the repair has mounted A again, or the notice of a
    // pulled write is dismissed: the task goes on writing.
    registry->onStickReturned(idA, QStringLiteral("hardware"), pathToQString(f.stickA));
    b->save();
    const QString remounted = lastSaveSummary(finished, 2).value("error").toString();
    expect(remounted == error, "A mounted again while the task has it: refused as before", remounted.toStdString());
    repair.release();
    expect(!repair.acquire({idA}, QStringLiteral("STICKA"), {}).has_value(), "a task writes to A again");
    registry->dismissPulledWrite(idA);
    b->save();
    const QString dismissed = lastSaveSummary(finished, 3).value("error").toString();
    expect(dismissed == error, "the notice dismissed while the task has it: refused as before",
           dismissed.toStdString());
    repair.release();

    Hold listen;
    expect(!listen.acquire({idA}, QStringLiteral("STICKA"), {}, {}, {}, Hold::Kind::ExclusiveOfWrites).has_value(),
           "a task that changes no library has A");
    b->save();
    expect(spinUntil([&] { return gate->entered.load(); }), "B's save runs beside it, and reads A");
    listen.release();

    QSignalSpy said(registry, &EditSessionRegistry::directWriteRefused);
    const auto refused = repair.acquire({idA}, QStringLiteral("STICKA"), {});
    const QString why = QStringLiteral("Not started: Seabass is saving changes to STICKB right now that copy tracks from "
                                       "STICKA, and a write to STICKA now would change what that save copies. Nothing "
                                       "was written: try again when that save is done.");
    expect(refused.has_value() && refused->message == why, "a write to A is refused meanwhile, saying why",
           refused ? refused->message.toStdString() : std::string("not refused"));
    expect(said.size() == 1 && said.first().value(1).toString() == why, "and the window shows it");
    expect(!listen.acquire({idA}, QStringLiteral("STICKA"), {}, {}, {}, Hold::Kind::ExclusiveOfWrites).has_value(),
           "one that changes no library is not");
    listen.release();
    repair.release();

    gate->go = true;
    const QVariantMap saved = lastSaveSummary(finished, 4);
    expect(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 1, "B's save is whole",
           saved.value("error").toString().toStdString());
    expect(!repair.acquire({idA}, QStringLiteral("STICKA"), {}).has_value(), "then A may be written");
    repair.release();
    closeSessions({&f.stickA, &f.stickB});
}

// What does not hold a save back (#371): a change reading its own stick's
// library (a folder of the same stick imported) never refuses its own
// save, and a plain import reading only a stick's audio files neither
// refuses that stick's save nor is refused by it: only a track exported
// with its analysis (a stick source) reads a library.
void readsThatDoNotHoldASaveBack()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    seabass::gui::LibraryEditSession *a =
        registry->openSession(libraryIdOf(f.stickA), QStringLiteral("STICKA"), pathToQString(f.stickA / "PIONEER"));
    seabass::gui::LibraryEditSession *b =
        registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
    QSignalSpy finishedA(a, &seabass::gui::LibraryEditSession::saveFinished);
    QSignalSpy finishedB(b, &seabass::gui::LibraryEditSession::saveFinished);

    auto own = std::make_shared<ReadGate>();
    expect(a->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:a-from-a"),
                                                         QStringList{pathToQString(f.stickA / "PIONEER")}, own)),
           "a change of A reading A is staged");
    a->save();
    expect(a->writing(), "A's save reading its own library is not refused",
           finishedA.isEmpty() ? std::string() : finishedA.last().at(0).toMap().value("error").toString().toStdString());
    expect(registry->libraryReadRefusal(pathToQString(f.stickA)).isEmpty(), "nor does it refuse A to itself");
    own->go = true;
    const QVariantMap ownSaved = lastSaveSummary(finishedA, 1);
    expect(ownSaved.value("error").toString().isEmpty(), "and it is saved",
           ownSaved.value("error").toString().toStdString());

    seabass::domain::ImportedTrack track;
    track.stickPath = "/Contents/From A/a.mp3";
    track.title = "a";
    track.sampleRateHz = 44100;
    track.fileSizeBytes = 300'000;
    seabass::gui::ImportTrackChange plain(seabass::pathToUtf8(f.stickA / "Contents" / "a.mp3"), pathToQString(f.stickB),
                                          pathToQString(f.stickB / "PIONEER"), QString(), track,
                                          QStringList{QStringLiteral("rekordbox")}, 1);
    expect(plain.sourcePaths().size() == 1 && plain.libraryReadPaths().isEmpty(),
           "a plain import reads the audio file alone, no library",
           plain.libraryReadPaths().join(QStringLiteral(" | ")).toStdString());
    seabass::gui::ImportTrackChange exported(seabass::pathToUtf8(f.stickA / "Contents" / "a.mp3"),
                                             pathToQString(f.stickB), pathToQString(f.stickB / "PIONEER"), QString(),
                                             track, QStringList{QStringLiteral("rekordbox")}, 1);
    seabass::gui::StickTrackSource source;
    source.pioneerRoot = seabass::pathToUtf8(f.stickA / "PIONEER");
    exported.setStickSource(source);
    expect(exported.libraryReadPaths() == QStringList{pathToQString(f.stickA / "PIONEER")},
           "an exported track reads the other stick's library",
           exported.libraryReadPaths().join(QStringLiteral(" | ")).toStdString());

    copyEntered = false;
    letCopyGo = false;
    copyFails = false;
    expect(b->stage(std::make_unique<HeldCopyChange>(f.stickA / "Contents" / "a.mp3")),
           "B's import of an audio file on A is staged");
    b->save();
    expect(spinUntil([] { return copyEntered.load(); }), "B's save copies the file from A");
    expect(a->stage(std::make_unique<NothingChange>(QStringLiteral("test:a-meanwhile"))), "a change of A");
    a->save();
    const QVariantMap meanwhile = lastSaveSummary(finishedA, 2);
    expect(meanwhile.value("error").toString().isEmpty(), "A's save is not refused by the copy of a file",
           meanwhile.value("error").toString().toStdString());
    letCopyGo = true;
    const QVariantMap imported = lastSaveSummary(finishedB, 1);
    expect(imported.value("error").toString().isEmpty(), "and B's import is saved",
           imported.value("error").toString().toStdString());
    closeSessions({&f.stickA, &f.stickB});
}

// A change naming a place off its stick: refused before anything is
// written, as any refusal of a save.
class OffTheStickChange : public seabass::gui::PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:off-the-stick"); }
    QString description() const override { return QStringLiteral("off the stick"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    QStringList targetPaths() const override { return {QStringLiteral("/nowhere/else")}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override { return seabass::gui::ChangeOutcome::success(); }
};

// Save All, as Save on quit runs it (#371): what each save's end said, by
// library id, in the order the ends came, and whether two saves ever ran
// at once.
struct SaveAllRun
{
    std::vector<std::pair<QString, QVariantMap>> ends;
    bool overlapped = false;
};
SaveAllRun runSaveAll(const std::vector<seabass::gui::LibraryEditSession *> &sessions)
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    SaveAllRun run;
    const auto connection = QObject::connect(registry, &EditSessionRegistry::saveFinished,
                                             [&](const QString &id, const QVariantMap &summary) {
                                                 run.ends.emplace_back(id, summary);
                                             });
    const auto writing = [&] {
        return std::count_if(sessions.begin(), sessions.end(), [](auto *s) { return s->writing(); });
    };
    registry->saveAll();
    run.overlapped = writing() > 1;
    spinUntil([&] {
        run.overlapped = run.overlapped || writing() > 1;
        return !registry->savingAll() && writing() == 0;
    });
    QObject::disconnect(connection);
    return run;
}

// A stick another session's changes copy from is saved first, then the
// other, one after the other, whichever was opened first.
void saveAllSavesAStickBeforeOneCopyingFromIt()
{
    for (const bool readerFirst : {false, true}) {
        Fixture f;
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const auto open = [&](const fs::path &stick, const char *label) {
            return registry->openSession(libraryIdOf(stick), QString::fromLatin1(label), pathToQString(stick / "PIONEER"));
        };
        seabass::gui::LibraryEditSession *b = readerFirst ? open(f.stickB, "STICKB") : nullptr;
        seabass::gui::LibraryEditSession *a = open(f.stickA, "STICKA");
        if (!readerFirst) {
            b = open(f.stickB, "STICKB");
        }
        const std::string how = readerFirst ? " (the copying one opened first)" : " (the copied one opened first)";
        expect(b->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:b-from-a"),
                                                             QStringList{pathToQString(f.stickA / "PIONEER")})),
               "B copies from A" + how);
        expect(a->stage(std::make_unique<NothingChange>(QStringLiteral("test:a-own"))), "A has its own change" + how);
        const SaveAllRun run = runSaveAll({a, b});
        expect(!run.overlapped, "one save at a time" + how);
        expect(run.ends.size() == 2 && run.ends[0].first == libraryIdOf(f.stickA) && run.ends[1].first == libraryIdOf(f.stickB),
               "A first, then B" + how);
        for (const auto &[id, summary] : run.ends) {
            expect(summary.value("error").toString().isEmpty(), "each saved" + how, summary.value("error").toString().toStdString());
        }
        expect(!a->dirty() && !b->dirty(), "nothing left staged" + how);
        closeSessions({&f.stickA, &f.stickB});
    }
}

// Two sessions copying from each other: one is saved, the other is not
// and says why; its changes stay staged.
void saveAllWithTwoCopyingFromEachOther()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    seabass::gui::LibraryEditSession *a =
        registry->openSession(libraryIdOf(f.stickA), QStringLiteral("STICKA"), pathToQString(f.stickA / "PIONEER"));
    seabass::gui::LibraryEditSession *b =
        registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
    expect(a->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:a-from-b"),
                                                         QStringList{pathToQString(f.stickB / "PIONEER")})),
           "A copies from B");
    expect(b->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:b-from-a"),
                                                         QStringList{pathToQString(f.stickA / "PIONEER")})),
           "B copies from A");
    const SaveAllRun run = runSaveAll({a, b});
    expect(!run.overlapped && run.ends.size() == 2, "two ends, one save at a time");
    int saved = 0;
    QString refused;
    for (const auto &[id, summary] : run.ends) {
        if (summary.value("error").toString().isEmpty()) {
            ++saved;
        } else {
            refused = summary.value("error").toString();
        }
    }
    expect(saved == 1 && refused.contains(QStringLiteral("so the two cannot be saved in one go")),
           "one saved, the other says why", refused.toStdString());
    expect(a->dirty() != b->dirty(), "the one not saved stays staged");
    closeSessions({&f.stickA, &f.stickB});
}

// A save of Save All that fails or is refused ends it: the save that would
// have come next is not started, says so, and stays staged.
void saveAllStopsAfterASaveThatDoesNotFinish()
{
    for (const bool refusedFirst : {false, true}) {
        Fixture f;
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        seabass::gui::LibraryEditSession *a =
            registry->openSession(libraryIdOf(f.stickA), QStringLiteral("STICKA"), pathToQString(f.stickA / "PIONEER"));
        seabass::gui::LibraryEditSession *b =
            registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), pathToQString(f.stickB / "PIONEER"));
        const std::string how = refusedFirst ? " (A refused)" : " (A fails)";
        if (refusedFirst) {
            expect(a->stage(std::make_unique<OffTheStickChange>()), "A's change is refused when saved" + how);
        } else {
            expect(a->stage(std::make_unique<FailingChange>()), "A's change fails when saved" + how);
        }
        expect(b->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:b-from-a"),
                                                             QStringList{pathToQString(f.stickA / "PIONEER")})),
               "B copies from A" + how);
        const SaveAllRun run = runSaveAll({a, b});
        expect(run.ends.size() == 2 && run.ends[0].first == libraryIdOf(f.stickA), "A ends first" + how);
        const QString notStarted = run.ends.size() == 2 ? run.ends[1].second.value("error").toString() : QString();
        expect(notStarted == QStringLiteral("Not saved: the save of USB Stick STICKA before it did not finish, so Seabass did "
                                            "not start this one. Its changes are still staged"),
               "B is not started and says why" + how, notStarted.toStdString());
        expect(a->dirty() && b->dirty(), "both stay staged" + how);
        a->discard();
        b->discard();
        closeSessions({&f.stickA, &f.stickB});
    }
}

// Writes the stick's export.pdb, waits as HeldSaveChange does, and fails
// with a folder in the file's place, so that the save cannot be put back.
class HalfWrittenChange : public seabass::gui::PendingChange
{
public:
    explicit HalfWrittenChange(fs::path file) : m_file(std::move(file)) {}
    QString id() const override { return QStringLiteral("test:half-written"); }
    QString description() const override { return QStringLiteral("half written"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<seabass::gui::BackupTarget> filesToBackup(seabass::gui::SaveContext &) const override
    {
        return {{seabass::pathToUtf8(m_file), "Test edit"}};
    }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        heldSaveEntered = true;
        while (!letHeldSaveGo) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::error_code ec;
        fs::remove(m_file, ec);
        fs::create_directories(m_file / "in the way", ec);
        return seabass::gui::ChangeOutcome::failure(QStringLiteral("the stick stopped answering"));
    }

private:
    fs::path m_file;
};

// A save of A that fails and cannot be put back leaves A half written
// (#371 review): a save of B that copies from A is refused then, by itself
// from Save All or by hand, and says what to do on A. It is saved once A is
// put back, and A's page closed meanwhile changes nothing.
void aSaveCopyingFromAHalfWrittenStickIsRefused()
{
    for (const bool pageClosed : {false, true}) {
        Fixture f;
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const std::string say = pageClosed ? " (A's page closed)" : "";
        const QString idA = libraryIdOf(f.stickA);
        const fs::path pdb = f.stickA / "PIONEER" / "rekordbox" / "export.pdb";
        const std::string before = bytesOf(pdb);
        seabass::gui::LibraryEditSession *a =
            registry->openSession(idA, QStringLiteral("STICKA"), f.pioneer(f.stickA));
        heldSaveEntered = false;
        letHeldSaveGo = false;
        expect(a->stage(std::make_unique<HalfWrittenChange>(pdb)), "A's change is staged" + say);
        a->setBackgroundTag(QStringLiteral("sync"));
        a->saveInBackground();
        expect(spinUntil([] { return heldSaveEntered.load(); }), "A saves in the background" + say);
        const auto compareA = [&] { return registry->compareRefusal(idA, pathToQString(f.stickA)); };
        expect(compareA().startsWith(QStringLiteral("Seabass is ")) && compareA().contains(QStringLiteral("STICKA right now. Compare it when")),
               "A is not compared while it saves" + say, compareA().toStdString());
        seabass::gui::LibraryEditSession *b =
            registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), f.pioneer(f.stickB));
        expect(registry->compareRefusal(libraryIdOf(f.stickB), pathToQString(f.stickB)).isEmpty(), "B is" + say);
        expect(b->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:b-from-a"),
                                                             QStringList{f.pioneer(f.stickA)})),
               "B copies from A" + say);
        QSignalSpy finished(b, &seabass::gui::LibraryEditSession::saveFinished);
        registry->saveAll();
        spinABit();
        expect(registry->savingAll() && !b->writing(), "Save All waits for A" + say);
        letHeldSaveGo = true;
        const auto error = [&](int count) { return lastSaveSummary(finished, count).value("error").toString(); };
        const QString refusal = QStringLiteral(
            "Not saved: these changes copy tracks with their cue points and analysis from STICKA, and the last save to "
            "STICKA did not finish, so its library may be half written. Nothing was written: open STICKA, press Undo "
            "Last Save there, then save again.");
        expect(error(1) == refusal, "B is not saved from it" + say, error(1).toStdString());
        expect(a->interruptedSave(), "A is half written" + say);
        expect(!registry->savingAll() && b->dirty(), "B stays staged, Save All is over" + say);
        b->save();
        expect(error(2) == refusal, "nor when pressed by hand" + say, error(2).toStdString());
        // Dropping A's changes alone puts nothing back.
        a->discard();
        if (pageClosed) {
            registry->closeSession(idA);
            expect(!registry->hasSession(idA), "A's page is closed" + say);
        }
        b->save();
        // Its name is the stick list's then, which this test has none of.
        const QString unnamed = QString(refusal).replace(QStringLiteral("STICKA"), QStringLiteral("the other stick"));
        expect(error(3) == (pageClosed ? unnamed : refusal), "nor with A's changes discarded" + say, error(3).toStdString());
        // Nor is it compared with another: half a save would read as the DJ's work.
        expect(compareA().contains(QStringLiteral("did not finish, so its library may be half written. Open "))
                   && compareA().endsWith(QStringLiteral(", press Undo Last Save there, then compare again.")),
               "nor is A compared" + say, compareA().toStdString());

        // What is in the way goes, as it would with the fault itself.
        std::error_code ec;
        fs::remove_all(pdb, ec);
        if (pageClosed) {
            a = registry->openSession(idA, QStringLiteral("STICKA"), f.pioneer(f.stickA));
        }
        QSignalSpy undone(a, &seabass::gui::LibraryEditSession::saveFinished);
        a->undoLastSave();
        if (!lastSaveSummary(undone, 1).value("undoQuestion").toString().isEmpty()) {
            a->undoLastSaveOverAsked();
            spinUntil([&] { return undone.count() > 1; });
        }
        spinUntil([&] { return !a->writing(); });
        expect(!a->interruptedSave() && bytesOf(pdb) == before, "Undo Last Save puts A back" + say,
               undone.isEmpty() ? std::string() : undone.last().at(0).toMap().value("error").toString().toStdString());
        expect(compareA().isEmpty(), "then A is compared" + say, compareA().toStdString());
        b->save();
        const QVariantMap saved = lastSaveSummary(finished, 4);
        expect(saved.value("error").toString().isEmpty() && saved.value("written").toInt() == 1, "then B is saved" + say,
               saved.value("error").toString().toStdString());
        for (const QVariant &l : registry->backgroundResults()) {
            registry->dismissBackgroundResult(l.toMap().value("id").toInt());
        }
        closeSessions({&f.stickA, &f.stickB});
    }
}

// Save All with a stick whose changes copy from one a background save is
// writing (#371): that one waits, then every question is asked again. Also
// when the background save fails or is cancelled, and when it copies from
// the waiting stick in turn. Staying (Cancel) ends the wait. Either stick
// pulled meanwhile: the waiting one is refused, and its changes stay staged.
void saveAllWaitsForABackgroundSaveOfAStickItCopiesFrom()
{
    for (const std::string how : {"saved", "fails", "cancelled", "each other", "stay", "discarded", "restore starts", "A pulled",
                                  "B pulled"}) {
        Fixture f;
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        const QString rootA = pathToQString(f.stickA);
        const QString idB = libraryIdOf(f.stickB);
        const fs::path pulledB = f.root / "B in the hand";
        auto pulledA = std::make_shared<bool>(false);
        if (how == "A pulled") {
            EditSessionRegistry::setStickIdentityProbeForTesting([rootA, pulledA](const QString &root) {
                const bool isA = root == rootA;
                return EditSessionRegistry::ProbedIdentity{isA && *pulledA ? QString() : root, isA && !*pulledA};
            });
        }
        const std::string say = " (" + how + ")";
        auto gate = std::make_shared<ReadGate>();
        seabass::gui::LibraryEditSession *a = nullptr;
        if (how == "each other") {
            a = registry->openSession(libraryIdOf(f.stickA), QStringLiteral("STICKA"), f.pioneer(f.stickA));
            expect(a->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:a-from-b"),
                                                                 QStringList{f.pioneer(f.stickB)}, gate)),
                   "A copies from B" + say);
            a->setBackgroundTag(QStringLiteral("sync"));
            a->saveInBackground();
            expect(spinUntil([&] { return gate->entered.load(); }), "A saves in the background" + say);
        } else {
            a = startHeldBackgroundSave(f.stickA, "STICKA", QStringLiteral("sync"));
            expect(a != nullptr, "A saves in the background" + say);
        }
        const auto letGoOfA = [&](bool fails) {
            failHeldSave = fails;
            letHeldSaveGo = true;
            gate->go = true;
        };
        seabass::gui::LibraryEditSession *b =
            registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), f.pioneer(f.stickB));
        seabass::gui::PendingChange::SourceStick from;
        if (how == "A pulled") {
            from.root = rootA;
            from.strongId = rootA;
        }
        expect(b->stage(std::make_unique<ReadsLibraryChange>(QStringLiteral("test:b-from-a"),
                                                             QStringList{f.pioneer(f.stickA)}, nullptr, from,
                                                             how == "B pulled" ? f.stickB / "PIONEER" / "rekordbox" / "export.pdb"
                                                                               : fs::path())),
               "B copies from A" + say);
        std::vector<std::pair<QString, QVariantMap>> ends;
        const auto connection = QObject::connect(registry, &EditSessionRegistry::saveFinished,
                                                 [&](const QString &id, const QVariantMap &summary) { ends.emplace_back(id, summary); });
        registry->setQuitAfterSave(true);
        registry->saveAll();
        spinABit();
        expect(registry->savingAll() && !b->writing() && ends.empty(), "B waits for A's save" + say,
               ends.empty() ? std::string() : ends[0].second.value("error").toString().toStdString());
        std::optional<seabass::infrastructure::StickJobGate::Scope> restore;
        if (how == "stay") {
            registry->setQuitAfterSave(false);
            expect(!registry->savingAll(), "staying ends the wait" + say);
        } else if (how == "discarded") {
            b->discard();
            expect(spinUntil([&] { return !registry->savingAll(); }), "with nothing left to save the wait ends" + say);
            expect(a->writing(), "while A still saves" + say);
        } else if (how == "cancelled") {
            a->cancelWrite();
        } else if (how == "restore starts") {
            // Something else takes stick B while its save waits.
            restore.emplace(seabass::infrastructure::holdStickForJob(f.stickB, "restore"));
        } else if (how == "A pulled") {
            *pulledA = true;
            registry->onStickRemoved(libraryIdOf(f.stickA), QStringLiteral("STICKA"));
        } else if (how == "B pulled") {
            fs::rename(f.stickB, pulledB);
            registry->onStickRemoved(idB, QStringLiteral("STICKB"));
        }
        if (how == "A pulled" || how == "B pulled") {
            spinABit();
            expect(registry->savingAll() && !b->writing() && ends.empty(), "B goes on waiting while A's save ends" + say);
        }
        letGoOfA(how == "fails" || how == "A pulled");
        expect(spinUntil([&] { return !registry->savingAll() && !a->writing() && !b->writing(); }), "Save All ends" + say);
        spinABit();
        if (how == "stay") {
            expect(b->dirty() && !b->writing() && ends.size() == 1, "B is not saved later" + say, std::to_string(ends.size()));
        } else if (how == "A pulled" || how == "B pulled") {
            const QString error = ends.empty() ? QString() : ends.back().second.value("error").toString();
            expect(ends.size() == 2 && ends.back().first == idB && !error.isEmpty(),
                   "B is asked again, and not saved" + say, std::to_string(ends.size()));
            std::cout << "said" << say << ": " << error.toStdString() << std::endl;
            if (how == "B pulled") {
                expect(!fs::exists(f.stickB), "nothing is made where B was" + say);
                std::error_code ec;
                fs::remove_all(f.stickB, ec);
                fs::rename(pulledB, f.stickB);
            }
            expect(b->dirty(), "B's changes stay staged" + say);
            expect(a->dirty() == (how == "A pulled"), "and so do those A did not write" + say);
            EditSessionRegistry::setStickIdentityProbeForTesting({});
            registry->onStickReturned(libraryIdOf(how == "A pulled" ? f.stickA : f.stickB), QStringLiteral("hardware"),
                                      pathToQString(how == "A pulled" ? f.stickA : f.stickB));
            registry->acknowledgeStickReturned();
        } else if (how == "restore starts") {
            expect(b->dirty() && ends.size() == 2 && !ends.back().second.value("error").toString().isEmpty(),
                   "B is asked again, and refused" + say);
        } else if (how != "discarded") {
            expect(ends.size() == 2 && ends[0].first == libraryIdOf(f.stickA) && ends[1].first == libraryIdOf(f.stickB),
                   "A ends, then B" + say, std::to_string(ends.size()));
            expect(!b->dirty(), "B is saved" + say, ends.empty() ? std::string() : ends.back().second.value("error").toString().toStdString());
        }
        restore.reset();
        QObject::disconnect(connection);
        failHeldSave = false;
        registry->setQuitAfterSave(false);
        a->discard();
        b->discard();
        for (const QVariant &l : registry->backgroundResults()) {
            registry->dismissBackgroundResult(l.toMap().value("id").toInt());
        }
        closeSessions({&f.stickA, &f.stickB});
    }
}

// A tag is for one press of Save (#371 review): the save takes it, and a
// later save from a page that sets none (an import) runs untagged, not
// under the name of the page that was left during its save.
void aTagIsForOnePressOnly()
{
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    Fixture f;
    seabass::gui::LibraryEditSession *session =
        registry->openSession(libraryIdOf(f.stickB), QStringLiteral("STICKB"), f.pioneer(f.stickB));
    QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
    expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:tagged"))), "a change");
    session->setBackgroundTag(QStringLiteral("sync"));
    session->saveInBackground();
    if (!spinUntil([&] { return finished.count() > 0; })) {
        expect(false, "the tagged save ends");
        return;
    }
    expect(finished.last().value(0).toMap().value("backgroundTag").toString() == QStringLiteral("sync"),
           "the press's save carries its tag");
    expect(session->backgroundTag().isEmpty(), "and took it off the session",
           session->backgroundTag().toStdString());
    expect(session->stage(std::make_unique<NothingChange>(QStringLiteral("test:import"))), "a later change");
    session->saveInBackground();
    if (!spinUntil([&] { return finished.count() > 1; })) {
        expect(false, "the later save ends");
        return;
    }
    const QString later = finished.last().value(0).toMap().value("backgroundTag").toString();
    expect(later.isEmpty(), "a later save with no tag of its own runs untagged", later.toStdString());
    for (const QVariant &l : registry->backgroundResults()) {
        registry->dismissBackgroundResult(l.toMap().value("id").toInt());
    }
    closeSessions({&f.stickB});
}

// A stick read while a long save writes it in the background (#371): Browse
// may be opened on that stick meanwhile, and its Engine reader first looks
// for an unfinished save to roll back. A save that is writing is no pulled
// stick: its live journal is left alone (the read is told the database is
// busy and reads a copy), m.db and the journal are not touched, and the
// save commits whole. Readers of the stick's analysis files wait for it
// (writePlaces names the stick).
void aReaderDuringABackgroundSaveLeavesItsJournalAlone()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const fs::path library = f.stickA / "Engine Library";
    const fs::path db = library / "Database2" / "m.db";
    std::error_code ec;
    fs::create_directories(library, ec);
    fs::copy(fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine" / "Database2",
             library / "Database2", fs::copy_options::recursive, ec);
    expect(!ec && fs::exists(db), "stick A has an Engine library", ec.message());

    seabass::gui::LibraryEditSession *session =
        registry->openSession(libraryIdOf(f.stickA), QStringLiteral("STICKA"), f.pioneer(f.stickA), pathToQString(library));
    spillEntered = false;
    letSpillGo = false;
    expect(session->stage(std::make_unique<SpillingChange>(db)), "a change writing m.db is staged");
    session->setBackgroundTag(QStringLiteral("sync"));
    QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
    session->saveInBackground();
    expect(spinUntil([] { return spillEntered.load(); }), "the save writes m.db in the background");
    expect(session->writing() && session->writingPassively(), "a background save");
    expect(seabass::infrastructure::hasPendingJournal(db), "m.db has a live journal mid-save");

    fs::path journal = db;
    journal += "-journal";
    const std::string dbBefore = bytesOf(db);
    const std::string journalBefore = bytesOf(journal);
    const auto copiesBefore = seabass::infrastructure::pendingJournalCopiesStarted().load();
    std::string busy;
    std::string thrown;
    try {
        busy = seabass::infrastructure::engine::recoverEnginePendingJournals(seabass::pathToUtf8(library));
    } catch (const std::exception &e) {
        thrown = e.what();
    }
    expect(thrown.empty(), "the reader does not fail on the save's journal", thrown);
    expect(busy == "m.db", "it is told m.db is busy, not rolled back", busy);
    expect(seabass::infrastructure::pendingJournalCopiesStarted().load() == copiesBefore,
           "no rollback copy was even started");
    expect(bytesOf(db) == dbBefore && bytesOf(journal) == journalBefore, "m.db and its journal are untouched");
    const QStringList places = registry->writePlaces();
    expect(places.contains(pathToQString(f.stickA)) || places.contains(QString()),
           "readers of the stick's analysis wait for the save", places.join(QStringLiteral(" | ")).toStdString());

    letSpillGo = true;
    spinUntil([&] { return finished.count() > 0; });
    const QVariantMap summary = finished.isEmpty() ? QVariantMap() : finished.takeFirst().at(0).toMap();
    expect(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1,
           "the save commits whole", summary.value("error").toString().toStdString());
    expect(!seabass::infrastructure::hasPendingJournal(db), "and leaves no journal");
    sqlite3 *check = nullptr;
    int saved = -1;
    if (sqlite3_open_v2(seabass::pathToUtf8(db).c_str(), &check, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt *statement = nullptr;
        if (sqlite3_prepare_v2(check, "SELECT count(*) FROM Track WHERE title != 'SAVED IN THE BACKGROUND'", -1,
                               &statement, nullptr)
                == SQLITE_OK
            && sqlite3_step(statement) == SQLITE_ROW) {
            saved = sqlite3_column_int(statement, 0);
        }
        sqlite3_finalize(statement);
    }
    sqlite3_close(check);
    expect(saved == 0, "every row has what the save wrote", std::to_string(saved));
    closeSessions({&f.stickA});
}

// Copies the Engine library of the fixtures onto stick A.
fs::path engineLibraryOnA(const Fixture &f)
{
    const fs::path library = f.stickA / "Engine Library";
    std::error_code ec;
    fs::create_directories(library, ec);
    fs::copy(fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine" / "Database2",
             library / "Database2", fs::copy_options::recursive, ec);
    expect(!ec && fs::exists(library / "Database2" / "m.db"), "stick A has an Engine library", ec.message());
    return library;
}

// A page reading a stick while a save in the background keeps changing its
// database (#371) tries again until it gets a whole copy, during the save,
// where it gave up after five tries; closed, it ends at once.
void aReadBesideASaveThatKeepsWritingGetsACopy()
{
    using seabass::infrastructure::StickDatabaseRead;
    using seabass::infrastructure::StickReadSnapshots;
    Fixture f;
    const std::string library = seabass::pathToUtf8(engineLibraryOnA(f));
    // As main() sets it.
    seabass::infrastructure::pauseForOwnWrite() = [](const std::string &database, std::chrono::milliseconds pause) {
        return PrefetchRegistry::instance().pauseWhileWritten(database, pause);
    };
    // No copy is taken within one commit while the save trickles. Two
    // counts, not one: a commit is on the file, and may be copied, a moment
    // before it is counted.
    std::atomic<int> tries{0};
    StickReadSnapshots::copyHookForTesting() = [&tries] {
        ++tries;
        const int seen = trickled;
        while (trickling && trickled < seen + 2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    seabass::gui::LibraryEditSession *session = EditSessionRegistry::instance()->openSession(
        libraryIdOf(f.stickA), QStringLiteral("STICKA"), f.pioneer(f.stickA), pathToQString(f.stickA / "Engine Library"));
    trickled = 0;
    trickling = true;
    letTrickleGo = false;
    expect(session->stage(std::make_unique<TricklingChange>(f.stickA / "Engine Library" / "Database2" / "m.db")),
           "a change writing m.db is staged");
    session->setBackgroundTag(QStringLiteral("sync"));
    QSignalSpy finished(session, &seabass::gui::LibraryEditSession::saveFinished);
    session->saveInBackground();
    expect(spinUntil([] { return trickled.load() > 2; }), "the save writes m.db in the background");

    std::atomic<bool> over{false};
    std::string said;
    const auto read = [&](const CancellationToken &cancel) {
        over = false;
        tries = 0;
        said.clear();
        return std::thread([&, cancel] {
            const ReadingFor page(cancel, "Browse");
            try {
                const StickDatabaseRead copy = StickDatabaseRead::engine(library);
                said = seabass::infrastructure::engine::openEngineForReading(copy).tracks().empty() ? "no tracks" : "read";
            } catch (const OperationCancelled &) {
                said = "cancelled";
            } catch (const std::exception &e) {
                said = e.what();
            }
            over = true;
        });
    };
    CancellationToken closed;
    std::thread closing = read(closed);
    spinUntil([&] { return over.load() || tries > 6; });
    expect(!over, "a page's read goes on trying", said);
    closed.cancel();
    expect(spinUntil([&] { return over.load(); }) && said == "cancelled", "and ends when its page closes", said);
    closing.join();

    std::thread reading = read(CancellationToken());
    spinUntil([&] { return over.load() || tries > 6; });
    expect(!over, "another goes on trying", said);
    trickling = false;
    expect(spinUntil([&] { return over.load(); }) && said == "read", "until the database keeps still for one copy", said);
    expect(session->writing(), "without waiting for the save to end");
    reading.join();

    letTrickleGo = true;
    spinUntil([&] { return finished.count() > 0; });
    const QVariantMap summary = finished.isEmpty() ? QVariantMap() : finished.takeFirst().at(0).toMap();
    expect(summary.value("written").toInt() == 1 && summary.value("error").toString().isEmpty(), "the save ends whole",
           summary.value("error").toString().toStdString());
    StickReadSnapshots::copyHookForTesting() = nullptr;
    seabass::infrastructure::pauseForOwnWrite() = nullptr;
    closeSessions({&f.stickA});
}

// A direct save locks m.db for one item at a time. A page that reads the
// stick's own file, as it does where nothing lies beside it, waits that
// long for its rows and is not refused (#371).
void aLiveReadDuringADirectItemIsNotRefused()
{
    Fixture f;
    const fs::path library = engineLibraryOnA(f);
    const auto read = seabass::infrastructure::StickDatabaseRead::engine(seabass::pathToUtf8(library));
    expect(read.path() == library / "Database2" / "m.db", "the stick's own file is read", seabass::pathToUtf8(read.path()));
    std::atomic<bool> locked{false};
    std::thread item([&] {
        sqlite3 *handle = nullptr;
        locked = sqlite3_open(seabass::pathToUtf8(library / "Database2" / "m.db").c_str(), &handle) == SQLITE_OK
            && sqlite3_exec(handle, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) == SQLITE_OK;
        std::this_thread::sleep_for(std::chrono::seconds(1));
        sqlite3_close(handle);
    });
    expect(spinUntil([&] { return locked.load(); }), "an item holds the lock");
    const auto began = std::chrono::steady_clock::now();
    std::string said;
    try {
        said = seabass::infrastructure::engine::openEngineForReading(read).tracks().empty() ? "no tracks" : "read";
    } catch (const std::exception &e) {
        said = e.what();
    }
    const auto took = std::chrono::steady_clock::now() - began;
    item.join();
    expect(said == "read", "the read gets its rows", said);
    expect(took > std::chrono::milliseconds(300), "after waiting for the item");
}

// A catalog prefetch gives way to a long save in the background (#229,
// #371) as to any other: told to stop, waited for before the first write,
// and run again, once, when the save is over.
void aPrefetchStopsForATaggedSaveAndRunsAfter()
{
    Fixture f;
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    PrefetchRegistry &prefetches = PrefetchRegistry::instance();
    int owner = 0;
    CancellationToken stop;
    std::atomic<int> reruns{0};
    PrefetchRegistry::Ticket ticket = prefetches.begin(seabass::pathToUtf8(f.stickA / "PIONEER"), stop, &owner, "catalog",
                                                       [&reruns] { ++reruns; });
    expect(ticket.admitted(), "a prefetch reads stick A");

    seabass::gui::LibraryEditSession *session =
        registry->openSession(libraryIdOf(f.stickA), QStringLiteral("STICKA"), f.pioneer(f.stickA));
    heldSaveEntered = false;
    letHeldSaveGo = false;
    expect(session->stage(std::make_unique<HeldSaveChange>()), "a change of A is staged");
    session->setBackgroundTag(QStringLiteral("sync"));
    session->saveInBackground();
    expect(spinUntil([&] { return stop.cancelled(); }), "A's sync tells the prefetch to stop");
    spinABit();
    expect(session->writing() && !heldSaveEntered && reruns == 0, "and writes nothing while it still reads");
    ticket.release();
    expect(spinUntil([] { return heldSaveEntered.load(); }), "once it let go, the save writes");
    expect(!prefetches.begin(seabass::pathToUtf8(f.stickA / "PIONEER"), CancellationToken(), &owner, "catalog",
                             [&reruns] { ++reruns; }).admitted(),
           "a prefetch asked for meanwhile does not start");
    expect(reruns == 0, "nor is one run again yet");
    letHeldSaveGo = true;
    expect(spinUntil([&] { return !session->writing() && reruns > 0; }), "the save ends");
    spinABit();
    expect(reruns == 1, "and the prefetch runs again, once", std::to_string(reruns));
    prefetches.forgetOwner(&owner);
    for (const QVariant &l : registry->backgroundResults()) {
        registry->dismissBackgroundResult(l.toMap().value("id").toInt());
    }
    closeSessions({&f.stickA});
}

// A copy replaces the target's files under any reader, as a restore does
// (#623): from its start until it is over nothing is read there, and the
// player lets go of a song from it (Main.qml binds readRefusedPlaces to
// it). The stick copied from stays readable. Said in words about a copy.
// The copy's own check still reads the library it wrote.
void aCopyKeepsReadersOffTheStickItReplaces()
{
    Fixture f;
    std::error_code ec;
    fs::create_directories(f.stickA / "Engine Library", ec);
    fs::copy(fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine" / "Database2",
             f.stickA / "Engine Library" / "Database2", fs::copy_options::recursive, ec);
    expect(!ec, "stick A has an Engine library", ec.message());
    coversGoByTheStick(f.stickA, "STICKA");
    listTheSticks({f.stickA, f.stickB});
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    const QString source = pathToQString(f.stickA);
    const QString target = pathToQString(f.stickB);
    const QString song = pathToQString(f.stickB / "Contents" / "a.mp3");

    holdCopiesAtTheSourceRead();
    std::unique_ptr<seabass::gui::CloneStickController> clone =
        configureAClone(f, f.stickA, "STICKA", f.stickB, "STICKB");
    expect(registry->readRefusedPlaces().isEmpty(), "nothing runs: every stick is read");
    holdCopies = true;
    clone->start(false);
    expect(spinUntil([] { return copyHeld.load(); }) && clone->cloning(), "a copy of stick A onto stick B runs");

    const QStringList refused = registry->readRefusedPlaces();
    expect(refused == QStringList{target}, "nothing is read from stick B, and only from there",
           refused.join(QStringLiteral(", ")).toStdString());
    const QString play = registry->readRefusal(song, QStringLiteral("play"));
    expect(play.startsWith(QStringLiteral("Seabass is copying a library onto "))
               && play.endsWith(QStringLiteral(" right now. Play its tracks when the copy is done, or cancel the copy.")),
           "a song from there says why it does not play", play.toStdString());
    expect(registry->readRefusal(source, QStringLiteral("play")).isEmpty(), "a song from stick A plays on");
    expect(registry->readRefusal(target, QStringLiteral("leave")).isEmpty(), "no page closes, the copy's own least");
    expect(!registry->stickJobRunning() && registry->stickJobStartRefusal().isEmpty(),
           "it is no backup or restore: one of another stick may start");
    const QString eject = registry->ejectRefusal(target);
    expect(eject.startsWith(QStringLiteral("Seabass is copying a library onto "))
               && eject.endsWith(QStringLiteral("Eject it when the copy is done, or cancel the copy first.")),
           "Eject says it as before", eject.toStdString());

    holdCopies = false;
    spinUntil([&] { return !clone->busy() && !clone->result().isEmpty(); });
    const QVariantMap result = clone->result();
    const QStringList warnings = result.value(QStringLiteral("warnings")).toStringList();
    // The library lists songs stick A does not have: the check names them, and
    // that alone makes it a copy with problems.
    const QString status = result.value(QStringLiteral("status")).toString();
    expect(status == QStringLiteral("cloned-with-problems") && result.value(QStringLiteral("databaseChecked")).toBool()
               && !result.value(QStringLiteral("missingTracks")).toList().isEmpty() && warnings.isEmpty()
               && result.value(QStringLiteral("rejected")).toList().isEmpty()
               && result.value(QStringLiteral("writeErrors")).toList().isEmpty(),
           "the copy is done, and read what it wrote to check it",
           (status + QStringLiteral(" | ") + result.value(QStringLiteral("message")).toString() + QStringLiteral(" | ")
            + warnings.join(QStringLiteral(" | "))).toStdString());
    expect(coversByAnotherName(f.stickA, "STICKB") > 0 && coversByAnotherName(f.stickB, "STICKB") == 0,
           "no cover of the copy goes by another stick's name",
           std::to_string(coversByAnotherName(f.stickA, "STICKB")) + " before, "
               + std::to_string(coversByAnotherName(f.stickB, "STICKB")) + " after");
    expect(registry->readRefusedPlaces().isEmpty()
               && !seabass::infrastructure::StickJobGate::instance().holds(f.stickB),
           "stick B is read again once it is over");
    clone.reset();
    seabass::gui::CloneStickController::setStickReaderForTesting({});
    EditSessionRegistry::setStickRootOfFolderForTesting({});
}

// rekordbox or Engine DJ writing the stick during a backup leaves its
// database out of it: the DJ software guard watches and warns during a
// backup's hold too, though a backup is no write.
bool rekordboxRuns(const std::string &name)
{
    return name == "rekordbox";
}

#if !defined(_WIN32)
// A restore of `archive`, or a copy of stick A, onto stick B from a new page.
// What that page says when it is over.
QString restoreOrCopyOntoB(Fixture &f, const fs::path &archive, bool copy, bool exact)
{
    if (copy) {
        auto clone = configureAClone(f, f.stickA, "STICKA", f.stickB, "STICKB");
        clone->start(exact);
        spinUntil([&] { return !clone->busy() && !clone->result().isEmpty(); });
        return clone->result().value("status").toString() + QStringLiteral(": ") + clone->statusMessage() + clone->errorMessage();
    }
    letRestoreGo = true;
    seabass::infrastructure::media::setStandInSticksForTesting([root = f.stickB] {
        DetectedStick stick;
        stick.devicePath = "/dev/seabass-test-sdz1";
        stick.mountPoint = seabass::pathToUtf8(root);
        stick.label = "STICKB";
        stick.mounted = true;
        return std::vector<DetectedStick>{stick};
    });
    const QString target = pathToQString(f.stickB);
    StickJobs *jobs = StickJobs::instance();
    auto *page = qobject_cast<RestoreStickBackupController *>(jobs->openRestore(pathToQString(f.backups)));
    page->setArchivePath(pathToQString(archive));
    page->refresh();
    spinUntil([&] { return !page->disks().isEmpty(); });
    page->analyze(target);
    spinUntil([&] { return !page->busy() && !page->preview().isEmpty(); });
    page->restore(target, exact);
    spinUntil([&] { return !page->busy() && !jobs->running() && !page->result().isEmpty(); });
    const QString said = page->statusMessage() + page->errorMessage();
    jobs->takeUnseen(page);
    jobs->close(page);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    return said;
}

// Stick A's song on stick B with its size and time, but not its content.
void tearTheSongOnB(const Fixture &f)
{
    const fs::path song = f.stickB / "Contents" / "a.mp3";
    writeFile(song, std::string(100'000, 'a') + std::string(200'000, '\0'));
    fs::last_write_time(song, fs::last_write_time(f.stickA / "Contents" / "a.mp3"));
}

bool theSongOnBIsWhole(const Fixture &f)
{
    return bytesOf(f.stickB / "Contents" / "a.mp3") == bytesOf(f.stickA / "Contents" / "a.mp3");
}

// A restore or a copy onto stick B whose flush fails, and the same again
// without unplugging the stick (#532): every file reads well from the
// computer's memory and the flush has nothing to report any more, so the
// second run must not take the stick as done, nor remove what is not in the
// backup. Once the stick was unplugged it does as asked.
void aStickThatDidNotTakeEverythingIsUnpluggedFirst(bool copy, bool exact, bool named)
{
    const std::string what = std::string(copy ? "copy" : "restore") + (exact ? ", exact" : "") + (named ? ": " : ", no identity: ");
    Fixture f;
    if (named) {
        EditSessionRegistry::setStickIdentityProbeForTesting([](const QString &root) {
            return EditSessionRegistry::ProbedIdentity{
                root.endsWith(QStringLiteral("STICKA")) ? QStringLiteral("uuid-A") : QStringLiteral("uuid-B"), true};
        });
    }
    listTheSticks({f.stickA, f.stickB});
    const QString target = pathToQString(f.stickB);
    const fs::path archive = backUpToTheComputer(f, f.stickA, "STICKA", true);
    const fs::path extra = f.stickB / "Contents" / "only on stick B.mp3";
    writeFile(extra, std::string(5000, 'x'));
    // Something for the first run to write.
    writeFile(f.stickB / "Contents" / "a.mp3", std::string(200'000, 'b'));
    bool lost = true;
    seabass::infrastructure::setFilesystemFlushForTests(
        [&lost, prefix = seabass::pathToUtf8(f.stickB)](const std::string &path, std::error_code &error) {
            if (!lost || path.rfind(prefix, 0) != 0) {
                return seabass::infrastructure::FilesystemFlush::Done;
            }
            error = std::error_code(EIO, std::generic_category());
            return seabass::infrastructure::FilesystemFlush::Failed;
        });
    const auto run = [&] { return restoreOrCopyOntoB(f, archive, copy, exact); };
    const QString first = run();
    expect(first.contains(QStringLiteral("Unplug it, plug it in again")), what + "the failure says to unplug the stick",
           first.toStdString());
    expect(!first.contains(QStringLiteral("may finish it")), what + "and not that trying again may help",
           first.toStdString());
    expect(fs::exists(extra), what + "nothing was removed");

    lost = false;  // reported once
    const QString second = run();
    expect(fs::exists(extra), what + "again without unplugging: nothing is removed", second.toStdString());
    expect(second.contains(QStringLiteral("with problems")) && second.contains(QStringLiteral("Unplug it, plug it in again")),
           what + "nor is it said to be done", second.toStdString());

    seabass::gui::StickEvents::instance().announceStickGone(target);
    seabass::gui::setStickWriteKeyLookupForTesting([](const std::string &) {
        seabass::gui::StickWriteKey key;
        key.stickIdentifier = "hw:lost-a-write";
        return std::optional(key);
    });
    tearTheSongOnB(f);
    const QString third = run();
    expect(fs::exists(extra) != exact, what + "unplugged since: as asked", third.toStdString());
    expect(!third.contains(QStringLiteral("with problems")) && !third.contains(QStringLiteral("Unplug")),
           what + "and done", third.toStdString());
    expect(theSongOnBIsWhole(f), what + "the song it lost is written again");
    if (!copy && named) {
        // The stick lost a write while it was plugged in, and it shows: that
        // counts as a read error of it, so the next restore reads all again.
        tearTheSongOnB(f);
        run();
        expect(theSongOnBIsWhole(f), what + "and the stick is not trusted after it");
    }
    seabass::gui::setStickWriteKeyLookupForTesting({});
    EditSessionRegistry::setStickIdentityProbeForTesting({});
    seabass::infrastructure::setFilesystemFlushForTests({});
    seabass::infrastructure::media::setStandInSticksForTesting({});
    EditSessionRegistry::setStickRootOfFolderForTesting({});
}

// A copy whose target is pulled while its last files go out, and copied to
// again (#604): a song can have its size and time there without all of its
// content. It is found and copied again.
void aPulledCopyStartedAgainIsWhole()
{
    const std::string what = "copy, target pulled, copied again: ";
    Fixture f;
    listTheSticks({f.stickA, f.stickB});
    backUpToTheComputer(f, f.stickA, "STICKA", true);
    const fs::path song = f.stickB / "Contents" / "a.mp3";
    const fs::path away = f.root / "STICKB-away";
    writeFile(song, std::string(200'000, 'b'));  // something to write
    bool pulls = true;
    seabass::infrastructure::setFilesystemFlushForTests(
        [&, prefix = seabass::pathToUtf8(f.stickB)](const std::string &path, std::error_code &error) {
            if (!pulls || path.rfind(prefix, 0) != 0) {
                return seabass::infrastructure::FilesystemFlush::Done;
            }
            pulls = false;
            std::error_code ec;
            fs::rename(f.stickB, away, ec);
            error = std::error_code(EIO, std::generic_category());
            return seabass::infrastructure::FilesystemFlush::Failed;
        });
    const auto copyOnce = [&] {
        auto clone = configureAClone(f, f.stickA, "STICKA", f.stickB, "STICKB");
        clone->start(false);
        spinUntil([&] { return !clone->busy() && !clone->result().isEmpty(); });
        return clone->result();
    };
    const QVariantMap first = copyOnce();
    expect(!pulls && !fs::exists(f.stickB) && first.value("status").toString() == QStringLiteral("restore-failed"),
           what + "the first one is cut off", first.value("message").toString().toStdString());
    seabass::gui::StickEvents::instance().announceStickGone(pathToQString(f.stickB));
    std::error_code ec;
    fs::rename(away, f.stickB, ec);
    tearTheSongOnB(f);

    const QVariantMap second = copyOnce();
    expect(second.value("status").toString() == QStringLiteral("cloned") && second.value("filesRepaired").toInt() == 1,
           what + "the song cut short is copied again", second.value("message").toString().toStdString());
    expect(theSongOnBIsWhole(f), what + "and is whole");

    // Complete now: the next copy reads none of them, so it does not see this.
    tearTheSongOnB(f);
    const QVariantMap third = copyOnce();
    expect(third.value("status").toString() == QStringLiteral("cloned") && third.value("filesRepaired").toInt() == 0,
           what + "complete: the next one does not read every file");
    seabass::infrastructure::setFilesystemFlushForTests({});
}

// The computer goes off in the middle of a restore or a copy (#604): all that
// is left of the run is what it noted before its first write.
void aRunNeverHeardOfAgainIsDoubted(bool copy)
{
    const std::string what = std::string(copy ? "copy" : "restore") + ", the computer went off: ";
    Fixture f;
    listTheSticks({f.stickA, f.stickB});
    const fs::path archive = backUpToTheComputer(f, f.stickA, "STICKA", true);
    writeFile(f.stickB / "Contents" / "a.mp3", std::string(200'000, 'b'));  // something to write
    const fs::path notes = seabass::infrastructure::local::appDataDirectory() / "failed-flushes.json";
    std::string left;
    seabass::infrastructure::setFilesystemFlushForTests(
        [&, prefix = seabass::pathToUtf8(f.stickB)](const std::string &path, std::error_code &) {
            if (left.empty() && path.rfind(prefix, 0) == 0) {
                left = bytesOf(notes);
            }
            return seabass::infrastructure::FilesystemFlush::Done;
        });
    const QString first = restoreOrCopyOntoB(f, archive, copy, false);
    seabass::infrastructure::setFilesystemFlushForTests({});
    expect(theSongOnBIsWhole(f), what + "the first run writes", first.toStdString());
    expect(left.find("STICKA.zip") != std::string::npos, what + "noted while it writes, with the backup", left);
    expect(bytesOf(notes).find("STICKA.zip") == std::string::npos, what + "and not once all is there");

    tearTheSongOnB(f);
    restoreOrCopyOntoB(f, archive, copy, false);
    expect(!theSongOnBIsWhole(f), what + "without a note the next one does not read every file");

    writeFile(notes, left);
    const QString again = restoreOrCopyOntoB(f, archive, copy, false);
    expect(theSongOnBIsWhole(f), what + "with it, the song cut short is written again", again.toStdString());
    expect(bytesOf(notes).find("STICKA.zip") == std::string::npos, what + "and the note is gone");
    seabass::infrastructure::media::setStandInSticksForTesting({});
    EditSessionRegistry::setStickRootOfFolderForTesting({});
}
#endif

void theDjSoftwareGuardWatchesDuringABackup()
{
    Fixture f;
    seabass::infrastructure::system::setProcessScanForTesting(&rekordboxRuns);
    seabass::gui::DjSoftwareGuardController guard;
    expect(guard.pollIntervalMs() == 0 && !guard.blocking(), "nothing held: not watching");
    seabass::gui::DirectWriteHold backup;
    expect(!backup.acquire({QStringLiteral("guard-test-stick")}, QStringLiteral("GUARD"), {}, {}, {},
                           seabass::gui::DirectWriteHold::Kind::ExclusiveOfWrites, {}, QStringLiteral("backup"),
                           pathToQString(f.stickA))
                .has_value(),
           "a backup holds a stick");
    expect(!EditSessionRegistry::instance()->anyWriting(), "which is no write");
    expect(guard.pollIntervalMs() > 0, "the guard watches all the same");
    guard.pollNow();
    expect(spinUntil([&] { return guard.blocking(); }), "and rekordbox running blocks",
           guard.conflictingSoftware().toStdString());
    backup.release();
    expect(guard.pollIntervalMs() == 0 && !guard.blocking(), "the backup done: not watching");
    seabass::tests::assumeNothingElseRunning();
}

}  // namespace

// A restore checks the Engine library it has just written (#342): its
// target refuses every other reader until the restore is done, but not the
// restore's own check, which still reads it while the hold is held.
// Onto a stick with another name it then prepares the Engine covers in the
// database it holds: that step is not refused either.
void aRestoreChecksTheLibraryItWrote()
{
    Fixture f;
    seabass::infrastructure::media::setStandInSticksForTesting([root = f.stickB] {
        seabass::application::DetectedStick stick;
        stick.devicePath = "/dev/stick-b";
        stick.mountPoint = seabass::pathToUtf8(root);
        stick.label = "STICKB";
        stick.mounted = true;
        return std::vector<seabass::application::DetectedStick>{stick};
    });
    StickJobs *jobs = StickJobs::instance();
    const fs::path fixtureDatabase =
        fs::path(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "engine" / "Database2";
    std::error_code ec;
    fs::create_directories(f.stickA / "Engine Library", ec);
    fs::copy(fixtureDatabase, f.stickA / "Engine Library" / "Database2", fs::copy_options::recursive, ec);
    expect(!ec && fs::exists(f.stickA / "Engine Library" / "Database2" / "m.db"), "stick A has an Engine library",
           ec.message());
    coversGoByTheStick(f.stickA, "STICKA");
    letGo = true;
    letRestoreGo = true;
    StickBackupController *backup = f.open(f.stickA, "STICKA");
    backup->backUp();
    expect(spinUntil([&] { return !backup->busy() && !jobs->running(); }), "a backup to restore from");
    // It ended with its page open: nothing is left unseen that would keep it.
    jobs->takeUnseen(backup);
    jobs->close(backup);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
    const fs::path archive = f.backups / "STICKA.zip";
    expect(fs::exists(archive), "the backup is there");

    auto *page = qobject_cast<RestoreStickBackupController *>(jobs->openRestore(pathToQString(f.backups)));
    const QString target = pathToQString(f.stickB);
    page->setArchivePath(pathToQString(archive));
    page->refresh();
    expect(spinUntil([&] { return page->property("disks").toList().size() == 1; }), "stick B is listed with its name");
    page->analyze(target);
    expect(spinUntil([&] { return !page->busy() && !page->preview().isEmpty(); }), "the restore is previewed");
    page->restore(target, false);
    expect(spinUntil([&] { return !page->busy() && !jobs->running(); }), "the restore ends");
    const QVariantMap result = page->result();
    const QStringList warnings = result.value(QStringLiteral("warnings")).toStringList();
    expect(fs::exists(f.stickB / "Engine Library" / "Database2" / "m.db"), "the Engine library is restored");
    expect(result.value(QStringLiteral("databaseChecked")).toBool() && warnings.isEmpty(),
           "the restore read what it wrote to check it", warnings.join(QStringLiteral(" | ")).toStdString());
    expect(coversByAnotherName(f.stickA, "STICKB") > 0 && coversByAnotherName(f.stickB, "STICKB") == 0,
           "no restored cover goes by another stick's name",
           std::to_string(coversByAnotherName(f.stickA, "STICKB")) + " before, "
               + std::to_string(coversByAnotherName(f.stickB, "STICKB")) + " after");
    seabass::infrastructure::media::setStandInSticksForTesting({});
    jobs->takeUnseen(page);
    jobs->close(page);
    spinUntil([jobs] { return jobs->countForTesting() == 0; });
}

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path sandbox = seabass::testing::scratchRoot() / "stick_jobs_test_home";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    seabass::testing::sandboxSeabassHome(sandbox / "home");
    seabass::testing::sandboxSettings(sandbox / "config");
    QCoreApplication app(argc, argv);

#ifdef _WIN32
    // What LibraryEditSession::stickRoot() is made of, for a stick that is a
    // whole drive. Not through a session: that would read a real stick there.
    expect(seabass::gui::qtPathFromUtf8(seabass::infrastructure::paths::normalStickRootForCatalogPath("E:/PIONEER"))
               == QStringLiteral("E:/"),
           "a drive's own root keeps its slash, forward");
#endif
    aRunningBackupOutlivesItsPage();
    theBarGetsTheResultAPageDidNotSee();
    anIdleControllerGoesWithItsPage();
    aVerifyQuestionKeepsItsBackupAndItsStick();
    verifySaysWhatToDoAboutOrdinaryDamage();
    aClosedBackupPageDropsItsRerun();
    aClosedRestorePageDropsItsRerun();
    aClosedBackupPageKeepsAPlainFailure();
    aClosedBackupPageAddsToAShownResult();
    aSecondJobIsRefused();
    stopAllKeepsWhatWasCopied();
    aRefusedKeepStillLetsTheWindowClose();
    aRefusedKeepIsForgottenOnceAnswered();
    aRefusedKeepAnsweredKeepIsAskedAboutAgain();
    anOpenQuestionHoldsTheWindow();
    closeWhenDoneKeepsACancelledBackup();
    aRunningRestoreOutlivesItsPage();
    aJobWaitsForAnImport();
    aRestoreKeepsOnlyItsStickFromSaving();
    aBackupKeepsOnlyItsStickFromSaving();
    aBackupKeepsTheStickItWritesToFromSaving();
    aBackgroundSaveWaitsOnlyForItsOwnStick();
    aCopyFromAStickWaitsForItsBeatGridsSave();
    theDriveABackupWritesToIsHeldByWhereItIs();
    theDriveABackupWritesToIsFreeAfterACancelAndAFailure();
    aBackupWaitsForTheSaveOfTheStickItWritesTo();
    managingBackupsOnADriveIsNamedAsSuch();
    theBarSaysWhatALongSaveDoesAndHowItEnded();
    aLongSaveLeavesItsResultOnTheBar();
    aReaderDuringABackgroundSaveLeavesItsJournalAlone();
    aPrefetchStopsForATaggedSaveAndRunsAfter();
    aReadBesideASaveThatKeepsWritingGetsACopy();
    aLiveReadDuringADirectItemIsNotRefused();
    aCopyFromAStickWaitsForARestoreOfItsBackup();
    aBackupOnAStickKeepsThatStickFromSaving();
    aRestoreWaitsForACopyFromAStickItTouches();
    aCopyKeepsReadersOffTheStickItReplaces();
#if !defined(_WIN32)
    for (const bool copy : {false, true}) {
        aStickThatDidNotTakeEverythingIsUnpluggedFirst(copy, true, true);
        aStickThatDidNotTakeEverythingIsUnpluggedFirst(copy, false, true);
        aStickThatDidNotTakeEverythingIsUnpluggedFirst(copy, false, false);
    }
    aPulledCopyStartedAgainIsWhole();
    aRunNeverHeardOfAgainIsDoubted(true);
    aRunNeverHeardOfAgainIsDoubted(false);
#endif
    theDjSoftwareGuardWatchesDuringABackup();
    aRestoreChecksTheLibraryItWrote();
    aSaveCopyingFromARestoredStickWaits();
    aRestoreWaitsForASaveCopyingFromIt();
    aFailedSaveCopyingFromALetsARestoreStart();
    aTagIsForOnePressOnly();
    eachBeatGridActionIsSaidAsWhatItDoes();
    aSaveCopyingFromAStickBeingSavedIsRefused();
    twoSavesCopyingFromEachOtherDoNotBothRun();
    aDirectWriteAndASaveCopyingFromItsStickKeepOffEachOther();
    readsThatDoNotHoldASaveBack();
    saveAllSavesAStickBeforeOneCopyingFromIt();
    saveAllWithTwoCopyingFromEachOther();
    saveAllStopsAfterASaveThatDoesNotFinish();
    saveAllWaitsForABackgroundSaveOfAStickItCopiesFrom();
    aSaveCopyingFromAHalfWrittenStickIsRefused();

    fs::remove_all(sandbox, ec);
    if (failures > 0) {
        std::cout << "stick_jobs_test: " << failures << " FAILED\n";
        return 1;
    }
    std::cout << "stick_jobs_test: ok\n";
    return 0;
}
