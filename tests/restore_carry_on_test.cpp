// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A restore cut off by a pull of its stick (#232 S6b). It never runs again
// by itself: once the very stick is back and checked, the page offers
// Carry On, which first looks for files a player wrote meanwhile, then
// restores again reading every file. Damage on the stick is advised, a
// read-only stick or another one refuses, and a restore the user stopped
// waits for nothing. A real RestoreStickBackupController on folders in
// scratch, the pull a rename at the run's first write, the stick's
// identity the test's probe.

#include <QCoreApplication>
#include <QMetaObject>
#include <QStringList>
#include <QDir>
#include <QThread>

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "application/bounded_look.hpp"
#include "application/ports/removable_media_locator.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "gui/clone_stick_controller.hpp"
#include "gui/edit/carry_on_check.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/pulled_task_rerun.hpp"
#include "gui/edit/unfinished_restores.hpp"
#include "gui/qt_path.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "gui/stick_backup_controller.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/stick_backup/archive_file.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "pulled_stick.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

using namespace seabass::application;
using seabass::gui::EditSessionRegistry;
using seabass::gui::pathToQString;
using seabass::gui::RestoreStickBackupController;
using seabass::infrastructure::stick_backup::ArchiveIoError;
namespace fs = std::filesystem;

namespace
{

std::atomic<int> failures = 0;  // a pull fails on the restore's own thread

void expect(bool ok, const std::string &what, const std::string &got = {})
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << (ok || got.empty() ? "" : ", got: " + got) << std::endl;
    failures += ok ? 0 : 1;
}

// For what pulled_stick.hpp says went wrong, if anything.
void mustHappen(const std::string &why)
{
    if (!why.empty()) {
        expect(false, why);
    }
}

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
}

std::string readFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

template <typename Done>
bool spinUntil(Done done)
{
    // What is queued already first: it may change what `done` looks at.
    QCoreApplication::processEvents(QEventLoop::AllEvents);
    return seabass::tests::waitUntil(done);
}

void spinABit()
{
    for (int i = 0; i < 30; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(5);
    }
}

enum class Case
{
    SameStickBack,
    ArchiveOnAnotherStick,
    BackWithDamage,
    BackReadOnly,
    StoppedByTheUser,
    PlayerChangedAFile,
    AnotherStickAtCarryOn,
    AnotherStickNotHeardOf,
    ExactKeepsFilesAddedAfterTheStop,
    ArchiveChangedWhileAway,
    AnotherBackupPickedWhileWaiting,
    LockedAtCarryOn,
    BackupLockedAtCarryOn,
    PulledAgainWhileComparing,
    CancelledWhileComparing,
    PulledAgainBeforeThePlan,
    SlowStickAtCarryOn,
    PulledWhileAsked,
};

std::string nameOf(Case c)
{
    switch (c) {
    case Case::SameStickBack:
        return "the same stick back: ";
    case Case::ArchiveOnAnotherStick:
        return "backup on another stick: ";
    case Case::BackWithDamage:
        return "back with a damaged file: ";
    case Case::BackReadOnly:
        return "back read-only: ";
    case Case::StoppedByTheUser:
        return "stopped by the user: ";
    case Case::PlayerChangedAFile:
        return "a player changed a file: ";
    case Case::AnotherStickAtCarryOn:
        return "another stick at Carry On: ";
    case Case::AnotherStickNotHeardOf:
        return "Exact, another stick at Carry On that the drive list has not heard of: ";
    case Case::ExactKeepsFilesAddedAfterTheStop:
        return "Exact, files added after the stop: ";
    case Case::ArchiveChangedWhileAway:
        return "the backup changed while the stick was away: ";
    case Case::AnotherBackupPickedWhileWaiting:
        return "another backup picked while waiting: ";
    case Case::LockedAtCarryOn:
        return "Exact, Carry On refused by a lock: ";
    case Case::BackupLockedAtCarryOn:
        return "Overlay, Carry On meets a locked backup: ";
    case Case::PulledAgainWhileComparing:
        return "pulled again while Carry On compares: ";
    case Case::CancelledWhileComparing:
        return "cancelled while Carry On compares: ";
    case Case::PulledAgainBeforeThePlan:
        return "pulled again before Carry On's plan: ";
    case Case::SlowStickAtCarryOn:
        return "a stick too slow to check at Carry On: ";
    case Case::PulledWhileAsked:
        return "pulled while the player question is open: ";
    }
    return {};
}

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "restore_carry_on_test";
    fs::path source = root / "SOURCE";
    fs::path target = root / "TARGET";
    fs::path away = root / "TARGET-away";
    fs::path archiveStick = root / "ARCH";
    fs::path archive;
    // What the probe says the stick at the target is.
    QString targetId = QStringLiteral("uuid-T");

    explicit Fixture(bool archiveOnAStick, bool withExtra = false)
    {
        mustHappen(seabass::testing::removeWithSticks(root));
        if (withExtra) {
            // On the stick, not in the backup: Exact removes it.
            writeFile(target / "Contents" / "old-extra.mp3", std::string(1000, 'x'));
            writeFile(target / "Contents" / "changed-extra.mp3", std::string(1000, 'y'));
            // Two databases not in the backup (follow-up review item 2):
            // one gets a new log after the stop, one a changed log.
            writeFile(target / "Extra Library" / "m.db", std::string(4096, 'm'));
            writeFile(target / "Extra Library" / "s.db", std::string(4096, 's'));
            writeFile(target / "Extra Library" / "s.db-shm", std::string(512, 'h'));
            writeFile(target / "Extra Library" / "s.db-wal", std::string(512, 'w'));
        }
        writeFile(source / "Contents" / "a.mp3", std::string(400'000, 'a'));
        writeFile(source / "Contents" / "Sub" / "b.mp3", std::string(300'000, 'b'));
        writeFile(source / "PIONEER" / "rekordbox" / "export.pdb", std::string(8192, 'p'));
        // The target holds an older state of the same library.
        writeFile(target / "Contents" / "a.mp3", std::string(400'000, 'o'));
        writeFile(target / "PIONEER" / "rekordbox" / "export.pdb", std::string(8192, 'q'));
        archive = (archiveOnAStick ? archiveStick / "Backups" : root / "Backups") / "SOURCE.zip";
        fs::create_directories(archive.parent_path());
        BackupStickOptions options;
        options.stickRoot = source;
        options.archivePath = archive;
        options.stickIdentifier = "uuid-S";
        options.stickLabel = "SOURCE";
        options.userName = "SOURCE";
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
        // Both can be pulled while a restore has files open on them.
        mustHappen(seabass::testing::makePullable(target));
        if (archiveOnAStick) {
            mustHappen(seabass::testing::makePullable(archiveStick));
        }
        EditSessionRegistry::setStickIdentityProbeForTesting([this](const QString &stickRoot) {
            const fs::path at = seabass::gui::pathFromQString(stickRoot);
            if (at == target) {
                return EditSessionRegistry::ProbedIdentity{fs::exists(target) ? targetId : QString(), true};
            }
            if (at == archiveStick) {
                return EditSessionRegistry::ProbedIdentity{QStringLiteral("uuid-R"), true};
            }
            return EditSessionRegistry::ProbedIdentity{QString(), false};
        });
        if (archiveOnAStick) {
            const QString stick = pathToQString(archiveStick);
            EditSessionRegistry::setStickRootOfFolderForTesting([stick](const QString &folder) {
                return folder.startsWith(stick) ? stick : QString();
            });
        }
    }
    ~Fixture()
    {
        RestoreStickBackupController::setRestoreProgressHookForTesting({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        EditSessionRegistry::setStickRootOfFolderForTesting({});
        seabass::testing::removeWithSticks(root);
    }
    QString mount() const { return pathToQString(target); }
    void putBack()
    {
        mustHappen(seabass::testing::putStickBack(away, target));
        seabass::gui::StickEvents::instance().announceStickBack(mount(), QStringLiteral("hardware"), targetId);
    }
};

std::map<std::string, std::string> filesUnder(const fs::path &folder)
{
    std::map<std::string, std::string> files;
    for (const auto &entry : fs::recursive_directory_iterator(folder)) {
        files[seabass::pathToGenericUtf8(entry.path().lexically_relative(folder))] = entry.is_regular_file() ? readFile(entry.path()) : "";
    }
    return files;
}

// What the stick should hold after a restore of SOURCE.zip in Overlay.
bool restoredWhole(const Fixture &f)
{
    return readFile(f.target / "Contents" / "a.mp3") == readFile(f.source / "Contents" / "a.mp3")
           && readFile(f.target / "Contents" / "Sub" / "b.mp3") == readFile(f.source / "Contents" / "Sub" / "b.mp3")
           && readFile(f.target / "PIONEER" / "rekordbox" / "export.pdb")
                  == readFile(f.source / "PIONEER" / "rekordbox" / "export.pdb");
}

void aPulledRestoreOffersCarryOn(Case c)
{
    const std::string what = nameOf(c);
    const bool exact = c == Case::ExactKeepsFilesAddedAfterTheStop || c == Case::LockedAtCarryOn
        || c == Case::AnotherStickNotHeardOf;
    Fixture f(c == Case::ArchiveOnAnotherStick, exact);
    RestoreStickBackupController page;
    page.rerunForTesting().watchForTesting().setCheck([c](const std::string &, const std::string &) {
        return c == Case::BackWithDamage ? std::vector<std::string>{"export.pdb could not be read"}
               : c == Case::BackReadOnly ? std::vector<std::string>{seabass::gui::StickMountedReadOnly}
                                         : std::vector<std::string>{};
    });
    QStringList outcomes;
    QObject::connect(&page, &RestoreStickBackupController::outcome, &page,
                     [&outcomes](const QString &kind, const QString &, int) { outcomes << kind; });
    QStringList playerChanged;
    QObject::connect(&page, &RestoreStickBackupController::playerChangedFiles, &page,
                     [&playerChanged](const QStringList &files) { playerChanged << files; });
    int runs = 0;
    bool wasBusy = false;
    QObject::connect(&page, &RestoreStickBackupController::busyChanged, &page, [&] {
        if (page.busy() && !wasBusy) {
            ++runs;
        }
        wasBusy = page.busy();
    });

    // Pulled at the run's first write.
    std::atomic<bool> pulled = false;
    const QString mount = f.mount();
    const fs::path target = f.target;
    const fs::path away = f.away;
    RestoreStickBackupController::setRestoreProgressHookForTesting(
        [&pulled, c, mount, target, away](const RestoreProgress &progress, CancellationToken &cancel) {
            if (progress.phase != RestoreProgress::Phase::Writing || pulled.exchange(true)) {
                return;
            }
            if (c == Case::StoppedByTheUser) {
                cancel.cancel();
            }
            mustHappen(seabass::testing::pullStick(target, away));
            QMetaObject::invokeMethod(
                qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); }, Qt::QueuedConnection);
        });

    page.setArchivePath(pathToQString(f.archive));
    page.analyze(mount);
    spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
    // The analysis was busy too; count restore runs only.
    runs = 0;
    page.restore(mount, exact);
    spinUntil([&] { return runs == 1 && !page.busy(); });
    RestoreStickBackupController::setRestoreProgressHookForTesting({});
    // A pull heard late still counts: let the settle window see it.
    spinABit();
    expect(pulled && runs == 1 && !outcomes.isEmpty() && outcomes.back() != QStringLiteral("done"),
           what + "the first run ran and was cut off", outcomes.join(QLatin1Char(',')).toStdString());
    if (c == Case::StoppedByTheUser) {
        expect(!page.rerunForTesting().waiting() && !page.rerunPending() && !page.canCarryOn(),
               what + "nothing waits for the stick");
        f.putBack();
        spinABit();
        expect(!page.canCarryOn() && runs == 1, what + "back, nothing is offered and nothing runs");
        return;
    }
    expect(page.rerunForTesting().waiting() && !page.canCarryOn(), what + "it waits for the stick, no offer yet");
    expect(page.waitingForStick(), what + "the page is told it waits");
    // Closing the report while it waits (review MUST 1): the wait stays.
    page.clearResult();
    expect(page.rerunForTesting().waiting() && page.waitingForStick(), what + "Close keeps the wait");
    if (c == Case::AnotherBackupPickedWhileWaiting) {
        // Carry On is for the backup whose restore stopped (review MUST 5).
        const fs::path other = f.archive.parent_path() / "OTHER.zip";
        fs::copy_file(f.archive, other);
        page.setArchivePath(pathToQString(other));
        spinABit();
        expect(!page.rerunForTesting().waiting() && !page.waitingForStick(), what + "the wait is dropped");
        f.putBack();
        spinABit();
        spinABit();
        expect(!page.canCarryOn() && runs == 1, what + "back, nothing is offered and nothing runs");
        return;
    }
    if (c == Case::ArchiveChangedWhileAway) {
        // Updated by a backup while the stick was away: no longer what
        // the restore that stopped was writing.
        fs::last_write_time(f.archive, fs::last_write_time(f.archive) + std::chrono::hours(1));
    }

    f.putBack();
    spinUntil([&] { return page.canCarryOn() || !page.rerunForTesting().waiting(); });
    spinABit();
    if (c == Case::BackReadOnly) {
        expect(!page.canCarryOn() && !page.rerunForTesting().waiting() && runs == 1, what + "no Carry On, nothing runs");
        expect(page.errorMessage().contains(QString::fromUtf8(seabass::gui::StickMountedReadOnly)),
               what + "the page says what the check found", page.errorMessage().toStdString());
        return;
    }
    expect(page.canCarryOn() && runs == 1, what + "back: Carry On is offered and nothing runs by itself");
    expect(!page.waitingForStick(), what + "offered, no longer waiting");
    expect(page.carryOnSubject().contains(QDir::toNativeSeparators(mount))
               && page.carryOnSubject().contains(exact ? QStringLiteral("Exact restore") : QStringLiteral("Overlay")),
           what + "the offer names the drive and the mode", page.carryOnSubject().toStdString());
    page.clearResult();
    expect(page.canCarryOn(), what + "Close keeps the offer");
    if (c == Case::BackWithDamage) {
        expect(page.carryOnAdvice().contains(QStringLiteral("export.pdb could not be read"))
                   && page.carryOnAdvice().contains(QStringLiteral("Check and Repair on the stick first"))
                   && page.carryOnAdvice().contains(QStringLiteral("the backup does not hold stays as it is")),
               what + "the offer says what was found, advises Check and Repair first, and claims nothing for files "
                      "the backup does not hold",
               page.carryOnAdvice().toStdString());
    } else {
        expect(page.carryOnAdvice().isEmpty(), what + "a clean stick needs no advice", page.carryOnAdvice().toStdString());
    }

    if (c == Case::ArchiveChangedWhileAway) {
        page.carryOn();
        spinUntil([&] { return !page.canCarryOn() && !page.busy(); });
        spinABit();
        expect(runs == 1 && !page.canCarryOn() && page.errorMessage().contains(QStringLiteral("The backup changed")),
               what + "Carry On refuses, nothing runs", page.errorMessage().toStdString());
        return;
    }
    if (c == Case::AnotherStickAtCarryOn) {
        // Swapped for another stick at the same place after the offer.
        f.targetId = QStringLiteral("uuid-X");
        page.carryOn();
        spinUntil([&] { return !page.canCarryOn() && !page.busy(); });
        spinABit();
        expect(runs == 1 && !page.canCarryOn()
                   && page.errorMessage().contains(QStringLiteral("is not the USB Stick the restore stopped on")),
               what + "Carry On refuses, nothing runs", page.errorMessage().toStdString());
        return;
    }
    if (c == Case::AnotherStickNotHeardOf) {
        // The list, asked on the GUI thread, still has the stick the restore
        // stopped on. The drive itself, asked on a thread of its own, is
        // another one (#631).
        int notTheDrive = 0;
        QObject::connect(&page, &RestoreStickBackupController::targetChangedSinceAnalysis, &page, [&notTheDrive] { ++notTheDrive; });
        const auto exchanged = std::make_shared<std::atomic<bool>>(true);
        EditSessionRegistry::setStickIdentityProbeForTesting([exchanged, target](const QString &root) {
            if (seabass::gui::pathFromQString(root) != target) {
                return EditSessionRegistry::ProbedIdentity{QString(), false};
            }
            const bool askedOfTheList = QThread::currentThread() == qApp->thread();
            return EditSessionRegistry::ProbedIdentity{
                *exchanged && !askedOfTheList ? QStringLiteral("uuid-X") : QStringLiteral("uuid-T"), true};
        });
        const auto before = filesUnder(target);
        page.carryOn();
        spinUntil([&] { return (notTheDrive > 0 || runs > 1) && !page.busy(); });
        spinABit();
        expect(notTheDrive == 1 && runs == 1, what + "refused, nothing runs", page.errorMessage().toStdString());
        expect(filesUnder(target) == before, what + "nothing is written and nothing removed");
        // Put back: the offer is still there.
        *exchanged = false;
        expect(page.canCarryOn(), what + "Carry On is still offered");
        page.carryOn();
        spinUntil([&] { return runs == 2 && !page.busy(); });
        expect(restoredWhole(f) && !fs::exists(target / "Contents" / "old-extra.mp3") && notTheDrive == 1,
               what + "the first one put back, Carry On ends the restore", page.errorMessage().toStdString());
        return;
    }
    if (exact) {
        // Put on the stick after the restore stopped (review MUST 2):
        // not the restore's to remove, Exact or not.
        writeFile(f.target / "Contents" / "added-later.mp3", std::string(1000, 'n'));
        writeFile(f.target / "Contents" / "New Folder" / "c.mp3", std::string(1000, 'c'));
        // There at the stop, but changed since (delta review SHOULD 1):
        // kept as well, and named apart.
        writeFile(f.target / "Contents" / "changed-extra.mp3", std::string(2000, 'Y'));
        // A player's new cues in a log beside an unchanged database, and a
        // changed log beside an unchanged database and -shm (follow-up
        // review item 2): each database stays whole.
        writeFile(f.target / "Extra Library" / "m.db-wal", std::string(800, 'W'));
        writeFile(f.target / "Extra Library" / "s.db-wal", std::string(900, 'V'));
    }
    if (c == Case::PlayerChangedAFile) {
        // A player rewrote the library meanwhile: neither as before the
        // restore nor as in the backup. (A file only a player made is not
        // the restore's: Overlay leaves it alone.)
        writeFile(f.target / "PIONEER" / "rekordbox" / "export.pdb", std::string(5000, 'z'));
        page.carryOn();
        spinUntil([&] { return !playerChanged.isEmpty(); });
        expect(playerChanged.contains(QStringLiteral("PIONEER/rekordbox/export.pdb")) && runs == 1 && page.canCarryOn(),
               what + "Carry On names the file and asks before writing", playerChanged.join(QLatin1Char(',')).toStdString());
        page.carryOnAnyway();
    } else if (c == Case::LockedAtCarryOn) {
        // Another task writes to the stick when Carry On is pressed: the
        // run is refused before it begins, and the offer stays (review
        // SHOULD). Run once the lock goes, it is still a Carry On: the
        // files added after the stop stay.
        seabass::gui::DirectWriteHold other;
        expect(!other.acquire({EditSessionRegistry::instance()->libraryIdForPath(mount)}, QStringLiteral("TARGET"), {})
                    .has_value(),
               what + "another task holds the stick");
        page.carryOn();
        spinUntil([&] { return runs > 1 || page.canCarryOn(); });
        spinABit();
        expect(runs == 1 && page.canCarryOn(), what + "refused, nothing runs and Carry On is still offered");
        // Saved there meanwhile: Remove Lock looks for changes again
        // before it writes (delta review MUST 5).
        writeFile(f.target / "PIONEER" / "rekordbox" / "export.pdb", std::string(5000, 'z'));
        other.release();
        page.retryLockedAction();
        spinUntil([&] { return !playerChanged.isEmpty() || runs > 1; });
        expect(playerChanged.contains(QStringLiteral("PIONEER/rekordbox/export.pdb")) && runs == 1 && page.canCarryOn(),
               what + "after the lock, Carry On looks again, names the file and asks before writing",
               playerChanged.join(QLatin1Char(',')).toStdString());
        page.carryOnAnyway();
    } else if (c == Case::BackupLockedAtCarryOn) {
        // The backup is locked (a backup into it runs) when Carry On is
        // pressed: the run starts and stops before its first write. The
        // stick is as partly restored as before, so the offer stays
        // (delta review SHOULD 2), and once the lock goes Carry On ends
        // the restore.
        {
            seabass::infrastructure::backup::StickWriteLock held(
                seabass::infrastructure::stick_backup::journal::lockPathFor(f.archive));
            page.carryOn();
            spinUntil([&] { return runs == 2 && !page.busy(); });
            spinABit();
        }
        const QString said = page.errorMessage() + QLatin1Char('|') + page.statusMessage();
        expect(runs == 2 && page.canCarryOn(), what + "locked, nothing is written and Carry On is still offered",
               said.toStdString());
        expect(said.contains(QStringLiteral("still only partly restored")) && !said.contains(QStringLiteral("nothing was changed")),
               what + "the page says the stick is still partly restored", said.toStdString());
        page.carryOn();
        spinUntil([&] { return runs == 3 && !page.busy(); });
        expect(runs == 3 && !outcomes.isEmpty() && outcomes.back() == QStringLiteral("done") && !page.canCarryOn(),
               what + "after the lock, Carry On ends the restore", outcomes.join(QLatin1Char(',')).toStdString());
        return;
    } else if (c == Case::PulledWhileAsked) {
        // Pulled out again while the player question is open (review
        // NIT): the offer goes, and the page says so instead of going
        // quiet; the late "Carry On Anyway" does nothing.
        writeFile(f.target / "PIONEER" / "rekordbox" / "export.pdb", std::string(5000, 'z'));
        page.carryOn();
        spinUntil([&] { return !playerChanged.isEmpty(); });
        expect(!playerChanged.isEmpty() && page.canCarryOn(), what + "the question is asked");
        mustHappen(seabass::testing::pullStick(target, away));
        seabass::gui::StickEvents::instance().announceStickGone(mount);
        spinABit();
        page.carryOnAnyway();
        spinABit();
        expect(runs == 1 && !page.canCarryOn(), what + "nothing runs and the offer is gone");
        expect(page.errorMessage().contains(QStringLiteral("pulled out again before Carry On began")),
               what + "the page says the offer was lost", page.errorMessage().toStdString());
        return;
    } else if (c == Case::SlowStickAtCarryOn) {
        // The look for a player's changes gets a time limit (review
        // SHOULD): a stick that does not answer is asked about.
        std::atomic<bool> letGo = false;
        RestoreStickBackupController::setPlayerCheckHookForTesting([&letGo] {
            seabass::tests::holdUntil("the look for a player's changes, on a stick that does not answer",
                                      [&letGo] { return letGo.load(); });
        });
        page.setPlayerCheckLimitForTesting(200);
        page.carryOn();
        spinUntil([&] { return !playerChanged.isEmpty() || runs > 1; });
        const bool asked = playerChanged.contains(QStringLiteral("Not known: the USB Stick did not answer in time"));
        const bool offered = page.canCarryOn();
        letGo = true;
        spinABit();
        RestoreStickBackupController::setPlayerCheckHookForTesting({});
        expect(asked && runs == 1 && offered, what + "the time limit asks, nothing runs and the offer stays",
               playerChanged.join(QLatin1Char(',')).toStdString());
        spinABit();
        expect(runs == 1 && playerChanged.size() == 1, what + "the late answer is not acted on");
        page.carryOnAnyway();
    } else if (c == Case::PulledAgainBeforeThePlan) {
        // Cut before it stamped the player's files (review SHOULD): the
        // first run's stamps must stay, so the Carry On after it still
        // sees a player's change.
        // Pulled while the backup is still being opened: the run never
        // got as far as its plan, so it made no stamps of its own.
        std::atomic<bool> cutAgain = false;
        restoreArchiveReadForTesting = [&cutAgain, mount, target, away] {
            if (cutAgain.exchange(true)) {
                return;
            }
            mustHappen(seabass::testing::pullStick(target, away));
            QMetaObject::invokeMethod(
                qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); },
                Qt::QueuedConnection);
        };
        page.carryOn();
        spinUntil([&] { return runs == 2 && !page.busy(); });
        restoreArchiveReadForTesting = {};
        spinABit();
        expect(cutAgain && runs == 2 && !outcomes.isEmpty() && outcomes.back() != QStringLiteral("done"),
               what + "the Carry On was cut", outcomes.join(QLatin1Char(',')).toStdString());
        f.putBack();
        spinUntil([&] { return page.canCarryOn(); });
        expect(page.canCarryOn() && runs == 2, what + "back again: Carry On is offered again");
        writeFile(f.target / "PIONEER" / "rekordbox" / "export.pdb", std::string(5000, 'z'));
        page.carryOn();
        spinUntil([&] { return !playerChanged.isEmpty() || runs > 2; });
        expect(playerChanged.contains(QStringLiteral("PIONEER/rekordbox/export.pdb")) && runs == 2,
               what + "the next Carry On still names the player's change", playerChanged.join(QLatin1Char(',')).toStdString());
        return;
    } else if (c == Case::PulledAgainWhileComparing || c == Case::CancelledWhileComparing) {
        // Cut again before Carry On wrote anything (review SHOULD): the
        // stick is still half restored from the first run, and the page
        // must not say nothing was changed.
        std::atomic<bool> cutAgain = false;
        const bool pull = c == Case::PulledAgainWhileComparing;
        RestoreStickBackupController::setRestoreProgressHookForTesting(
            [&cutAgain, pull, mount, target, away](const RestoreProgress &progress, CancellationToken &cancel) {
                if (progress.phase != RestoreProgress::Phase::Comparing || cutAgain.exchange(true)) {
                    return;
                }
                if (!pull) {
                    cancel.cancel();
                    return;
                }
                mustHappen(seabass::testing::pullStick(target, away));
                QMetaObject::invokeMethod(
                    qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); },
                    Qt::QueuedConnection);
            });
        page.carryOn();
        spinUntil([&] { return runs == 2 && !page.busy(); });
        RestoreStickBackupController::setRestoreProgressHookForTesting({});
        spinABit();
        const QString said = page.errorMessage() + QLatin1Char('|') + page.statusMessage();
        expect(cutAgain && runs == 2 && !outcomes.isEmpty()
                   && outcomes.back() == QLatin1String(pull ? "removedStillPartly" : "cancelledStillPartly"),
               what + "the outcome says the stick is still partly restored", outcomes.join(QLatin1Char(',')).toStdString());
        expect(said.contains(QStringLiteral("still only partly restored")) && !said.contains(QStringLiteral("nothing was changed"))
                   && !said.contains(QStringLiteral("before anything was written")),
               what + "the page says it is still partly restored", said.toStdString());
        expect(!page.result().contains(QStringLiteral("leftPartly")) || page.result().value(QStringLiteral("leftPartly")).toBool(),
               what + "a report, if any, is not headed finished");
        if (pull) {
            f.putBack();
            spinUntil([&] { return page.canCarryOn(); });
            expect(page.canCarryOn() && runs == 2, what + "back again: Carry On is offered again");
        }
        return;
    } else {
        page.carryOn();
    }
    spinUntil([&] { return runs == 2 && !page.busy(); });
    expect(runs == 2 && !outcomes.isEmpty() && outcomes.back() == QStringLiteral("done"),
           what + "Carry On restored again, to the end", outcomes.join(QLatin1Char(',')).toStdString());
    expect(restoredWhole(f), what + "the stick holds the backup's files");
    expect(!page.result().value(QStringLiteral("leftPartly")).toBool(), what + "the report is headed finished");
    if (exact) {
        expect(!fs::exists(f.target / "Contents" / "old-extra.mp3"), what + "the extra from before the stop is removed");
        expect(fs::exists(f.target / "Contents" / "added-later.mp3")
                   && fs::exists(f.target / "Contents" / "New Folder" / "c.mp3"),
               what + "files added after the stop stay");
        expect(page.statusMessage().contains(QStringLiteral("not on the USB Stick when the restore began"))
                   && page.statusMessage().contains(QStringLiteral("Contents/added-later.mp3"))
                   && page.statusMessage().contains(QStringLiteral("Contents/New Folder/c.mp3")),
               what + "the page names them", page.statusMessage().toStdString());
        expect(page.result().value(QStringLiteral("keptAddedAfterStop")).toList().size() == 3,
               what + "the report lists them (and the new log)");
        expect(fs::exists(f.target / "Contents" / "changed-extra.mp3")
                   && fs::file_size(f.target / "Contents" / "changed-extra.mp3") == 2000,
               what + "an extra changed after the stop stays");
        expect(page.statusMessage().contains(QStringLiteral("changed after the restore stopped: Contents/changed-extra.mp3")),
               what + "the page names the changed extra", page.statusMessage().toStdString());
        expect(page.result().value(QStringLiteral("keptChangedAfterStop")).toList().size() == 2,
               what + "the report lists the changed extras apart (the file and the log)");
        // Follow-up review item 2: a database and its -wal and -journal
        // are one. Any of them new or changed keeps all of them. An -shm
        // is never in a backup nor an extra (the tree walk leaves it out),
        // so it stays where it is and is not named.
        const fs::path lib = f.target / "Extra Library";
        expect(fs::exists(lib / "m.db") && fs::exists(lib / "m.db-wal"),
               what + "a new log keeps its unchanged database");
        expect(fs::exists(lib / "s.db") && fs::exists(lib / "s.db-shm") && fs::exists(lib / "s.db-wal")
                   && fs::file_size(lib / "s.db-wal") == 900,
               what + "a changed log keeps its database and -shm");
        expect(page.statusMessage().contains(QStringLiteral("a database is kept with its log"))
                   && page.statusMessage().contains(QStringLiteral("Extra Library/m.db"))
                   && page.statusMessage().contains(QStringLiteral("Extra Library/s.db."))
                   && !page.statusMessage().contains(QStringLiteral("s.db-shm")),
               what + "the page names the database files kept with a changed one", page.statusMessage().toStdString());
        expect(page.result().value(QStringLiteral("keptWithChangedDatabase")).toList().size() == 2,
               what + "the report lists them apart");
    }
    expect(!page.canCarryOn() && !page.rerunForTesting().waiting(), what + "nothing is offered any more");
}

// Review MUST 4: a pull heard only after the run ended still counts when
// how the run failed fits it. `archiveSide`: the backup's stick goes, and
// every read of the backup after that fails; otherwise the target goes
// but its mount still answers, so writes fail with the folder still there.
void aLatePullAfterFailedIoIsWaitedFor(bool archiveSide)
{
    const std::string what = archiveSide ? "late pull of the backup's stick: " : "late pull, mount still answers: ";
    Fixture f(archiveSide);
    RestoreStickBackupController page;
    page.rerunForTesting().watchForTesting().setCheck(
        [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
    QStringList outcomes;
    QObject::connect(&page, &RestoreStickBackupController::outcome, &page,
                     [&outcomes](const QString &kind, const QString &, int) { outcomes << kind; });
    int runs = 0;
    bool wasBusy = false;
    QObject::connect(&page, &RestoreStickBackupController::busyChanged, &page, [&] {
        if (page.busy() && !wasBusy) {
            ++runs;
        }
        wasBusy = page.busy();
    });

    const fs::path archiveAway = f.root / "ARCH-away";
    std::atomic<bool> pulled = false;
    std::atomic<bool> readsFail = false;
    restoreArchiveReadForTesting = [&readsFail] {
        if (readsFail) {
            throw ArchiveIoError("Input/output error");
        }
    };
    const fs::path target = f.target;
    const fs::path away = f.away;
    const fs::path archiveStick = f.archiveStick;
    RestoreStickBackupController::setRestoreProgressHookForTesting(
        [&, archiveSide](const RestoreProgress &progress, CancellationToken &) {
            if (progress.phase != RestoreProgress::Phase::Writing || pulled.exchange(true)) {
                return;
            }
            if (archiveSide) {
                mustHappen(seabass::testing::pullStick(archiveStick, archiveAway));
                readsFail = true;
            } else {
                // The old mount point answers, but nothing can be made on it.
                mustHappen(seabass::testing::pullStick(target, away));
                writeFile(target / "Contents", "");
                writeFile(target / "PIONEER", "");
            }
        });

    page.setArchivePath(pathToQString(f.archive));
    page.analyze(f.mount());
    spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
    runs = 0;
    page.restore(f.mount(), false);
    spinUntil([&] { return runs == 1 && !page.busy(); });
    RestoreStickBackupController::setRestoreProgressHookForTesting({});
    // The system tells of the pull only now, after the run ended.
    const QString gone = archiveSide ? pathToQString(f.archiveStick) : f.mount();
    seabass::gui::StickEvents::instance().announceStickGone(gone);
    spinABit();
    expect(pulled && runs == 1 && !outcomes.isEmpty() && outcomes.back() != QStringLiteral("done"),
           what + "the first run ran and did not finish", outcomes.join(QLatin1Char(',')).toStdString());
    expect(page.rerunForTesting().waiting(), what + "the late pull is waited for");
    expect(page.statusMessage().contains(QStringLiteral("only partly restored")),
           what + "the page says the stick is only partly restored", page.statusMessage().toStdString());
    // The waiting line names the stick that went (delta review SHOULD 5).
    const QString waiting = page.waitingText();
    if (archiveSide) {
        expect(waiting.contains(QStringLiteral("holding the backup")) && waiting.contains(QDir::toNativeSeparators(gone))
                   && waiting.contains(QStringLiteral("Plug the backup's stick back in"))
                   && waiting.contains(QDir::toNativeSeparators(f.mount()) + QStringLiteral(" is only partly restored")),
               what + "the waiting line names the backup's stick as the one to plug in", waiting.toStdString());
    } else {
        expect(waiting.startsWith(QStringLiteral("The USB Stick is only partly restored. Plug it back in")),
               what + "the waiting line names the restored stick", waiting.toStdString());
    }

    readsFail = false;
    if (archiveSide) {
        mustHappen(seabass::testing::putStickBack(archiveAway, archiveStick));
        seabass::gui::StickEvents::instance().announceStickBack(gone, QStringLiteral("hardware"), QStringLiteral("uuid-R"));
    } else {
        fs::remove_all(f.target);
        f.putBack();
    }
    spinUntil([&] { return page.canCarryOn(); });
    expect(page.canCarryOn(), what + "back, Carry On is offered");
    if (page.canCarryOn()) {
        page.carryOn();
        spinUntil([&] { return runs == 2 && !page.busy(); });
        expect(restoredWhole(f), what + "Carry On restored the backup's files");
    }
    restoreArchiveReadForTesting = {};
}

// Pulled, and restored again without Carry On, as after a start of Seabass
// (#604): a song the pull cut short can have its size and time without all of
// its content. It is found and written again, and once the restore is
// complete no later one reads every file for it.
void aPulledRestoreStartedAgainIsWhole()
{
    const std::string what = "pulled, then restored again: ";
    Fixture f(false);
    const QString mount = f.mount();
    std::atomic<bool> pulled = false;
    std::atomic<bool> compared = false;
    std::atomic<bool> stops = false;
    seabass::infrastructure::media::setStandInSticksForTesting([root = f.target] {
        DetectedStick stick;
        stick.devicePath = "/dev/seabass-test-sdz1";
        stick.mountPoint = seabass::pathToUtf8(root);
        stick.label = "SOURCE";
        stick.mounted = true;
        return std::vector<DetectedStick>{stick};
    });
    // A new page each time, as after a start of Seabass.
    const auto restoreOnce = [&]() -> QString {
        RestoreStickBackupController page;
        page.rerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        QStringList outcomes;
        QObject::connect(&page, &RestoreStickBackupController::outcome, &page,
                         [&outcomes](const QString &kind, const QString &, int) { outcomes << kind; });
        page.setArchivePath(pathToQString(f.archive));
        page.refresh();
        spinUntil([&] { return !page.disks().isEmpty(); });
        page.analyze(mount);
        spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
        compared = false;
        page.restore(mount, false);
        spinUntil([&] { return !page.busy() && !outcomes.isEmpty(); });
        spinABit();
        return outcomes.join(QLatin1Char(','));
    };
    RestoreStickBackupController::setRestoreProgressHookForTesting(
        [&](const RestoreProgress &progress, CancellationToken &cancel) {
            if (stops && progress.phase == RestoreProgress::Phase::Writing) {
                cancel.cancel();
            }
            compared = compared || progress.phase == RestoreProgress::Phase::Comparing;
            if (progress.phase != RestoreProgress::Phase::Writing || pulled.exchange(true)) {
                return;
            }
            mustHappen(seabass::testing::pullStick(f.target, f.away));
            QMetaObject::invokeMethod(
                qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); }, Qt::QueuedConnection);
        });
    const QString first = restoreOnce();
    expect(pulled && first != QStringLiteral("done"), what + "the first one is cut off", first.toStdString());
    f.putBack();
    const fs::path cut = f.target / "Contents" / "Sub" / "b.mp3";
    writeFile(cut, std::string(100'000, 'b') + std::string(200'000, '\0'));
    fs::last_write_time(cut, fs::last_write_time(f.source / "Contents" / "Sub" / "b.mp3"));

    const QString second = restoreOnce();
    expect(second == QStringLiteral("done") && restoredWhole(f), what + "the song cut short is whole again", second.toStdString());
    expect(compared, what + "every file was compared");
    const QString third = restoreOnce();
    expect(third == QStringLiteral("done") && !compared, what + "complete: the next one reads none", third.toStdString());

    // Stopped by the person, with all it wrote on the stick: nothing to doubt.
    writeFile(cut, std::string(1000, 'o'));
    stops = true;
    const QString stopped = restoreOnce();
    stops = false;
    expect(stopped != QStringLiteral("done"), what + "one that is cancelled", stopped.toStdString());
    const QString after = restoreOnce();
    expect(after == QStringLiteral("done") && !compared && restoredWhole(f), what + "the one after it reads none either",
           after.toStdString());
    seabass::infrastructure::media::setStandInSticksForTesting({});
}

// A first run cut before it wrote anything (delta review SHOULD 5): the
// stick waited for was not written to, and the waiting line says so
// instead of calling it partly restored.
void aFirstRunCutBeforeAnyWriteSaysSo()
{
    const std::string what = "first run cut before any write: ";
    Fixture f(false);
    RestoreStickBackupController page;
    page.rerunForTesting().watchForTesting().setCheck(
        [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
    int runs = 0;
    bool wasBusy = false;
    QObject::connect(&page, &RestoreStickBackupController::busyChanged, &page, [&] {
        if (page.busy() && !wasBusy) {
            ++runs;
        }
        wasBusy = page.busy();
    });
    const QString mount = f.mount();
    const fs::path target = f.target;
    const fs::path away = f.away;
    std::atomic<bool> cut = false;
    page.setArchivePath(pathToQString(f.archive));
    page.analyze(mount);
    spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
    // Set only now: the look at the backup above reads it too.
    restoreArchiveReadForTesting = [&cut, mount, target, away] {
        if (cut.exchange(true)) {
            return;
        }
        mustHappen(seabass::testing::pullStick(target, away));
        QMetaObject::invokeMethod(
            qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); }, Qt::QueuedConnection);
    };
    runs = 0;
    page.restore(mount, false);
    spinUntil([&] { return runs == 1 && !page.busy(); });
    restoreArchiveReadForTesting = {};
    spinABit();
    const QString waiting = page.waitingText();
    expect(cut && page.rerunForTesting().waiting(), what + "the run was cut and the stick is waited for");
    expect(waiting.contains(QStringLiteral("before anything was written")) && !waiting.contains(QStringLiteral("partly restored")),
           what + "the waiting line says nothing was written", waiting.toStdString());
    page.rerunForTesting().cancel();
}

// The record of a restore that did not finish (#232, review MUST 3):
// noted before the first write, kept when the run is cut off, gone once a
// restore of that stick ends complete or the user leaves the stick as it
// is. A stick with no strong identity gets no record, and the page says so.
void theRecordFollowsTheRestore(bool withIdentity, bool leaveItAfterwards)
{
    const std::string what = std::string(withIdentity ? "record" : "record, no identity")
                             + (leaveItAfterwards ? ", left as it is: " : ": ");
    Fixture f(false);
    if (!withIdentity) {
        f.targetId.clear();
    }
    seabass::gui::UnfinishedRestoreStore store;
    RestoreStickBackupController page;
    page.rerunForTesting().watchForTesting().setCheck(
        [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
    int runs = 0;
    bool wasBusy = false;
    QObject::connect(&page, &RestoreStickBackupController::busyChanged, &page, [&] {
        if (page.busy() && !wasBusy) {
            ++runs;
        }
        wasBusy = page.busy();
    });

    std::atomic<bool> pulled = false;
    std::atomic<bool> notedBeforeWrite = false;
    const QString mount = f.mount();
    const fs::path target = f.target;
    const fs::path away = f.away;
    const QString id = QStringLiteral("uuid-T");
    RestoreStickBackupController::setRestoreProgressHookForTesting(
        [&, mount, target, away](const RestoreProgress &progress, CancellationToken &) {
            if (progress.phase != RestoreProgress::Phase::Writing || pulled.exchange(true)) {
                return;
            }
            const auto at = seabass::gui::UnfinishedRestoreStore(store.path()).find(id);
            notedBeforeWrite = at.lookup == seabass::gui::UnfinishedRestoreStore::Lookup::Found
                               && at.restore.stoppedUtc.isEmpty();
            mustHappen(seabass::testing::pullStick(target, away));
            QMetaObject::invokeMethod(
                qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); }, Qt::QueuedConnection);
        });

    page.setArchivePath(pathToQString(f.archive));
    page.analyze(mount);
    spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
    runs = 0;
    page.restore(mount, true);
    spinUntil([&] { return runs == 1 && !page.busy(); });
    RestoreStickBackupController::setRestoreProgressHookForTesting({});
    spinABit();
    expect(pulled && runs == 1, what + "the first run ran and was cut off");

    if (!withIdentity) {
        expect(!notedBeforeWrite && store.find(id).lookup == seabass::gui::UnfinishedRestoreStore::Lookup::None,
               what + "nothing is noted");
        const QString shown = page.statusMessage() + page.errorMessage();
        expect(shown.contains(QStringLiteral("cannot recognise this USB Stick")),
               what + "the page says it will not be remembered", shown.toStdString());
        return;
    }
    expect(notedBeforeWrite.load(), what + "noted before the first write");
    const auto kept = store.find(id);
    expect(kept.lookup == seabass::gui::UnfinishedRestoreStore::Lookup::Found && !kept.restore.stoppedUtc.isEmpty()
               && kept.restore.backupName == QStringLiteral("SOURCE") && kept.restore.exact,
           what + "kept after the cut, with when it stopped, the backup and the mode");

    f.putBack();
    spinUntil([&] { return page.canCarryOn(); });
    const QVariantMap shown = page.unfinishedRestoreFor(mount);
    expect(shown.value(QStringLiteral("found")).toBool()
               && shown.value(QStringLiteral("backupName")).toString() == QStringLiteral("SOURCE")
               && shown.value(QStringLiteral("archiveFound")).toBool()
               && !shown.value(QStringLiteral("archiveChanged")).toBool(),
           what + "the page is told which backup did not finish");

    if (leaveItAfterwards) {
        page.dropRerun();
        page.leaveStickAsItIs(mount);
        expect(store.find(id).lookup == seabass::gui::UnfinishedRestoreStore::Lookup::None
                   && page.unfinishedRestoreFor(mount).isEmpty(),
               what + "leaving the stick as it is forgets the record");
        return;
    }
    // A backup of the half-restored stick asks first (review MUST 3). The
    // stick reads as the one the backup came from, as it does when a stick
    // is restored from its own backup: the run's search then finds that
    // backup by its identifier (delta review MUST 1 and 2).
    {
        seabass::gui::StickBackupController::setStickReaderForTesting([](const QString &) {
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = "uuid-S";
            return info;
        });
        seabass::gui::StickBackupController backup;
        QVariantMap asked;
        int askedTimes = 0;
        QObject::connect(&backup, &seabass::gui::StickBackupController::halfRestoredStick, &backup,
                         [&](const QVariantMap &info) {
                             asked = info;
                             ++askedTimes;
                         });
        const fs::path backups = f.archive.parent_path();
        const QString backupsQ = pathToQString(backups);
        const QString rekordbox = pathToQString(f.target / "PIONEER");
        // Byte for byte, not by size and time: an update in place that
        // kept both would still have replaced the good copy.
        const std::string goodBytes = readFile(f.archive);
        const auto goodUnchanged = [&] { return readFile(f.archive) == goodBytes; };
        backup.configure(QStringLiteral("SOURCE"), rekordbox, QString(), backupsQ);
        spinUntil([&] { return !backup.busy(); });
        backup.backUp();
        spinABit();
        expect(askedTimes == 1 && asked.value(QStringLiteral("sameBackup")).toBool()
                   && asked.value(QStringLiteral("backupName")).toString() == QStringLiteral("SOURCE") && !backup.busy()
                   && goodUnchanged(),
               what + "backing up over the backup it came from asks first and writes nothing");
        // New Backup: that new file, never the good one the search finds.
        backup.backUpToNewFile();
        spinUntil([&] { return !backup.busy(); });
        expect(askedTimes == 1 && fs::exists(backups / "SOURCE (2).zip") && goodUnchanged(),
               what + "New Backup writes a new file and leaves the restored one as it was",
               backup.errorMessage().toStdString());
        const auto secondTime = fs::exists(backups / "SOURCE (2).zip")
            ? fs::last_write_time(backups / "SOURCE (2).zip")
            : fs::file_time_type();
        // The answer is for one backup and one run: a typed name, Back It
        // Up Anyway, then the old name again asks again.
        backup.setBackupName(QStringLiteral("TEST"));
        spinUntil([&] { return !backup.busy(); });
        backup.backUp();
        spinABit();
        expect(askedTimes == 2 && !asked.value(QStringLiteral("sameBackup")).toBool() && !backup.busy(),
               what + "a backup into another file asks too");
        // Agreed for another backup than the page's by now: asked again.
        backup.backUpAnyway(pathToQString(f.archive));
        spinABit();
        expect(askedTimes == 3 && !backup.busy() && !fs::exists(backups / "TEST.zip") && goodUnchanged(),
               what + "a yes for another backup is asked again, and writes nothing");
        backup.backUpAnyway(asked.value(QStringLiteral("archive")).toString());
        spinUntil([&] { return !backup.busy(); });
        expect(fs::exists(backups / "TEST.zip") && goodUnchanged(), what + "agreed, the typed name gets the backup",
               backup.errorMessage().toStdString());
        backup.setBackupName(QStringLiteral("SOURCE"));
        spinUntil([&] { return !backup.busy(); });
        backup.backUp();
        spinABit();
        expect(askedTimes == 4 && asked.value(QStringLiteral("sameBackup")).toBool() && !backup.busy()
                   && goodUnchanged(),
               what + "back on the restored backup's name, it asks again and writes nothing");
        // The run's own search moves off the file agreed to: refused, and
        // asked again for the one it found.
        backup.configure(QStringLiteral("OTHER"), rekordbox, QString(), backupsQ);
        backup.backUp();
        expect(askedTimes == 5 && !asked.value(QStringLiteral("sameBackup")).toBool(),
               what + "a backup to a free name asks");
        backup.backUpAnyway(asked.value(QStringLiteral("archive")).toString());
        spinUntil([&] { return !backup.busy(); });
        const bool secondUnchanged = !fs::exists(backups / "SOURCE (2).zip")
            || fs::last_write_time(backups / "SOURCE (2).zip") == secondTime;
        expect(goodUnchanged() && secondUnchanged && backup.errorMessage().contains(QStringLiteral("Nothing was written")),
               what + "a run whose search finds this stick's backup does not update it unasked",
               backup.errorMessage().toStdString());
        spinABit();
        backup.backUp();
        spinABit();
        expect(askedTimes == 6 && goodUnchanged(), what + "and asks for that backup");
        seabass::gui::StickBackupController::setStickReaderForTesting({});
    }
    // So does a copy from it: its backup step would update that backup,
    // and the new stick would get the half library.
    {
        seabass::gui::CloneStickController clone;
        QVariantMap asked;
        int askedTimes = 0;
        QObject::connect(&clone, &seabass::gui::CloneStickController::halfRestoredSource, &clone,
                         [&](const QVariantMap &info) {
                             asked = info;
                             ++askedTimes;
                         });
        const fs::path cloneTarget = f.target.parent_path() / "clone-target";
        fs::create_directories(cloneTarget);
        const auto archiveTime = fs::last_write_time(f.archive);
        const auto archiveSize = fs::file_size(f.archive);
        clone.configure(QStringLiteral("SOURCE"), pathToQString(f.target / "PIONEER"), QString(),
                        pathToQString(cloneTarget), QStringLiteral("COPY"), pathToQString(f.archive.parent_path()));
        spinUntil([&] { return !clone.busy(); });
        clone.start(false);
        spinABit();
        expect(askedTimes == 1 && asked.value(QStringLiteral("sameBackup")).toBool()
                   && asked.value(QStringLiteral("backupName")).toString() == QStringLiteral("SOURCE") && !clone.busy()
                   && fs::last_write_time(f.archive) == archiveTime && fs::file_size(f.archive) == archiveSize
                   && !fs::exists(cloneTarget / "PIONEER"),
               what + "a copy from the half-restored stick asks first and writes nothing");
    }

    expect(page.canCarryOn(), what + "back, Carry On is offered");
    if (page.canCarryOn()) {
        // The stick does not answer (#637): said, and the offer stays.
        const auto letGo = std::make_shared<std::atomic<bool>>(false);
        const auto hanging = std::make_shared<std::atomic<int>>(0);
        RestoreStickBackupController::setTargetAskedHookForTesting([letGo, hanging] {
            ++*hanging;
            seabass::tests::holdUntil("the stick that does not answer", [&] { return letGo->load(); });
            --*hanging;
        });
        driveAnswersWithinMs = 500;
        page.carryOn();
        spinUntil([&] { return page.canTryAgain(); });
        expect(page.errorMessage().contains(QStringLiteral("doesn't answer. Nothing was written to it.")) && page.canCarryOn()
                   && runs == 1 && !page.busy() && hanging->load() == 1,
               what + "a stick that does not answer is said, and Carry On stays", page.errorMessage().toStdString());
        *letGo = true;
        spinUntil([&] { return hanging->load() == 0; });
        RestoreStickBackupController::setTargetAskedHookForTesting({});
        driveAnswersWithinMs = 30000;

        page.carryOn();
        spinUntil([&] { return runs == 2 && !page.busy(); });
        expect(store.find(id).lookup == seabass::gui::UnfinishedRestoreStore::Lookup::None,
               what + "gone once the restore finished");
        // The good backup, kept through every question above, restores
        // the whole library.
        expect(restoredWhole(f), what + "restored from the kept backup, the stick holds all of it");
    }
}


// How a restore's end settles its record (delta review MUST 3): one where
// every file got there is complete, one that missed files keeps the record
// and says so, one that wrote nothing leaves the record as it was.
void recordEndingsFollowTheSummary()
{
    using Ending = RestoreStickBackupController::RecordEnding;
    const auto kindOf = [](const RestoreSummary &s) { return RestoreStickBackupController::recordEndingFor(s); };
    RestoreSummary s;
    s.status = RestoreSummary::Status::Restored;
    expect(kindOf(s).kind == Ending::Kind::Complete, "ending: restored is complete");

    s.status = RestoreSummary::Status::RestoredWithProblems;
    s.warnings = {"the library check found 2 tracks without a file"};
    s.rejected = {{"../evil", "outside the stick"}};
    s.partial.push_back({});
    s.filesHeldBack = 1;
    expect(kindOf(s).kind == Ending::Kind::Complete,
           "ending: problems that restoring again would not change leave it complete");
    s.databasesNotConfirmed = 1;
    expect(kindOf(s).kind == Ending::Kind::EndedWithProblems && kindOf(s).filesMissed == 1,
           "ending: a database the drive did not confirm keeps the record");
    s.databasesNotConfirmed = 0;

    s.writeErrors = {"Contents/a.mp3: no space", "Contents/b.mp3: input/output error"};
    auto e = kindOf(s);
    expect(e.kind == Ending::Kind::EndedWithProblems && e.filesMissed == 2,
           "ending: files that could not be written keep the record and count them");

    s.writeErrors.clear();
    s.archiveReadFailed = true;
    e = kindOf(s);
    expect(e.kind == Ending::Kind::EndedWithProblems && e.filesMissed == 0,
           "ending: a backup read that failed part way keeps the record, count unknown");

    RestoreSummary untouched;
    untouched.status = RestoreSummary::Status::Failed;
    untouched.stickUntouched = true;
    expect(kindOf(untouched).kind == Ending::Kind::NothingWritten, "ending: nothing written");
    untouched.status = RestoreSummary::Status::Cancelled;
    expect(kindOf(untouched).kind == Ending::Kind::NothingWritten, "ending: cancelled before a write");

    RestoreSummary cut;
    cut.status = RestoreSummary::Status::Cancelled;
    expect(kindOf(cut).kind == Ending::Kind::Stopped, "ending: cancelled after writing is stopped");
    cut.status = RestoreSummary::Status::Failed;
    cut.driveRemoved = true;
    expect(kindOf(cut).kind == Ending::Kind::Stopped, "ending: a pull is stopped");
}

// A restore that ends with files missed keeps the stick's record, marked
// as ended with problems and with the count, and the page says so.
void aRestoreWithMissedFilesKeepsItsRecord()
{
    const std::string what = "missed files: ";
    Fixture f(false);
    // A folder where the backup has a file: its write fails, the rest goes on.
    writeFile(f.target / "Contents" / "Sub" / "b.mp3" / "inside", "x");
    seabass::gui::UnfinishedRestoreStore store;
    RestoreStickBackupController page;
    const QString mount = f.mount();
    page.setArchivePath(pathToQString(f.archive));
    page.analyze(mount);
    spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
    page.restore(mount, false);
    spinUntil([&] { return !page.busy(); });
    spinABit();
    const auto kept = store.find(QStringLiteral("uuid-T"));
    expect(kept.lookup == seabass::gui::UnfinishedRestoreStore::Lookup::Found && kept.restore.endedWithProblems
               && kept.restore.filesMissed == 1 && !kept.restore.stoppedUtc.isEmpty(),
           what + "the record stays, ended with problems, one file missed",
           std::to_string(int(kept.lookup)) + " " + std::to_string(kept.restore.filesMissed));
    const QVariantMap shown = page.unfinishedRestoreFor(mount);
    expect(shown.value(QStringLiteral("endedWithProblems")).toBool()
               && shown.value(QStringLiteral("filesMissed")).toLongLong() == 1,
           what + "the page is told it ended with problems");
    store.remove(QStringLiteral("uuid-T"));
}

// Exits before the first write say nothing was written and leave the
// stick's record as it was (delta review MUST 4).
enum class EarlyExit { Locked, Unreadable, NoRoom, Cancelled };

std::string nameOf(EarlyExit e)
{
    switch (e) {
    case EarlyExit::Locked:
        return "locked";
    case EarlyExit::Unreadable:
        return "unreadable";
    case EarlyExit::NoRoom:
        return "no room";
    case EarlyExit::Cancelled:
        return "cancelled";
    }
    return {};
}

void anEarlyExitWritesNothing(EarlyExit how, bool partly)
{
    const std::string what = "early exit, " + nameOf(how) + (partly ? ", partly restored: " : ": ");
    Fixture f(false);
    const std::string aBefore = readFile(f.target / "Contents" / "a.mp3");
    const std::string pdbBefore = readFile(f.target / "PIONEER" / "rekordbox" / "export.pdb");
    RestoreOptions options;
    options.archivePath = f.archive;
    options.targetRoot = f.target;
    options.targetPartlyRestored = partly;
    std::unique_ptr<seabass::infrastructure::backup::StickWriteLock> held;
    switch (how) {
    case EarlyExit::Locked:
        held = std::make_unique<seabass::infrastructure::backup::StickWriteLock>(
            seabass::infrastructure::stick_backup::journal::lockPathFor(f.archive));
        break;
    case EarlyExit::Unreadable:
        options.archivePath = f.root / "Backups" / "junk.zip";
        writeFile(options.archivePath, std::string(5000, 'j'));
        break;
    case EarlyExit::NoRoom:
        options.freeBytesForTesting = [](const fs::path &) { return std::uint64_t(1000); };
        break;
    case EarlyExit::Cancelled: {
        CancellationToken token;
        token.cancel();
        options.cancel = token;
        break;
    }
    }
    const RestoreSummary s = RestoreStickBackup::execute(options);
    const bool saysNothing = s.message.find("nothing was changed") != std::string::npos;
    const bool saysPartly = s.message.find("still only partly restored") != std::string::npos;
    expect(s.status != RestoreSummary::Status::Restored && s.stickUntouched, what + "ends untouched", s.message);
    expect(s.stillPartlyRestored == partly && saysNothing == !partly && saysPartly == partly,
           what + "says what the stick holds", s.message);
    expect(readFile(f.target / "Contents" / "a.mp3") == aBefore
               && readFile(f.target / "PIONEER" / "rekordbox" / "export.pdb") == pdbBefore
               && !fs::exists(f.target / "Contents" / "Sub"),
           what + "the stick is as it was");
}

// The page, with the backup locked by another Seabass: nothing is noted
// for a stick that had no record, a record already there keeps its stop
// time, and a stick with no identity is not called partly restored.
void aLockedBackupLeavesTheRecordAlone(int variant)
{
    const bool priorRecord = variant == 1;
    const bool withIdentity = variant != 2;
    const std::string what = std::string("locked backup")
                             + (priorRecord ? ", record before: " : withIdentity ? ": " : ", no identity: ");
    Fixture f(false);
    if (!withIdentity) {
        f.targetId.clear();
    }
    seabass::gui::UnfinishedRestoreStore store;
    const QString id = QStringLiteral("uuid-T");
    seabass::gui::UnfinishedRestore before;
    before.strongId = id;
    before.stickLabel = QStringLiteral("TARGET");
    before.archivePath = pathToQString(f.archive);
    before.archiveSize = qint64(fs::file_size(f.archive));
    before.backupName = QStringLiteral("SOURCE");
    before.startedUtc = QStringLiteral("2026-12-01T10:00:00Z");
    before.stoppedUtc = QStringLiteral("2026-12-01T10:05:00Z");
    if (priorRecord) {
        expect(store.put(before), what + "the record is put first");
    }
    RestoreStickBackupController page;
    const QString mount = f.mount();
    page.setArchivePath(pathToQString(f.archive));
    page.analyze(mount);
    spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
    seabass::infrastructure::backup::StickWriteLock held(
        seabass::infrastructure::stick_backup::journal::lockPathFor(f.archive));
    int runs = 0;
    bool wasBusy = false;
    QObject::connect(&page, &RestoreStickBackupController::busyChanged, &page, [&] {
        if (page.busy() && !wasBusy) {
            ++runs;
        }
        wasBusy = page.busy();
    });
    page.restore(mount, false);
    spinUntil([&] { return runs >= 1 && !page.busy(); });
    spinABit();
    const auto now = store.find(id);
    if (priorRecord) {
        expect(now.lookup == seabass::gui::UnfinishedRestoreStore::Lookup::Found && now.restore == before,
               what + "the record is as it was", now.restore.stoppedUtc.toStdString());
    } else {
        expect(now.lookup == seabass::gui::UnfinishedRestoreStore::Lookup::None, what + "nothing is noted");
    }
    const QString shown = page.statusMessage() + page.errorMessage();
    expect(shown.contains(QStringLiteral("partly restored")) == priorRecord,
           what + (priorRecord ? "still partly restored" : "not called partly restored"), shown.toStdString());
    expect(!shown.contains(QStringLiteral("cannot recognise this USB Stick")),
           what + "no word about remembering a restore that wrote nothing", shown.toStdString());
    expect(readFile(f.target / "Contents" / "a.mp3") == std::string(400'000, 'o'), what + "the stick is as it was");
    store.remove(id);
}

// #499: before a restore starts, the page names every library on the stick
// whose last changes were not finished (a -wal or -journal beside it that
// the backup does not have), and says what the restore does with it.
void aStickNotEjectedProperlyIsNamed()
{
    const std::string what = "not ejected properly: ";
    Fixture f(false);
    const fs::path engine = fs::path("Engine Library") / "Database2";
    const fs::path pioneer = fs::path("PIONEER") / "rekordbox";
    writeFile(f.source / engine / "m.db", std::string(4096, 'm'));
    // The backup holds only a log of hm.db, not the database.
    writeFile(f.source / engine / "hm.db-wal", std::string(200, 'v'));
    fs::remove(f.archive);
    BackupStickOptions options;
    options.stickRoot = f.source;
    options.archivePath = f.archive;
    options.stickIdentifier = "uuid-S";
    options.stickLabel = "SOURCE";
    options.userName = "SOURCE";
    expect(BackupStick::execute(options).status == BackupOutcomeStatus::Complete, what + "backed up");
    // The backup's m.db is written over the stick's, which has a log.
    writeFile(f.target / engine / "m.db", std::string(4096, 'o'));
    writeFile(f.target / engine / "m.db-wal", std::string(100, 'w'));
    // hm.db stays as it is, with its own log.
    writeFile(f.target / engine / "hm.db", std::string(4096, 'h'));
    writeFile(f.target / engine / "hm.db-wal", std::string(300, 'x'));
    // Not in the backup at all: kept, or removed by an exact restore.
    writeFile(f.target / pioneer / "exportLibrary.db", std::string(4096, 'e'));
    writeFile(f.target / pioneer / "exportLibrary.db-journal", std::string(300, 'j'));
    // An empty log holds no changes.
    writeFile(f.target / engine / "sm.db", std::string(4096, 's'));
    writeFile(f.target / engine / "sm.db-wal", std::string());

    RestoreStickBackupController page;
    page.setArchivePath(pathToQString(f.archive));
    page.analyze(f.mount());
    spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
    const QVariantList notes = page.preview().value(QStringLiteral("logNotes")).toList();
    expect(notes.size() == 3, what + "three libraries are named", std::to_string(notes.size()));
    if (notes.size() != 3) {
        return;
    }
    const auto check = [&](int i, const QString &database, const QString &text, const QString &textExact) {
        const QVariantMap note = notes.at(i).toMap();
        expect(note.value(QStringLiteral("database")).toString() == database, what + "names " + database.toStdString(),
               note.value(QStringLiteral("database")).toString().toStdString());
        expect(note.value(QStringLiteral("text")).toString() == text, what + database.toStdString() + ": says what happens",
               note.value(QStringLiteral("text")).toString().toStdString());
        expect(note.value(QStringLiteral("textExact")).toString() == textExact,
               what + database.toStdString() + ": says what an exact restore does",
               note.value(QStringLiteral("textExact")).toString().toStdString());
    };
    const QString hm = QStringLiteral(
        "In the Engine DJ library (Engine Library/Database2/hm.db), the last changes were not finished: hm.db-wal lies "
        "beside it. The backup does not hold this library, so the restore leaves it as it is. To finish the changes, put "
        "the stick into the player or open it in Engine DJ, and eject it properly before you restore.");
    check(0, QStringLiteral("Engine Library/Database2/hm.db"), hm, hm);
    const QString m = QStringLiteral(
        "In the Engine DJ library (Engine Library/Database2/m.db), the last changes were not finished: m.db-wal lies "
        "beside it. The restore puts the backup's library in its place, and m.db-wal goes with the old one.");
    check(1, QStringLiteral("Engine Library/Database2/m.db"), m, m);
    check(2, QStringLiteral("PIONEER/rekordbox/exportLibrary.db"),
          QStringLiteral("In OneLibrary (PIONEER/rekordbox/exportLibrary.db), the last changes were not finished: "
                         "exportLibrary.db-journal lies beside it. The backup does not hold this library, so the restore "
                         "leaves it as it is. To finish the changes, put the stick into the player or open it in rekordbox, "
                         "and eject it properly before you restore."),
          QStringLiteral("In OneLibrary (PIONEER/rekordbox/exportLibrary.db), the last changes were not finished: "
                         "exportLibrary.db-journal lies beside it. The backup does not hold this library, so this exact "
                         "restore removes it, with exportLibrary.db-journal."));
    for (const QVariant &note : notes) {
        const QString text = note.toMap().value(QStringLiteral("text")).toString();
        expect(!text.contains(QStringLiteral("--")) && !text.contains(QChar(0x2014)), what + "no dashes on screen",
               text.toStdString());
    }
}

}  // namespace

// Files copied onto the stick after its number was shown (#631): an exact
// restore writes nothing, looks again, and asks the page to confirm again.
void anExactRestoreAsksAgainForFilesItDidNotCount()
{
    const std::string what = "Exact, files added after the preview: ";
    Fixture f(false, true);
    // The older library is an hour older too: files of the backup's size,
    // made in the same second as its own, are taken for the backup's.
    for (const char *file : {"Contents/a.mp3", "PIONEER/rekordbox/export.pdb"}) {
        fs::last_write_time(f.target / file, fs::last_write_time(f.source / file) - std::chrono::hours(1));
    }
    RestoreStickBackupController page;
    QStringList outcomes;
    QObject::connect(&page, &RestoreStickBackupController::outcome, &page,
                     [&outcomes](const QString &kind, const QString &, int) { outcomes << kind; });
    QStringList asked;
    qlonglong extrasWhenAsked = -1;
    QObject::connect(&page, &RestoreStickBackupController::confirmAgain, &page, [&](const QString &targetRoot) {
        asked << targetRoot;
        extrasWhenAsked = page.preview().value(QStringLiteral("extras")).toLongLong();
    });
    page.setArchivePath(pathToQString(f.archive));
    page.analyze(f.mount());
    spinUntil([&] { return !page.busy() && !page.preview().isEmpty(); });
    const qlonglong counted = page.preview().value(QStringLiteral("extras")).toLongLong();

    const std::string a = readFile(f.target / "Contents" / "a.mp3");
    writeFile(f.target / "Contents" / "copied-meanwhile.mp3", "new");
    page.restore(f.mount(), true);
    spinUntil([&] { return !asked.isEmpty() || outcomes.contains(QStringLiteral("done")); });
    expect(asked == QStringList{f.mount()}, what + "it asks again", asked.join(QLatin1Char(',')).toStdString());
    expect(extrasWhenAsked == counted + 1, what + "with the new number", std::to_string(extrasWhenAsked));
    expect(readFile(f.target / "Contents" / "copied-meanwhile.mp3") == "new"
               && fs::exists(f.target / "Contents" / "old-extra.mp3") && readFile(f.target / "Contents" / "a.mp3") == a,
           what + "nothing was removed or written");
    expect(!page.canCarryOn() && page.result().isEmpty(), what + "no report and no Carry On");

    // Confirmed with that number: now it runs.
    spinUntil([&] { return !page.busy(); });
    outcomes.clear();
    page.restore(f.mount(), true);
    spinUntil([&] { return !outcomes.isEmpty() && !page.busy(); });
    expect(restoredWhole(f) && !fs::exists(f.target / "Contents" / "copied-meanwhile.mp3"),
           what + "confirmed again, it restores and removes them", outcomes.join(QLatin1Char(',')).toStdString());
    expect(asked.size() == 1, what + "and does not ask a third time");
}

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path sandbox = seabass::testing::scratchRoot() / "restore_carry_on_test_home";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    seabass::testing::sandboxSeabassHome(sandbox / "home");
    seabass::testing::sandboxSettings(sandbox / "config");
    QCoreApplication app(argc, argv);

    for (const Case c : {Case::SameStickBack, Case::ArchiveOnAnotherStick, Case::BackWithDamage, Case::BackReadOnly,
                         Case::StoppedByTheUser, Case::PlayerChangedAFile, Case::AnotherStickAtCarryOn, Case::AnotherStickNotHeardOf,
                         Case::ExactKeepsFilesAddedAfterTheStop, Case::ArchiveChangedWhileAway,
                         Case::AnotherBackupPickedWhileWaiting, Case::LockedAtCarryOn, Case::BackupLockedAtCarryOn,
                         Case::PulledAgainWhileComparing, Case::CancelledWhileComparing,
                         Case::PulledAgainBeforeThePlan, Case::SlowStickAtCarryOn, Case::PulledWhileAsked}) {
        aPulledRestoreOffersCarryOn(c);
    }
    aLatePullAfterFailedIoIsWaitedFor(true);
    aLatePullAfterFailedIoIsWaitedFor(false);
    aPulledRestoreStartedAgainIsWhole();
    aFirstRunCutBeforeAnyWriteSaysSo();
    theRecordFollowsTheRestore(true, false);
    theRecordFollowsTheRestore(true, true);
    theRecordFollowsTheRestore(false, false);
    recordEndingsFollowTheSummary();
    aRestoreWithMissedFilesKeepsItsRecord();
    for (const EarlyExit e : {EarlyExit::Locked, EarlyExit::Unreadable, EarlyExit::NoRoom, EarlyExit::Cancelled}) {
        anEarlyExitWritesNothing(e, false);
        anEarlyExitWritesNothing(e, true);
    }
    for (int variant = 0; variant < 3; ++variant) {
        aLockedBackupLeavesTheRecordAlone(variant);
    }
    aStickNotEjectedProperlyIsNamed();
    anExactRestoreAsksAgainForFilesItDidNotCount();

    fs::remove_all(sandbox, ec);
    std::cout << (failures == 0 ? "all passed" : std::to_string(failures) + " FAILED") << std::endl;
    return failures == 0 ? 0 : 1;
}
