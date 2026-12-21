// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// StickJobs (#342): the window's full stick backups and restores outlive
// their page. A backup that runs when its page gives the controller back
// goes on, the page opened again gets the same one with what it said
// meanwhile, a controller with nothing left to show and no page is let
// go of, and a second backup or restore, of any stick, is refused with
// what runs and what to do next. Real controllers on folders in scratch,
// a backup held at its first read by the controller's progress hook.

#include <QCoreApplication>
#include <QPointer>
#include <QSignalSpy>
#include <QThread>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "application/use_cases/backup_stick.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "gui/stick_backup_controller.hpp"
#include "gui/stick_jobs.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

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

// Events, deferred deletes included, until `done` or about 20 s.
template <typename Done>
bool spinUntil(Done done)
{
    for (int i = 0; i < 2000; ++i) {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        if (done()) {
            return true;
        }
        QThread::msleep(10);
    }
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

// The backup's first read waits here until let go, or until cancelled.
std::atomic<bool> letGo{false};
std::atomic<bool> held{false};

void holdBackupsAtTheirFirstRead()
{
    letGo = false;
    held = false;
    StickBackupController::setBackupProgressHookForTesting([](const BackupProgress &progress, CancellationToken &cancel) {
        if (progress.phase != BackupProgress::Phase::Reading) {
            return;
        }
        held = true;
        while (!letGo && !cancel.cancelled()) {
            QThread::msleep(5);
        }
    });
}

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
    }
    ~Fixture()
    {
        letGo = true;
        StickBackupController::setBackupProgressHookForTesting({});
        StickBackupController::setStickReaderForTesting({});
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
    page->backUp();
    expect(spinUntil([] { return held.load(); }), "the backup runs");
    jobs->close(page);
    QPointer<StickBackupController> controller(page);
    jobs->stopAll();
    expect(spinUntil([&] { return !jobs->running(); }), "Stop and close: it stops");
    expect(controller.isNull() || !controller->pendingCancelDecision(), "with no keep or discard left to ask");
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

}  // namespace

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

    aRunningBackupOutlivesItsPage();
    anIdleControllerGoesWithItsPage();
    aSecondJobIsRefused();
    stopAllKeepsWhatWasCopied();

    fs::remove_all(sandbox, ec);
    if (failures > 0) {
        std::cout << "stick_jobs_test: " << failures << " FAILED\n";
        return 1;
    }
    std::cout << "stick_jobs_test: ok\n";
    return 0;
}
