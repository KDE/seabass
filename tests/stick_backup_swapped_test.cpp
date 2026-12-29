// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Full Stick Backup when the stick the page looked at is not the one that
// is there any more: exchanged for another one with the same name at the
// same mount point, or pulled (#249). Every backup keeps holding the stick
// its identifier names.

#include <QCoreApplication>
#include <QDir>
#include <QMetaObject>
#include <QStringList>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "application/bounded_look.hpp"
#include "application/ports/removable_media_locator.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/pulled_task_rerun.hpp"
#include "gui/clone_stick_controller.hpp"
#include "gui/media_controller.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_backup_controller.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/media/drive_looks.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_file.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "pulled_stick.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

using namespace seabass::application;
using seabass::gui::EditSessionRegistry;
using seabass::gui::pathToQString;
using seabass::gui::StickBackupController;
namespace fs = std::filesystem;

namespace
{

// Atomic: a pull is made, and can fail, on a worker thread.
std::atomic<int> failures = 0;

// Every case runs, so a failure says which ones.
void expect(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

// A pull, or a stick put back: said only when it did not happen.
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
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Which stick a folder is: the test's stand-in for a filesystem's UUID.
std::string stickAt(const fs::path &root)
{
    return fs::exists(root / "Contents" / "a.mp3")   ? "uuid-A"
           : fs::exists(root / "Contents" / "b.mp3") ? "uuid-B"
           : fs::exists(root / "arch-R")             ? "uuid-R"
                                                     : "MYSTICK-0";
}

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "stick_backup_swapped_test";
    fs::path mount = root / "MYSTICK";
    fs::path backups = root / "Backups";
    fs::path archive = backups / "MYSTICK.zip";
    // Called after the controller has read which stick is there.
    std::function<void()> afterRead;
    // Whether the system can tell the two sticks apart for certain.
    bool certain = false;
    std::unique_ptr<StickBackupController> page;
    int previews = 0;

    Fixture()
    {
        mustHappen(seabass::testing::removeWithSticks(root));
        mustHappen(seabass::testing::makePullable(mount));
        mustHappen(seabass::testing::makePullable(root / "B"));
        writeFile(mount / "Contents" / "a.mp3", std::string(20'000, 'a'));
        writeFile(mount / "PIONEER" / "rekordbox" / "export.pdb", std::string(4096, 'p'));
        writeFile(root / "B" / "Contents" / "b.mp3", std::string(30'000, 'b'));
        writeFile(root / "B" / "PIONEER" / "rekordbox" / "export.pdb", std::string(4096, 'q'));
        StickBackupController::setStickReaderForTesting([this](const QString &stickRoot) {
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = stickAt(seabass::gui::pathFromQString(stickRoot));
            if (afterRead) {
                afterRead();
            }
            return info;
        });
        EditSessionRegistry::setStickIdentityProbeForTesting([this](const QString &stickRoot) {
            const std::string id = stickAt(seabass::gui::pathFromQString(stickRoot));
            return EditSessionRegistry::ProbedIdentity{QString::fromStdString(id), certain && id.starts_with("uuid-")};
        });
    }
    ~Fixture()
    {
        page.reset();
        StickBackupController::setStickReaderForTesting({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        seabass::testing::removeWithSticks(root);
    }
    void backUpA(const fs::path &to)
    {
        BackupStickOptions options;
        options.stickRoot = mount;
        options.archivePath = to;
        options.stickIdentifier = "uuid-A";
        options.stickLabel = "MYSTICK";
        options.userName = seabass::pathToUtf8(to.stem());
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
    }
    void open(bool wait = true)
    {
        page = std::make_unique<StickBackupController>();
        QObject::connect(page.get(), &StickBackupController::previewChanged, [this] { ++previews; });
        page->configure(QStringLiteral("MYSTICK"), pathToQString(mount / "PIONEER"), QString(), pathToQString(backups));
        if (wait) {
            settle();
        }
    }
    void settle()
    {
        const int before = previews;
        assert(seabass::tests::waitUntil([&] { return previews > before && !page->previewing() && !page->busy(); })
               && "the controller settles");
    }
    void backUp()
    {
        page->backUp();
        settle();
    }
    void pull() { mustHappen(seabass::testing::pullStick(mount, root / "A")); }
    void plugInA() { mustHappen(seabass::testing::putStickBack(root / "A", mount)); }
    void plugInB() { mustHappen(seabass::testing::putStickBack(root / "B", mount)); }
    void pullB() { mustHappen(seabass::testing::pullStick(mount, root / "B")); }
    // The archive is of the stick its identifier names.
    bool honest(const fs::path &path) const
    {
        const auto d = RestoreStickBackup::describe(path);
        if (!d.error.empty()) {
            return false;
        }
        const fs::path target = root / "restored";
        fs::remove_all(target);
        fs::create_directories(target);
        RestoreOptions options;
        options.archivePath = path;
        options.targetRoot = target;
        RestoreStickBackup::execute(options);
        return stickAt(target) == d.stickIdentifier;
    }
};

void exchangedForOneWithTheSameName()
{
    for (const char *name : {"MYSTICK.zip", "GIG.zip"}) {
        const std::string what = std::string("exchanged, A's backup is ") + name + ": ";
        Fixture f;
        const fs::path ofA = f.backups / name;
        f.backUpA(ofA);
        f.open();
        assert(f.page->archivePath().endsWith(QString::fromUtf8(name)));
        const std::string before = readFile(ofA);
        f.pull();
        f.plugInB();
        f.backUp();
        expect(readFile(ofA) == before, what + "not touched");
        expect(!f.page->errorMessage().isEmpty(), what + "said on the page");
        // The page has looked again: B gets a backup of its own.
        f.backUp();
        const fs::path ofB = seabass::gui::pathFromQString(f.page->archivePath());
        expect(readFile(ofA) == before && ofB != ofA && fs::exists(ofB) && f.honest(ofB)
                   && RestoreStickBackup::describe(ofB).stickIdentifier == "uuid-B",
               what + "the next run makes one of B");
    }
    Fixture f;
    f.open();
    f.pull();
    f.plugInB();
    f.backUp();
    f.backUp();
    expect(f.honest(f.archive), "exchanged, no backup yet: the new one is of the stick it names");
}

// With both known for certain, B is not backed up from A's page either,
// until the page has looked at B.
void exchangedForCertain()
{
    for (const bool backedUp : {true, false}) {
        const std::string what = std::string("exchanged for certain, ") + (backedUp ? "A has a backup: " : "no backup yet: ");
        Fixture f;
        f.certain = true;
        if (backedUp) {
            f.backUpA(f.archive);
        }
        f.open();
        const std::string before = readFile(f.archive);
        f.pull();
        f.plugInB();
        f.backUp();
        expect(readFile(f.archive) == before && fs::exists(f.archive) == backedUp, what + "nothing is written");
        expect(f.page->errorMessage().contains(QStringLiteral("another stick is there now. Nothing was written.")),
               what + "said on the page");
        expect(f.page->archivePath().endsWith(backedUp ? QStringLiteral("MYSTICK (2).zip") : QStringLiteral("MYSTICK.zip")),
               what + "the page has looked again");
        f.backUp();
        const fs::path ofB = seabass::gui::pathFromQString(f.page->archivePath());
        expect(f.page->errorMessage().isEmpty() && RestoreStickBackup::describe(ofB).stickIdentifier == "uuid-B" && f.honest(ofB)
                   && (!backedUp || readFile(f.archive) == before),
               what + "the next run makes one of B");
    }
}

void pulledWhileThePageLooks()
{
    Fixture f;
    f.backUpA(f.archive);
    const std::string before = readFile(f.archive);
    std::atomic<bool> done = false;
    f.afterRead = [&f, &done] {
        if (!done.exchange(true)) {
            f.pull();
            f.plugInB();
        }
    };
    f.open();
    f.backUp();
    expect(readFile(f.archive) == before, "exchanged while the page looks: A's backup is not touched");
}

void startedAtOnce()
{
    Fixture f;
    f.backUpA(f.archive);
    const std::string before = readFile(f.archive);
    f.pull();
    f.plugInB();
    f.open(false);
    f.backUp();
    expect(readFile(f.archive) == before, "started before the page has looked: another stick's backup is not touched");
    Fixture g;
    g.open(false);
    g.backUp();
    expect(RestoreStickBackup::describe(g.archive).stickIdentifier == "uuid-A",
           "started before the page has looked: the backup has the stick's identifier");
}

void goneAtThePress()
{
    Fixture f;
    f.backUpA(f.archive);
    f.open();
    const std::string before = readFile(f.archive);
    f.pull();
    f.backUp();
    expect(readFile(f.archive) == before, "gone at the press: the backup is as it was");
    expect(f.page->statusMessage().isEmpty() && f.page->errorMessage() == QStringLiteral("The stick could not be read, so the backup was not changed."),
           "gone at the press: said on the page");
}

// A stick that is gone has no identifier to compare: its own backup is not
// another stick's, and is never offered for deletion as one.
void goneWhileThePageLooksAgain()
{
    Fixture f;
    f.backUpA(f.archive);
    f.open();
    const std::string before = readFile(f.archive);
    f.pull();
    f.page->refresh();
    f.settle();
    expect(f.page->nameCollidedWith().isEmpty() && f.page->archivePath().endsWith(QStringLiteral("MYSTICK.zip")),
           "gone while the page looks again: its backup is not taken for another stick's");
    f.page->replaceCollidingBackup();
    expect(readFile(f.archive) == before, "gone while the page looks again: its backup cannot be replaced");

    assert(f.page->errorMessage() == QStringLiteral("The stick could not be read."));
    f.plugInA();
    seabass::gui::StickEvents::instance().announceStickBack(pathToQString(f.mount), QStringLiteral("filesystem"),
                                                            QStringLiteral("uuid-A"));
    expect(f.page->previewing(), "the stick is back: the page looks at it");
    f.page->refresh();
    f.settle();
    expect(f.page->errorMessage().isEmpty() && f.page->lastBackup().value("exists").toBool()
               && f.page->lastBackup().value("error").toString().isEmpty(),
           "the stick is back: the message is gone");
}

// Another stick's backup has the name, and the stick goes before "Replace
// it" is confirmed. Or it was this stick's all along, seen at a moment when
// the system could not say which stick it was.
void replaceAsksWhichStickIsThere()
{
    Fixture f;
    f.backUpA(f.archive);
    const std::string before = readFile(f.archive);
    f.pull();
    f.plugInB();
    f.open();
    assert(f.page->nameCollidedWith() == QStringLiteral("MYSTICK"));
    f.pullB();
    f.page->replaceCollidingBackup();
    expect(readFile(f.archive) == before
               && f.page->errorMessage() == QStringLiteral("The stick could not be read, so MYSTICK.zip was not replaced."),
           "Replace it, with the stick gone: refused, and said");
    f.plugInA();
    f.page->replaceCollidingBackup();
    expect(readFile(f.archive) == before
               && f.page->errorMessage() == QStringLiteral("MYSTICK.zip is this stick's own backup, so it was not replaced."),
           "Replace it, with the backup's own stick there: refused, and said");
    f.settle();
    expect(f.page->nameCollidedWith().isEmpty() && f.page->archivePath().endsWith(QStringLiteral("MYSTICK.zip")),
           "Replace it, with the backup's own stick there: the page goes back to it");
    f.page.reset();
    f.pull();
    f.plugInB();
    f.open();
    f.pullB();
    f.page->replaceCollidingBackup();
    assert(!f.page->errorMessage().isEmpty() && fs::exists(f.archive));
    f.plugInB();
    f.page->replaceCollidingBackup();
    expect(!fs::exists(f.archive), "Replace it, with the other stick there: done as before");
    expect(f.page->errorMessage().isEmpty(), "Replace it, done after a refusal: the refusal is gone");
}

// The folder is still there, but no longer the stick: the moment between
// pulling it and the system noticing, when FAT lists only what it has in
// memory.
void pulledDuringTheWalk()
{
    Fixture f;
    f.backUpA(f.archive);
    f.open();
    const std::string before = readFile(f.archive);
    std::atomic<bool> done = false;
    f.afterRead = [&f, &done] {
        if (!done.exchange(true)) {
            fs::remove(f.mount / "Contents" / "a.mp3");
        }
    };
    f.backUp();
    expect(readFile(f.archive) == before, "pulled during the walk: the backup is as it was");

    // Pulled after the walk of a first backup: the run reads which stick it
    // is twice before it copies.
    Fixture g;
    g.open();
    std::atomic<int> reads = 0;
    g.afterRead = [&g, &reads] {
        if (++reads == 2) {
            g.pull();
        }
    };
    g.backUp();
    expect(g.page->errorMessage()
               == QStringLiteral("The stick could not be read to the end. What was copied is kept, and the next backup "
                                 "continues from here."),
           "pulled during a first backup: the page goes on saying that what was copied is kept");
}

// A clone asks again as well, after the walk and after the reading.
void pulledDuringAClone()
{
    for (const int lost : {2, 3}) {
        Fixture f;
        f.backUpA(f.archive);
        writeFile(f.mount / "Contents" / "new.mp3", "new");
        const std::string before = readFile(f.archive);
        std::atomic<int> reads = 0;
        seabass::gui::CloneStickController::setStickReaderForTesting([&reads, lost](const QString &) {
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = ++reads < lost ? "uuid-A" : "MYSTICK-0";
            return info;
        });
        const fs::path target = f.root / "TARGET";
        fs::create_directories(target);
        seabass::gui::CloneStickController clone;
        const auto wait = [&clone] {
            assert(seabass::tests::waitUntil([&] { return !clone.busy(); }) && "the page is done");
        };
        clone.configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(target),
                        QStringLiteral("TARGET"), pathToQString(f.backups));
        wait();
        reads = 0;  // the preview's do not count
        clone.start(false);
        wait();
        seabass::gui::CloneStickController::setStickReaderForTesting({});
        expect(readFile(f.archive) == before && fs::is_empty(target)
                   && clone.result().value("message").toString().contains(QStringLiteral("The stick could not be read, so the backup was not changed.")),
               std::string("pulled during a clone, ") + (lost == 2 ? "the walk" : "the reading") + ": nothing is written, and said");
    }
}


// Pulled before it wrote anything, a clone starts again by itself once that
// very stick is back with the same library and nothing wrong on it, and a
// toast says so (#232). Another stick at the place starts nothing; nor does
// a target swapped for another stick meanwhile. A backup step that wrote to
// an archive on the target runs nothing by itself: with the stick back and
// clean it offers "Carry on", which previews again (class B). Back with
// problems, either kind says what the check found and runs nothing.
void pulledCloneRunsAgainWhenTheStickIsBack()
{
    enum class Case {
        OtherStickBack,
        SameStickBack,
        TargetSwapped,
        GoneAgainWhileChecked,
        ArchiveOnTarget,
        BackWithProblems,
        WrittenBackWithProblems
    };
    for (const Case c : {Case::OtherStickBack, Case::SameStickBack, Case::TargetSwapped, Case::GoneAgainWhileChecked,
                         Case::ArchiveOnTarget, Case::BackWithProblems, Case::WrittenBackWithProblems}) {
        const bool written = c == Case::ArchiveOnTarget || c == Case::WrittenBackWithProblems;
        const bool problems = c == Case::BackWithProblems || c == Case::WrittenBackWithProblems;
        const std::string what = c == Case::OtherStickBack          ? "pulled clone, another stick back: "
                                 : c == Case::SameStickBack         ? "pulled clone, the same stick back: "
                                 : c == Case::TargetSwapped         ? "pulled clone, target swapped meanwhile: "
                                 : c == Case::GoneAgainWhileChecked ? "pulled clone, gone again while checked: "
                                 : c == Case::ArchiveOnTarget       ? "pulled clone, archive on the target: "
                                 : c == Case::BackWithProblems      ? "pulled clone, back with problems: "
                                                                    : "pulled clone, written, back with problems: ";
        Fixture f;
        f.certain = true;
        f.backUpA(f.archive);
        writeFile(f.mount / "Contents" / "new.mp3", "new");
        const std::string before = readFile(f.archive);
        const fs::path target = f.root / "TARGET";
        fs::create_directories(target);
        // The target is a stick of its own, told apart for certain.
        std::atomic<bool> swapped = false;
        // The stick back but gone again by the time its check has passed.
        std::atomic<bool> goneAgain = false;
        EditSessionRegistry::setStickIdentityProbeForTesting([&f, &swapped, &goneAgain, target](const QString &stickRoot) {
            const fs::path at = seabass::gui::pathFromQString(stickRoot);
            if (QDir::cleanPath(stickRoot) == QDir::cleanPath(pathToQString(target))) {
                return EditSessionRegistry::ProbedIdentity{swapped ? QStringLiteral("uuid-X") : QStringLiteral("uuid-T"),
                                                           true};
            }
            if (goneAgain && QDir::cleanPath(stickRoot) == QDir::cleanPath(pathToQString(f.mount))) {
                return EditSessionRegistry::ProbedIdentity{QString(), false};
            }
            const std::string id = stickAt(at);
            return EditSessionRegistry::ProbedIdentity{QString::fromStdString(id), f.certain && id.starts_with("uuid-")};
        });
        // Gone from the second read of the first run (the walk) until it is
        // announced back.
        std::atomic<bool> gone = false;
        std::atomic<bool> back = false;
        std::atomic<int> reads = 0;
        const QString mount = pathToQString(f.mount);
        seabass::gui::CloneStickController::setStickReaderForTesting([&reads, &gone, &back, mount](const QString &) {
            seabass::infrastructure::system::StickHardwareInfo info;
            if (++reads == 2 && !gone.exchange(true)) {
                QMetaObject::invokeMethod(
                    qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); },
                    Qt::QueuedConnection);
            }
            info.stickIdentifier = gone && !back ? "MYSTICK-0" : "uuid-A";
            return info;
        });
        seabass::gui::CloneStickController clone;
        clone.rerunForTesting().watchForTesting().setCheck([problems](const std::string &, const std::string &) {
            return problems ? std::vector<std::string>{"export.pdb could not be read"} : std::vector<std::string>{};
        });
        QStringList toasts;
        QObject::connect(EditSessionRegistry::instance(), &EditSessionRegistry::taskRunsAgain, &clone,
                         [&toasts](const QString &message) { toasts << message; });
        // The helper's own ask, apart from whether start() then refuses.
        int asked = 0;
        QObject::connect(&clone.rerunForTesting(), &seabass::gui::PulledTaskRerun::rerunNow, &clone,
                         [&asked] { ++asked; });
        int runs = 0;
        bool wasCloning = false;  // cloning, not the preview that follows a run
        QObject::connect(&clone, &seabass::gui::CloneStickController::busyChanged, &clone, [&clone, &runs, &wasCloning] {
            if (clone.cloning() && !wasCloning) {
                ++runs;
            }
            wasCloning = clone.cloning();
        });
        const auto wait = [&clone] {
            assert(seabass::tests::waitUntil([&] { return !clone.busy(); }) && "the page is done");
        };
        const fs::path backups = written ? target / "Backups" : f.backups;
        clone.configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(target),
                        QStringLiteral("TARGET"), pathToQString(backups));
        wait();
        reads = 0;  // the preview's do not count
        gone = false;
        runs = 0;
        clone.start(false);
        wait();
        if (written) {
            expect(runs == 1 && clone.rerunForTesting().waiting() && !clone.canCarryOn(),
                   what + "the target was written to: it waits for the stick, Carry on not offered yet");
        } else {
            expect(readFile(f.archive) == before && fs::is_empty(target) && runs == 1, what + "the first run wrote nothing");
            expect(clone.rerunForTesting().waiting(), what + "it waits for the stick that went");
        }

        back = c != Case::OtherStickBack;
        swapped = c == Case::TargetSwapped;
        goneAgain = c == Case::GoneAgainWhileChecked;
        seabass::gui::StickEvents::instance().announceStickBack(
            mount, QStringLiteral("hardware"), c == Case::OtherStickBack ? QStringLiteral("uuid-B") : QStringLiteral("uuid-A"));
        // Only the same stick, back clean, has it run again; for the others
        // these three seconds show that nothing does.
        seabass::tests::waitUntil([&] { return runs >= 2; },
                                  c == Case::SameStickBack ? seabass::tests::HangLimitMs : 3000);
        // Then for the answer each of them does get, however slow the check.
        if (c == Case::ArchiveOnTarget) {
            seabass::tests::waitUntil([&] { return clone.canCarryOn(); });
        } else if (problems) {
            seabass::tests::waitUntil(
                [&] { return clone.errorMessage().contains(QStringLiteral("Check and Repair")); });
        } else if (c != Case::OtherStickBack) {
            seabass::tests::waitUntil([&] { return !clone.rerunForTesting().waiting(); });
        }
        wait();
        if (c == Case::ArchiveOnTarget) {
            expect(runs == 1 && asked == 0 && toasts.isEmpty() && clone.canCarryOn()
                       && !clone.rerunForTesting().waiting(),
                   what + "back and clean: nothing runs by itself, Carry on is offered");
            int previews = 0;
            QObject::connect(&clone, &seabass::gui::CloneStickController::busyChanged, &clone,
                             [&clone, &previews] { previews += clone.previewing() ? 1 : 0; });
            clone.carryOn();
            wait();
            expect(previews > 0 && runs == 1 && !clone.canCarryOn(),
                   what + "Carry on previews again and copies nothing until pressed");
        } else if (problems) {
            expect(runs == 1 && asked == 0 && toasts.isEmpty() && !clone.canCarryOn()
                       && !clone.rerunForTesting().waiting(),
                   what + "nothing runs, nothing offered");
            expect(clone.errorMessage().contains(QStringLiteral("export.pdb could not be read"))
                       && clone.errorMessage().contains(QStringLiteral("Check and Repair")),
                   what + "the page says what the check found and offers Check and Repair");
        } else if (c == Case::SameStickBack) {
            // The fixture stick has no library a restore could fill the
            // target with: that the backup step and the restore ran is what
            // shows the second run.
            expect(runs == 2 && readFile(f.archive) != before
                       && clone.result().value("status").toString().startsWith(QStringLiteral("cloned")),
                   what + "it ran again and copied");
            expect(toasts.size() == 1 && toasts.front().contains(QStringLiteral("The copy to USB Stick TARGET"))
                       && toasts.front().contains(QStringLiteral("runs again")),
                   what + "a toast says what runs again and why");
        } else {
            expect(runs == 1 && asked == 0 && toasts.isEmpty() && readFile(f.archive) == before,
                   what + "nothing runs again");
            if (c == Case::OtherStickBack) {
                expect(clone.rerunForTesting().waiting(), what + "it still waits for its own");
            } else {
                expect(!clone.rerunForTesting().waiting(), what + "nothing waits any more");
            }
        }
        seabass::gui::CloneStickController::setStickReaderForTesting({});
    }
}
void pullHeardLateCountsOnlyWhenTheBackupBrokeOff()
{
    using Status = seabass::application::CloneStickOutcome::Status;
    using Backup = seabass::application::BackupOutcomeStatus;
    for (const Status status : {Status::Cloned, Status::ClonedWithProblems, Status::Refused, Status::BackupIncomplete,
                                Status::RestoreFailed, Status::Cancelled}) {
        for (const Backup backup : {Backup::Complete, Backup::NothingToDo, Backup::Cancelled, Backup::KeptPartial,
                                    Backup::Discarded, Backup::ConflictAborted, Backup::DbTooLarge, Backup::DbUnstable,
                                    Backup::Failed}) {
            const bool expected
                = status == Status::BackupIncomplete && (backup == Backup::KeptPartial || backup == Backup::Failed);
            expect(seabass::gui::CloneStickController::pullHeardLateCounts(status, backup) == expected,
                   "clone, a pull heard late counts only when the backup step broke off (status "
                       + std::to_string(static_cast<int>(status)) + ", backup " + std::to_string(static_cast<int>(backup))
                       + ")");
        }
    }
}

// #232 S6: a backup cut off by a pull runs again by itself once the very
// stick is back, while its archive is on this computer; with the archive on
// the stick it offers Carry On instead, after the same check.
void pulledBackupRunsAgainWhenTheStickIsBack()
{
    enum class Case { OtherStickBack, SameStickBack, BackWithProblems, ArchiveOnTheStick, StoppedByTheUser };
    for (const Case c :
         {Case::OtherStickBack, Case::SameStickBack, Case::BackWithProblems, Case::ArchiveOnTheStick, Case::StoppedByTheUser}) {
        const std::string what = c == Case::OtherStickBack      ? "pulled backup, another stick back: "
                                 : c == Case::SameStickBack     ? "pulled backup, the same stick back: "
                                 : c == Case::BackWithProblems  ? "pulled backup, back with problems: "
                                 : c == Case::ArchiveOnTheStick ? "pulled backup, archive on the stick: "
                                                                : "pulled backup, stopped by the user: ";
        Fixture f;
        f.certain = true;
        const bool onStick = c == Case::ArchiveOnTheStick;
        const fs::path backups = onStick ? f.mount / "Backups" : f.backups;
        const fs::path archive = backups / "MYSTICK.zip";
        f.backUpA(archive);
        writeFile(f.mount / "Contents" / "new.mp3", std::string(5'000, 'n'));
        const QString mount = pathToQString(f.mount);
        f.page = std::make_unique<StickBackupController>();
        QObject::connect(f.page.get(), &StickBackupController::previewChanged, [&f] { ++f.previews; });
        f.page->configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(backups));
        f.settle();
        StickBackupController &page = *f.page;
        page.rerunForTesting().watchForTesting().setCheck([c](const std::string &, const std::string &) {
            return c == Case::BackWithProblems ? std::vector<std::string>{"export.pdb could not be read"}
                                               : std::vector<std::string>{};
        });
        QStringList toasts;
        QObject::connect(EditSessionRegistry::instance(), &EditSessionRegistry::taskRunsAgain, &page,
                         [&toasts](const QString &message) { toasts << message; });
        int runs = 0;
        bool wasBackingUp = false;
        QObject::connect(&page, &StickBackupController::busyChanged, &page, [&page, &runs, &wasBackingUp] {
            if (page.backingUp() && !wasBackingUp) {
                ++runs;
            }
            wasBackingUp = page.backingUp();
        });
        // Pulled at the run's second read of the stick (after the walk).
        std::atomic<int> reads = 0;
        std::atomic<bool> pulled = false;
        const auto pullNow = [&f, mount, &pulled] {
            if (!pulled.exchange(true)) {
                f.pull();
                QMetaObject::invokeMethod(
                    qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); },
                    Qt::QueuedConnection);
            }
        };
        if (c == Case::StoppedByTheUser) {
            StickBackupController::setBackupProgressHookForTesting(
                [pullNow](const BackupProgress &, seabass::application::CancellationToken &cancel) {
                    cancel.cancel();
                    pullNow();
                });
        } else {
            f.afterRead = [&reads, pullNow] {
                if (++reads == 2) {
                    pullNow();
                }
            };
        }
        const std::string before = readFile(archive);
        f.backUp();
        StickBackupController::setBackupProgressHookForTesting({});
        f.afterRead = {};
        expect(pulled && runs == 1, what + "the first run ran and its stick went");
        if (c == Case::StoppedByTheUser) {
            expect(!page.rerunForTesting().waiting() && !page.canCarryOn(), what + "nothing waits for the stick");
        } else if (onStick) {
            expect(page.rerunForTesting().waiting() && !page.canCarryOn(),
                   what + "the archive was being written: it waits, Carry On not offered yet");
        } else {
            expect(page.rerunForTesting().waiting(), what + "it waits for the stick that went");
        }

        f.plugInA();
        seabass::gui::StickEvents::instance().announceStickBack(
            mount, QStringLiteral("hardware"), c == Case::OtherStickBack ? QStringLiteral("uuid-B") : QStringLiteral("uuid-A"));
        // Only the same stick, back clean, has it run again; for the others
        // these three seconds show that nothing does.
        seabass::tests::waitUntil([&] { return runs >= 2; },
                                  c == Case::SameStickBack ? seabass::tests::HangLimitMs : 3000);
        // Then for the answer each of them does get, however slow the check.
        if (c == Case::ArchiveOnTheStick) {
            seabass::tests::waitUntil([&] { return page.canCarryOn(); });
        } else if (c == Case::BackWithProblems) {
            seabass::tests::waitUntil(
                [&] { return page.errorMessage().contains(QStringLiteral("Check and Repair")); });
        }
        expect(seabass::tests::waitUntil([&] { return !page.busy(); }), what + "the page is done");
        if (c == Case::SameStickBack) {
            expect(runs == 2 && readFile(archive) != before
                       // The fixture's catalogs are not real, so every run in this file
                       // finishes with the catalog warning; what counts is a finished run.
                       && (page.statusMessage().startsWith(QStringLiteral("Backup complete"))
                           || page.statusMessage().startsWith(QStringLiteral("Backup finished")))
                       && page.errorMessage().isEmpty(),
                   what + "it ran again and backed up (runs " + std::to_string(runs) + ", archive changed "
                       + std::to_string(readFile(archive) != before) + ", status '" + page.statusMessage().toStdString()
                       + "', error '" + page.errorMessage().toStdString() + "')");
            expect(toasts.size() == 1 && toasts.front().contains(QStringLiteral("The backup of USB Stick MYSTICK"))
                       && toasts.front().contains(QStringLiteral("runs again")),
                   what + "a toast says what runs again and why");
        } else if (c == Case::ArchiveOnTheStick) {
            expect(runs == 1 && toasts.isEmpty() && page.canCarryOn() && !page.rerunForTesting().waiting(),
                   what + "back and clean: nothing runs by itself, Carry On is offered");
            const int previews = f.previews;
            page.carryOn();
            seabass::tests::waitUntil([&] { return f.previews > previews && !page.previewing(); });
            expect(f.previews > previews && runs == 1 && !page.canCarryOn(),
                   what + "Carry On reads the stick again and writes nothing until pressed");
        } else if (c == Case::BackWithProblems) {
            expect(runs == 1 && toasts.isEmpty() && !page.canCarryOn() && !page.rerunForTesting().waiting(),
                   what + "nothing runs, nothing offered");
            expect(page.errorMessage().contains(QStringLiteral("export.pdb could not be read"))
                       && page.errorMessage().contains(QStringLiteral("Check and Repair")),
                   what + "the page says what the check found and offers Check and Repair");
        } else {
            expect(runs == 1 && toasts.isEmpty(), what + "nothing runs again");
            if (c == Case::OtherStickBack) {
                expect(page.rerunForTesting().waiting(), what + "it still waits for its own");
            }
        }
    }
}

// Spins the event loop until `done`; what the case expects of it is checked
// after. With a time of its own: a pause, in which nothing should happen.
template<typename F>
void spinUntil(F done, int ms = seabass::tests::HangLimitMs)
{
    seabass::tests::waitUntil(done, ms);
}

// #232 S6 review: what a pulled backup does when the stick comes back to a
// page that runs something else, when a catalog went missing meanwhile,
// when the archive sits on another listed stick, when both sticks went, and
// when the run again is pulled in its turn. ArchiveOnAnotherStick,
// BothPulled and SecondPull pass with or without the archive-write check
// tested in archiveStickPulledDuringTheWrite: they guard what S6 already
// did (the archive's stick counts as written to, two sticks gone wait
// for nothing, a pulled run again does not run a third time) against a
// later change.
void pulledBackupComesBackToABusyPage()
{
    enum class Case {
        VerifyClean,
        VerifyCancelled,
        VerifyDamage,
        DeletedDuringOffer,
        ArchiveChangedDuringOffer,
        CatalogMissing,
        ArchiveOnAnotherStick,
        BothPulled,
        SecondPull
    };
    for (const Case c : {Case::VerifyClean, Case::VerifyCancelled, Case::VerifyDamage, Case::DeletedDuringOffer,
                         Case::ArchiveChangedDuringOffer, Case::CatalogMissing, Case::ArchiveOnAnotherStick,
                         Case::BothPulled, Case::SecondPull}) {
        const std::string what = c == Case::VerifyClean                 ? "pulled backup, back during a clean verify: "
                                 : c == Case::VerifyCancelled           ? "pulled backup, back during a verify the user stops: "
                                 : c == Case::VerifyDamage              ? "pulled backup, back during a verify that finds damage: "
                                 : c == Case::DeletedDuringOffer        ? "pulled backup, backup deleted during the offer: "
                                 : c == Case::ArchiveChangedDuringOffer ? "pulled backup, archive changed during the offer: "
                                 : c == Case::CatalogMissing            ? "pulled backup, back without its export.pdb: "
                                 : c == Case::ArchiveOnAnotherStick     ? "pulled backup, archive on another stick: "
                                 : c == Case::BothPulled                ? "pulled backup, both sticks pulled: "
                                                                        : "pulled backup, the run again pulled too: ";
        const bool verifying = c == Case::VerifyClean || c == Case::VerifyCancelled || c == Case::VerifyDamage
                               || c == Case::DeletedDuringOffer || c == Case::ArchiveChangedDuringOffer;
        const bool otherStick = c == Case::ArchiveOnAnotherStick || c == Case::BothPulled;
        Fixture f;
        f.certain = true;
        const fs::path arch = f.root / "ARCH";
        if (otherStick) {
            mustHappen(seabass::testing::makePullable(arch));
            writeFile(arch / "arch-R", "R");
            const QString mountRoot = pathToQString(f.mount);
            const QString archRoot = pathToQString(arch);
            EditSessionRegistry::setStickRootOfFolderForTesting([mountRoot, archRoot](const QString &folder) {
                for (const QString &root : {mountRoot, archRoot}) {
                    if (folder == root || folder.startsWith(root + QLatin1Char('/'))) {
                        return root;
                    }
                }
                return QString();
            });
        }
        const fs::path backups = otherStick ? arch / "Backups" : f.backups;
        const fs::path archive = backups / "MYSTICK.zip";
        f.backUpA(archive);
        writeFile(f.mount / "Contents" / "new.mp3", std::string(5'000, 'n'));
        const QString mount = pathToQString(f.mount);
        f.page = std::make_unique<StickBackupController>();
        QObject::connect(f.page.get(), &StickBackupController::previewChanged, [&f] { ++f.previews; });
        f.page->configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(backups));
        f.settle();
        StickBackupController &page = *f.page;
        page.rerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        int runs = 0;
        bool wasBackingUp = false;
        QObject::connect(&page, &StickBackupController::busyChanged, &page, [&page, &runs, &wasBackingUp] {
            if (page.backingUp() && !wasBackingUp) {
                ++runs;
            }
            wasBackingUp = page.backingUp();
        });
        std::atomic<int> reads = 0;
        std::atomic<bool> pulled = false;
        f.afterRead = [&] {
            if (++reads == 2 && !pulled.exchange(true)) {
                f.pull();
                QStringList gone{mount};
                if (c == Case::BothPulled) {
                    mustHappen(seabass::testing::pullStick(arch, f.root / "ARCH-away"));
                    gone << pathToQString(arch);
                }
                QMetaObject::invokeMethod(
                    qApp,
                    [gone] {
                        for (const QString &root : gone) {
                            seabass::gui::StickEvents::instance().announceStickGone(root);
                        }
                    },
                    Qt::QueuedConnection);
            }
        };
        f.backUp();
        f.afterRead = {};
        spinUntil([] { return false; }, 300);  // the late pull is heard
        expect(pulled && runs == 1, what + "the first run ran and its stick went");
        if (c == Case::BothPulled) {
            expect(!page.rerunForTesting().waiting() && !page.canCarryOn(), what + "two sticks went: nothing waits");
            mustHappen(seabass::testing::putStickBack(f.root / "ARCH-away", arch));
            f.plugInA();
            seabass::gui::StickEvents::instance().announceStickBack(pathToQString(arch), QStringLiteral("hardware"),
                                                                    QStringLiteral("uuid-R"));
            seabass::gui::StickEvents::instance().announceStickBack(mount, QStringLiteral("hardware"),
                                                                    QStringLiteral("uuid-A"));
            spinUntil([] { return false; }, 1000);
            expect(runs == 1 && !page.canCarryOn() && !page.rerunForTesting().carryOnOffered(),
                   what + "both back: nothing runs, nothing offered");
            EditSessionRegistry::setStickRootOfFolderForTesting({});
            continue;
        }
        expect(page.rerunForTesting().waiting(), what + "it waits for the stick that went");
        expect(!page.canCarryOn(), what + "no Carry On while the stick is away");

        // A verify the test holds open until it lets go.
        std::atomic<bool> letGo = false;
        std::atomic<bool> inVerify = false;
        if (verifying) {
            StickBackupController::setVerifyHookForTesting(
                [&letGo, &inVerify, c](const fs::path &path, seabass::application::CancellationToken &cancel) {
                    if (c == Case::VerifyDamage) {
                        std::ofstream(path, std::ios::binary | std::ios::trunc) << "this is no backup any more";
                    }
                    inVerify = true;
                    while (!letGo && !cancel.cancelled()) {
                        QThread::msleep(5);
                    }
                });
            page.verify();
            spinUntil([&] { return inVerify.load(); });
            expect(inVerify && page.busy(), what + "the page verifies");
        }
        if (c == Case::SecondPull) {
            // The run again is pulled at its first step.
            StickBackupController::setBackupProgressHookForTesting(
                [&f, mount, &pulled](const BackupProgress &, seabass::application::CancellationToken &) {
                    if (pulled.exchange(false)) {
                        f.pull();
                        QMetaObject::invokeMethod(
                            qApp, [mount] { seabass::gui::StickEvents::instance().announceStickGone(mount); },
                            Qt::QueuedConnection);
                    }
                });
        }
        if (c == Case::CatalogMissing) {
            fs::remove(f.root / "A" / "PIONEER" / "rekordbox" / "export.pdb");
        }
        f.plugInA();
        seabass::gui::StickEvents::instance().announceStickBack(mount, QStringLiteral("hardware"), QStringLiteral("uuid-A"));

        if (c == Case::CatalogMissing) {
            spinUntil([&] { return !page.rerunForTesting().waiting(); });
            spinUntil([] { return false; }, 300);
            expect(runs == 1 && !page.canCarryOn() && !page.rerunForTesting().waiting(),
                   what + "nothing runs, nothing offered");
            expect(page.errorMessage().contains(QStringLiteral("export.pdb is no longer on the USB Stick")),
                   what + "the page says the catalog went (error '" + page.errorMessage().toStdString() + "')");
            continue;
        }
        if (c == Case::ArchiveOnAnotherStick) {
            spinUntil([&] { return page.canCarryOn(); });
            expect(runs == 1 && page.canCarryOn(),
                   what + "the archive's stick counts as written to: Carry On, nothing runs by itself");
            EditSessionRegistry::setStickRootOfFolderForTesting({});
            continue;
        }
        if (c == Case::SecondPull) {
            spinUntil([&] { return runs >= 2 && !page.busy(); });
            spinUntil([] { return false; }, 300);
            StickBackupController::setBackupProgressHookForTesting({});
            expect(runs == 2 && !page.rerunForTesting().waiting() && !page.canCarryOn(),
                   what + "the run again was pulled too: nothing waits any more");
            f.plugInA();
            seabass::gui::StickEvents::instance().announceStickBack(mount, QStringLiteral("hardware"),
                                                                    QStringLiteral("uuid-A"));
            spinUntil([] { return false; }, 1000);
            expect(runs == 2 && !page.canCarryOn(), what + "back once more: no third run, nothing offered");
            continue;
        }

        // Verifying: the stick back finds the page busy.
        spinUntil([&] { return page.rerunForTesting().carryOnOffered(); });
        expect(runs == 1 && page.rerunForTesting().carryOnOffered() && !page.canCarryOn(),
               what + "nothing runs on a busy page; Carry On waits for it to be done");
        if (c == Case::VerifyClean) {
            page.carryOn();
            expect(page.rerunForTesting().carryOnOffered() && runs == 1, what + "Carry On while busy does nothing, keeps the offer");
        }
        if (c == Case::VerifyCancelled) {
            page.cancel();
        } else {
            letGo = true;
        }
        spinUntil([&] { return !page.busy(); });
        StickBackupController::setVerifyHookForTesting({});
        if (c == Case::VerifyCancelled || c == Case::VerifyDamage) {
            expect(!page.canCarryOn() && !page.rerunForTesting().carryOnOffered() && runs == 1,
                   what + "the offer is gone");
            continue;
        }
        expect(page.canCarryOn(), what + "done: Carry On is offered");
        if (c == Case::DeletedDuringOffer) {
            page.deleteBackup(page.archivePath(), StickBackupController::stampOf(page.archivePath()));
            spinUntil([&] { return !page.busy(); });
            expect(!page.canCarryOn() && runs == 1, what + "deleting the backup drops the offer");
            continue;
        }
        if (c == Case::ArchiveChangedDuringOffer) {
            std::ofstream(archive, std::ios::binary | std::ios::app) << "changed";
            page.carryOn();
            expect(!page.canCarryOn() && runs == 1
                       && page.errorMessage().contains(QStringLiteral("The backup changed since Carry On was offered")),
                   what + "Carry On refuses and says why (error '" + page.errorMessage().toStdString() + "')");
            continue;
        }
        const int previews = f.previews;
        page.carryOn();
        spinUntil([&] { return f.previews > previews && !page.previewing(); });
        expect(f.previews > previews && runs == 1 && !page.canCarryOn(),
               what + "Carry On reads the stick again and writes nothing until pressed");
    }
}

// #232 S6 delta review: the archive is on another stick, and writing it
// fails (a read or write error, as when that stick is pulled mid-write);
// the pull is heard only after the run ended, as it usually is. Carry On
// once that very stick is back. A full disk, a cancel, or a drive that
// cannot be told apart from another waits for nothing. The same when the
// pull fails the index being written (commit) or the journal as the update
// starts (begin).
void archiveStickPulledDuringTheWrite()
{
    enum class Case { PulledLate, PulledDuringCommit, PulledDuringBegin, DiskFullThenPull, UserStopped, DriveWithoutId };
    for (const Case c : {Case::PulledLate, Case::PulledDuringCommit, Case::PulledDuringBegin, Case::DiskFullThenPull,
                         Case::UserStopped, Case::DriveWithoutId}) {
        const bool waits = c == Case::PulledLate || c == Case::PulledDuringCommit || c == Case::PulledDuringBegin;
        const std::string what = c == Case::PulledLate         ? "archive stick pulled mid-write, heard late: "
                                 : c == Case::PulledDuringCommit ? "archive stick pulled while the index is written, heard late: "
                                 : c == Case::PulledDuringBegin  ? "archive stick pulled as the update starts, heard late: "
                                 : c == Case::DiskFullThenPull ? "archive disk full, then its stick pulled: "
                                 : c == Case::UserStopped      ? "backup stopped by the user, ends failed, then pulled: "
                                                               : "archive on a drive without an id, pulled mid-write: ";
        Fixture f;
        f.certain = true;
        const fs::path arch = f.root / "ARCH";
        mustHappen(seabass::testing::makePullable(arch));
        if (c != Case::DriveWithoutId) {
            writeFile(arch / "arch-R", "R");
        }
        const QString mountRoot = pathToQString(f.mount);
        const QString archRoot = pathToQString(arch);
        EditSessionRegistry::setStickRootOfFolderForTesting([mountRoot, archRoot](const QString &folder) {
            for (const QString &root : {mountRoot, archRoot}) {
                if (folder == root || folder.startsWith(root + QLatin1Char('/'))) {
                    return root;
                }
            }
            return QString();
        });
        const fs::path backups = arch / "Backups";
        f.backUpA(backups / "MYSTICK.zip");
        writeFile(f.mount / "Contents" / "new.mp3", std::string(5'000, 'n'));
        f.page = std::make_unique<StickBackupController>();
        QObject::connect(f.page.get(), &StickBackupController::previewChanged, [&f] { ++f.previews; });
        f.page->configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(backups));
        f.settle();
        StickBackupController &page = *f.page;
        page.rerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        int runs = 0;
        bool wasBackingUp = false;
        QObject::connect(&page, &StickBackupController::busyChanged, &page, [&page, &runs, &wasBackingUp] {
            if (page.backingUp() && !wasBackingUp) {
                ++runs;
            }
            wasBackingUp = page.backingUp();
        });
        StickBackupController *pagePtr = &page;
        bool failedOnce = false;
        archiveFileOpForTesting = [c, &failedOnce](std::string_view file, std::string_view op) {
            const bool hit = (c == Case::PulledDuringCommit && file == "archive" && op == "barrier")
                             || (c == Case::PulledDuringBegin && file == "journal" && op == "append");
            if (hit && !failedOnce) {
                failedOnce = true;
                throw seabass::infrastructure::stick_backup::ArchiveIoError("Input/output error");
            }
        };
        archiveWriteForTesting = [c, pagePtr] {
            if (c == Case::PulledDuringCommit || c == Case::PulledDuringBegin) {
                return;
            }
            if (c == Case::DiskFullThenPull) {
                throw seabass::infrastructure::stick_backup::ArchiveDiskFullError("No space left on device");
            }
            if (c == Case::UserStopped) {
                QMetaObject::invokeMethod(pagePtr, [pagePtr] { pagePtr->cancel(); }, Qt::BlockingQueuedConnection);
            }
            throw seabass::infrastructure::stick_backup::ArchiveIoError("Input/output error");
        };
        f.backUp();
        archiveWriteForTesting = {};
        archiveFileOpForTesting = {};
        expect(runs == 1 && !page.busy(), what + "the run ran and failed");
        if (c == Case::PulledDuringCommit || c == Case::PulledDuringBegin) {
            expect(failedOnce, what + "the run reached the operation that fails");
        }
        // Only now, with the run over, is the pull heard.
        mustHappen(seabass::testing::pullStick(arch, f.root / "ARCH-away"));
        seabass::gui::StickEvents::instance().announceStickGone(archRoot);
        spinUntil([] { return false; }, 300);
        if (!waits) {
            expect(!page.rerunForTesting().waiting() && !page.canCarryOn(), what + "nothing waits for the stick");
        } else {
            expect(page.rerunForTesting().waiting() && !page.canCarryOn(),
                   what + "it waits for the archive's stick, no Carry On while it is away");
        }
        mustHappen(seabass::testing::putStickBack(f.root / "ARCH-away", arch));
        seabass::gui::StickEvents::instance().announceStickBack(archRoot, QStringLiteral("hardware"),
                                                                c == Case::DriveWithoutId ? QString()
                                                                                          : QStringLiteral("uuid-R"));
        if (waits) {
            spinUntil([&] { return page.canCarryOn(); });
            expect(runs == 1 && page.canCarryOn(), what + "back: Carry On, nothing runs by itself");
        } else {
            spinUntil([] { return false; }, 1000);
            expect(runs == 1 && !page.canCarryOn() && !page.rerunForTesting().carryOnOffered(),
                   what + "back: nothing runs, nothing offered");
        }
        EditSessionRegistry::setStickRootOfFolderForTesting({});
    }
}

// #232 S7c: Compact that failed with the backup's drive gone says the
// pull and that the backup is whole; with the folder there, the
// compactor's own words stay.
void compactWithTheDrivePulledSaysSo()
{
    const fs::path folder = seabass::testing::scratchRoot() / "stick_backup_swapped_test_compact";
    fs::create_directories(folder);
    const QString archive = QString::fromStdString(seabass::pathToUtf8(folder / "STICK.zip"));
    expect(!StickBackupController::compactionPulled(archive), "compact, the backup's folder there: no pull");
    fs::remove_all(folder);
    expect(StickBackupController::compactionPulled(archive), "compact, the backup's folder gone: pulled");
    expect(!StickBackupController::compactionPulled(QString()), "compact, no backup named: no pull");
    const QString said = StickBackupController::compactionPulledMessage();
    expect(said.contains(QStringLiteral("pulled out")) && said.contains(QStringLiteral("still whole"))
               && !said.contains(QStringLiteral("--")) && !said.contains(QChar(0x2014)),
           "compact, the pull and the whole backup are said plainly");
}

void backupPullHeardLateCountsOnlyWhenItBrokeOff()
{
    using Backup = seabass::application::BackupOutcomeStatus;
    for (const Backup backup : {Backup::Complete, Backup::NothingToDo, Backup::Cancelled, Backup::KeptPartial,
                                Backup::Discarded, Backup::ConflictAborted, Backup::DbTooLarge, Backup::DbUnstable,
                                Backup::Failed}) {
        const bool expected = backup == Backup::KeptPartial || backup == Backup::Failed;
        expect(StickBackupController::endedByAPull(backup) == expected,
               "backup, a pull heard late counts only when the run broke off (status "
                   + std::to_string(static_cast<int>(backup)) + ")");
    }
}
// Clone onto a stick that was exchanged after it was picked (#626): an exact
// copy would delete what is on the one that is there now.
void anotherTargetThanTheOnePicked()
{
    enum class When { BeforeStart, BetweenTheHalves, SameOneBack, NotKnownNow, CopyWithAnotherSerial, NoNumber, KnownLater };
    for (const When when : {When::BeforeStart, When::BetweenTheHalves, When::SameOneBack, When::NotKnownNow,
                            When::CopyWithAnotherSerial, When::NoNumber, When::KnownLater}) {
        const std::string what = "the target, "
            + std::string(when == When::BeforeStart          ? "exchanged before the start"
                          : when == When::BetweenTheHalves   ? "exchanged while the backup runs"
                          : when == When::SameOneBack        ? "unplugged and back"
                          : when == When::NotKnownNow        ? "with a number that can't be read any more"
                          : when == When::NoNumber           ? "without any number"
                          : when == When::KnownLater         ? "with a number that can only be read later"
                                                             : "exchanged for an exact copy of it");
        Fixture f;
        const fs::path target = f.root / "TARGET";
        writeFile(target / "of-this-stick.txt", "keep me");
        // A plain folder, taken for a stick with no library on it: a restore
        // makes no folder at a place that is no stick's (#308).
        const fs::path control = f.root / "CONTROL";
        seabass::infrastructure::paths::setStickRootRuleForTesting(
            [target, control](const fs::path &root) { return root == target || root == control; });
        writeFile(control / "of-this-stick.txt", "keep me");
        std::atomic<char> there = when == When::NoNumber || when == When::KnownLater ? '-' : 'T';
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([&there, target, control](const QString &root) {
            seabass::gui::EditSessionRegistry::ProbedIdentity stick;
            if (seabass::gui::pathFromQString(root) == control) {
                stick.id = QStringLiteral("uuid-control");
                stick.strong = true;
            } else if (seabass::gui::pathFromQString(root) == target && there != '-') {
                stick.id = there == 'O' ? QStringLiteral("uuid-O") : QStringLiteral("uuid-T");
                stick.serial = there == 'T' ? QStringLiteral("serial-T") : QStringLiteral("serial-O");
                stick.strong = true;
            }
            return stick;
        });
        const auto sourceRead = [](const QString &) {
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = "uuid-A";
            return info;
        };
        const auto waitFor = [](const seabass::gui::CloneStickController &clone) {
            for (int i = 0; i < 3000 && clone.busy(); ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents);
                QThread::msleep(10);
            }
            assert(!clone.busy());
        };
        const auto said = [](const seabass::gui::CloneStickController &clone) {
            const QVariantMap result = clone.result();
            return " (" + clone.errorMessage().toStdString() + " | " + result.value(QStringLiteral("status")).toString().toStdString()
                   + " | " + result.value(QStringLiteral("message")).toString().toStdString() + " | "
                   + result.value(QStringLiteral("writeErrors")).toStringList().join(QStringLiteral(", ")).toStdString() + ")";
        };
        // An exact copy: the source's library is there, and what was there is not.
        const auto copiedTo = [](const seabass::gui::CloneStickController &clone, const fs::path &root) {
            return clone.errorMessage().isEmpty()
                   && clone.result().value(QStringLiteral("status")).toString().startsWith(QStringLiteral("cloned"))
                   && fs::exists(root / "PIONEER" / "rekordbox" / "export.pdb") && fs::exists(root / "Contents" / "a.mp3")
                   && !fs::exists(root / "of-this-stick.txt");
        };
        // First a stick nobody exchanges, beside it: only where that one is
        // copied to does "not touched" say anything.
        {
            seabass::gui::CloneStickController::setStickReaderForTesting(sourceRead);
            seabass::gui::CloneStickController clone;
            clone.configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(control),
                            QStringLiteral("CONTROL"), pathToQString(f.root / "ControlBackups"));
            waitFor(clone);
            clone.start(true);
            waitFor(clone);
            const bool copied = copiedTo(clone, control);
            expect(copied, what + ": a stick beside it is copied to" + said(clone));
            if (!copied) {
                seabass::infrastructure::paths::setStickRootRuleForTesting({});
                seabass::gui::CloneStickController::setStickReaderForTesting({});
                seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
                continue;
            }
        }
        seabass::gui::CloneStickController::setStickReaderForTesting([&there, when](const QString &) {
            // Asked for the source once the run is under way.
            if (when == When::BetweenTheHalves) {
                there = 'O';
            }
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = "uuid-A";
            return info;
        });
        seabass::gui::CloneStickController clone;
        const auto wait = [&clone, &waitFor] { waitFor(clone); };
        clone.configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(target),
                        QStringLiteral("TARGET"), pathToQString(f.backups));
        wait();
        there = when == When::BeforeStart ? 'O' : when == When::NotKnownNow || when == When::NoNumber ? '-' : when == When::CopyWithAnotherSerial ? 'C' : 'T';
        clone.start(true);
        wait();
        const QString why = clone.errorMessage();
        const bool untouched = fs::exists(target / "of-this-stick.txt") && !fs::exists(target / "PIONEER");
        if (when == When::SameOneBack || when == When::NoNumber) {
            expect(copiedTo(clone, target), what + ": copied to" + said(clone));
        } else {
            expect(untouched, what + ": not touched");
            expect(why.contains(QStringLiteral("The target was not touched."))
                       && why.contains(when == When::NotKnownNow || when == When::KnownLater ? QStringLiteral("could not make sure")
                                                                  : QStringLiteral("Another stick is where USB stick TARGET was")),
                   what + ": said, with a way on" + said(clone));
            expect(fs::exists(f.archive) == (when == When::BetweenTheHalves), what + ": refused as early as it can be");
        }
        // The stick that was picked is back: the same page can go on.
        if (when == When::BeforeStart || when == When::BetweenTheHalves) {
            seabass::gui::CloneStickController::setStickReaderForTesting(sourceRead);
            there = 'T';
            clone.start(true);
            wait();
            expect(copiedTo(clone, target), what + ", then the picked one back: copied to" + said(clone));
        }
        seabass::infrastructure::paths::setStickRootRuleForTesting({});
        seabass::gui::CloneStickController::setStickReaderForTesting({});
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
}

// The same for an exact copy: a stick exchanged under the open dialog is
// refused, and a file counted since it opened stays (#631, #626).
void aCopyGoesByWhatItsDialogOpenedWith()
{
    for (const bool anotherStick : {true, false}) {
        const std::string what = std::string("copy, while the dialog is open ") + (anotherStick ? "another stick" : "one file more");
        Fixture f;
        const fs::path target = f.root / "TARGET";
        writeFile(target / "of-this-stick.txt", "remove me");
        seabass::infrastructure::paths::setStickRootRuleForTesting([target](const fs::path &root) { return root == target; });
        std::atomic<bool> exchanged = false;
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([&exchanged, target](const QString &root) {
            seabass::gui::EditSessionRegistry::ProbedIdentity stick;
            stick.strong = seabass::gui::pathFromQString(root) == target;
            stick.id = !stick.strong ? QString() : exchanged ? QStringLiteral("uuid-O") : QStringLiteral("uuid-T");
            return stick;
        });
        seabass::gui::CloneStickController::setStickReaderForTesting([](const QString &) {
            seabass::infrastructure::system::StickHardwareInfo info;
            info.stickIdentifier = "uuid-A";
            return info;
        });
        seabass::gui::CloneStickController clone;
        const auto wait = [&clone] {
            for (int i = 0; i < 3000 && (clone.busy() || clone.previewing()); ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents);
                QThread::msleep(10);
            }
            assert(!clone.busy() && !clone.previewing());
        };
        clone.configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(target),
                        QStringLiteral("TARGET"), pathToQString(f.backups));
        wait();
        const int before = clone.preview().value(QStringLiteral("restoreExtras")).toInt();
        clone.confirming();
        writeFile(target / "came-since.txt", "keep me");
        exchanged = anotherStick;
        clone.refresh();
        wait();
        expect(clone.preview().value(QStringLiteral("restoreExtras")).toInt() == before + 1, what + ": the page counted again");
        clone.start(true);
        wait();
        const std::string said = " (" + clone.errorMessage().toStdString() + " | "
            + clone.result().value(QStringLiteral("status")).toString().toStdString() + " | "
            + clone.result().value(QStringLiteral("message")).toString().toStdString() + ")";
        expect(fs::exists(target / "came-since.txt"), what + ": what nobody confirmed is still there" + said);
        if (anotherStick) {
            expect(fs::exists(target / "of-this-stick.txt") && !fs::exists(target / "PIONEER"), what + ": not touched" + said);
            expect(clone.errorMessage().contains(QStringLiteral("Another stick is where USB stick TARGET was"))
                       && clone.errorMessage().contains(QStringLiteral("The target was not touched.")),
                   what + ": said, with a way on" + said);
        }
        seabass::gui::CloneStickController::setStickReaderForTesting({});
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
        seabass::infrastructure::paths::setStickRootRuleForTesting({});
    }
}

// The drive is looked at again while the confirmation is open, as the drive
// list does when it hears of a stick: the dialog was opened for what was there
// before (#631, #626).
void aRestoreGoesByWhatItsDialogOpenedWith()
{
    for (const bool anotherStick : {true, false}) {
        const std::string what = std::string("restore, while the dialog is open ") + (anotherStick ? "another stick" : "one file more");
        Fixture f;
        f.backUpA(f.archive);
        const fs::path target = f.root / "TARGET";
        writeFile(target / "of-this-stick.txt", "keep me");
        std::atomic<bool> exchanged = false;
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([&exchanged, target](const QString &root) {
            seabass::gui::EditSessionRegistry::ProbedIdentity stick;
            stick.strong = seabass::gui::pathFromQString(root) == target;
            stick.id = !stick.strong ? QString() : exchanged ? QStringLiteral("uuid-O") : QStringLiteral("uuid-T");
            return stick;
        });
        seabass::gui::RestoreStickBackupController page;
        bool askedAgain = false;
        bool notTheDrive = false;
        QObject::connect(&page, &seabass::gui::RestoreStickBackupController::confirmAgain, &page, [&] { askedAgain = true; });
        QObject::connect(&page, &seabass::gui::RestoreStickBackupController::targetChangedSinceAnalysis, &page,
                         [&] { notTheDrive = true; });
        const auto wait = [&page](const std::function<bool()> &done) {
            for (int i = 0; i < 3000 && (page.busy() || !done()); ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents);
                QThread::msleep(10);
            }
            assert(!page.busy() && done());
        };
        page.setArchivePath(pathToQString(f.archive));
        page.analyze(pathToQString(target));
        wait([&page] { return !page.preview().isEmpty(); });
        page.confirming();
        writeFile(target / "came-since.txt", "keep me too");
        exchanged = anotherStick;
        page.analyze(pathToQString(target));
        wait([&page] { return page.preview().value(QStringLiteral("extras")).toInt() == 2; });
        page.restore(pathToQString(target), true);
        wait([&] { return askedAgain || notTheDrive || !page.errorMessage().isEmpty() || !page.statusMessage().isEmpty(); });
        const std::string said = " (" + page.errorMessage().toStdString() + " | " + page.statusMessage().toStdString() + ")";
        expect(fs::exists(target / "of-this-stick.txt") && fs::exists(target / "came-since.txt") && !fs::exists(target / "PIONEER"),
               what + ": not touched" + said);
        if (anotherStick) {
            expect(!askedAgain && notTheDrive, what + ": asked to look again" + said);
            // The way on: the stick that is there, once it was looked at.
            page.analyze(pathToQString(target));
            wait([&page] { return !page.preview().isEmpty(); });
            page.confirming();
            page.restore(pathToQString(target), true);
            wait([&page] { return !page.errorMessage().isEmpty() || !page.statusMessage().isEmpty(); });
            expect(page.errorMessage().isEmpty() && !fs::exists(target / "came-since.txt") && fs::exists(target / "PIONEER"),
                   what + ": looked at again and confirmed, restored");
        } else {
            expect(askedAgain && !notTheDrive, what + ": asked again" + said);
            page.confirming();
            page.restore(pathToQString(target), true);
            wait([&page] { return !page.errorMessage().isEmpty() || !page.statusMessage().isEmpty(); });
            expect(page.errorMessage().isEmpty() && !fs::exists(target / "came-since.txt") && fs::exists(target / "PIONEER"),
                   what + ": confirmed with the new number, restored");
        }
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
}

// A change of a real save that lasts until the test lets it end.
class HeldChange : public seabass::gui::PendingChange
{
public:
    explicit HeldChange(std::shared_ptr<std::atomic<bool>> mayEnd) : m_mayEnd(std::move(mayEnd)) {}
    QString id() const override { return QStringLiteral("test:held"); }
    QString description() const override { return QStringLiteral("held"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        seabass::tests::holdUntil("the save", [this] { return m_mayEnd->load(); });
        return seabass::gui::ChangeOutcome::success();
    }

private:
    std::shared_ptr<std::atomic<bool>> m_mayEnd;
};

// The target does not answer while Seabass may be writing to it (#637): then
// it is not to be unplugged, which would cut that write off.
void aSilentTargetThatIsWritten()
{
    enum class Written { Nowhere, ThatStick, ASave, AnotherStick };
    auto *registry = EditSessionRegistry::instance();
    for (const bool named : {true, false}) {
        for (const Written written : {Written::Nowhere, Written::ThatStick, Written::ASave, Written::AnotherStick}) {
            const std::string what = std::string("the target does not answer, ")
                + (written == Written::Nowhere     ? "nothing is written"
                   : written == Written::ThatStick ? "it is written"
                   : written == Written::ASave     ? "a save goes to it"
                                                   : "another stick is written")
                + (named ? "" : ", without a label");
            Fixture f;
            f.backUpA(f.archive);
            const fs::path target = f.root / "TARGET";
            writeFile(target / "of-this-stick.txt", "keep me");
            using namespace seabass::infrastructure::media;
            setStandInSticksForTesting([target, named] {
                DetectedStick stick;
                stick.mounted = true;
                stick.mountPoint = seabass::pathToUtf8(target);
                stick.label = named ? "TARGET" : "";
                return std::vector<DetectedStick>{stick};
            });
            EditSessionRegistry::setStickIdentityProbeForTesting([](const QString &) { return EditSessionRegistry::ProbedIdentity{}; });
            const auto letGo = std::make_shared<std::atomic<bool>>(false);
            const auto hanging = std::make_shared<std::atomic<int>>(0);
            seabass::gui::RestoreStickBackupController::setTargetAskedHookForTesting([letGo, hanging] {
                ++*hanging;
                seabass::tests::holdUntil("the target that does not answer", [&] { return letGo->load(); });
                --*hanging;
            });
            const QString id = QStringLiteral("written-meanwhile");
            const auto holdWrite = [&](const fs::path &where) {
                expect(!registry
                            ->enterDirectWrite(id, QStringLiteral("STICK"), EditSessionRegistry::HoldKind::Plain, true,
                                               QStringLiteral("restore"), pathToQString(where))
                            .has_value(),
                       what + ": the write is held");
            };
            const auto saveMayEnd = std::make_shared<std::atomic<bool>>(false);
            seabass::gui::LibraryEditSession *session = nullptr;
            if (written == Written::ASave) {
                session = registry->openSession(id, QStringLiteral("TARGET"), pathToQString(target / "PIONEER"));
                expect(session->stage(std::make_unique<HeldChange>(saveMayEnd)), what + ": staged");
                session->saveInBackground();
                expect(session->writing(), what + ": the save runs");
            } else if (written != Written::Nowhere) {
                holdWrite(written == Written::ThatStick ? target : f.root / "ANOTHER");
            }
            const bool saving = written == Written::ThatStick || written == Written::ASave;
            driveAnswersWithinMs = 500;
            {
                seabass::gui::RestoreStickBackupController page;
                const auto says = [&](const std::string &when) {
                    const QString said = page.errorMessage();
                    const QString name = named ? QStringLiteral("USB stick TARGET ") : QStringLiteral("The USB stick you picked ");
                    const QString rest = saving
                        ? QStringLiteral("doesn't answer. Seabass is still saving. Leave the stick plugged in and try again when that is done.")
                        : QStringLiteral("doesn't answer. Nothing was written to it. Try again in a moment. If it still doesn't answer "
                                         "and nothing is being copied to it, unplug it, plug it back in and start again.");
                    expect(said == name + rest, what + ", " + when + " (" + said.toStdString() + ")");
                };
                expect(seabass::tests::waitUntil([&] { return !page.disks().isEmpty(); }), what + ": listed");
                page.setArchivePath(pathToQString(f.archive));
                page.analyze(pathToQString(target));
                expect(seabass::tests::waitUntil([&] { return !page.errorMessage().isEmpty(); }), what + ": the preview ends");
                says("preview");
                page.clearResult();
                expect(page.errorMessage().isEmpty(), what + ": the page is clear again");
                page.restore(pathToQString(target), false);
                expect(!page.busy(), what + ": nothing begun");
                says("Restore");
                expect(!fs::exists(target / "PIONEER"), what + ": not touched");
                expect(hanging->load() == 2, what + ": both looks still hang");
                expect(page.canTryAgain() && page.preview().isEmpty(), what + ": it can be tried again");
                // It answers again.
                driveAnswersWithinMs = seabass::tests::HangLimitMs;
                *letGo = true;
                expect(seabass::tests::waitUntil([&] { return hanging->load() == 0; }), what + ": the looks end");
                if (written == Written::Nowhere) {
                    // A write that begins now changes the words: not to be unplugged.
                    holdWrite(target);
                    expect(seabass::tests::waitUntil([&] {
                               return page.errorMessage().contains(QStringLiteral("Seabass is still saving."));
                           }),
                           what + ": the words follow a write that begins");
                    expect(page.canTryAgain() && page.preview().isEmpty(), what + ": nothing is compared while it is written");
                }
                if (written == Written::AnotherStick) {
                    page.tryAgain();
                } else if (written == Written::ASave) {
                    *saveMayEnd = true;
                } else {
                    registry->leaveDirectWrite(id);
                }
                // By itself once the write is over.
                expect(seabass::tests::waitUntil([&] { return !page.preview().isEmpty(); }), what + ": compared again");
                expect(page.errorMessage().isEmpty() && !page.canTryAgain(), what + ": and the message is gone");
                expect(!page.restoring() && !fs::exists(target / "PIONEER"), what + ": nothing is restored by itself");
            }
            driveAnswersWithinMs = 30000;
            if (session) {
                expect(seabass::tests::waitUntil([&] { return !session->writing(); }), what + ": the save ends");
                registry->closeSession(id);
            } else if (written == Written::AnotherStick) {
                registry->leaveDirectWrite(id);
            }
            seabass::gui::RestoreStickBackupController::setTargetAskedHookForTesting({});
            EditSessionRegistry::setStickIdentityProbeForTesting({});
            setStandInSticksForTesting({});
        }
    }
}

// A restore page with a target whose stick a test can exchange, or let hang,
// at the moment it needs.
struct RestoreThatAsks
{
    // Outlives the looks that are left behind.
    struct Stick
    {
        std::atomic<bool> exchanged{false};
        std::atomic<bool> silent{false};
        std::atomic<int> hanging{0};
    };
    enum class ToldApartBy { Number, VolumeOnly };
    std::string what;
    Fixture f;
    fs::path target = f.root / "TARGET";
    std::shared_ptr<Stick> stick = std::make_shared<Stick>();
    std::unique_ptr<seabass::gui::RestoreStickBackupController> page;
    int asked = 0;
    int notTheDrive = 0;
    // Once, when the restore has ended and the new count has not begun.
    std::function<void()> beforeTheNewCount;

    RestoreThatAsks(const std::string &name, ToldApartBy by) : what("restore, " + name)
    {
        using Page = seabass::gui::RestoreStickBackupController;
        f.backUpA(f.archive);
        writeFile(target / "of-this-stick.txt", "keep me");
        EditSessionRegistry::setStickIdentityProbeForTesting([by, stick = stick, target = target](const QString &root) {
            EditSessionRegistry::ProbedIdentity probed;
            probed.strong = by == ToldApartBy::Number && seabass::gui::pathFromQString(root) == target;
            probed.id = !probed.strong ? QString() : stick->exchanged ? QStringLiteral("uuid-O") : QStringLiteral("uuid-T");
            return probed;
        });
        Page::setTargetIdentifierForTesting([by, stick = stick](const QString &) {
            return by == ToldApartBy::VolumeOnly && stick->exchanged ? QStringLiteral("volume-O") : QStringLiteral("volume-T");
        });
        Page::setTargetAskedHookForTesting([stick = stick] {
            if (stick->silent) {
                ++stick->hanging;
                seabass::tests::holdUntil("the target that does not answer", [&] { return !stick->silent.load(); });
                --stick->hanging;
            }
        });
        page = std::make_unique<Page>();
        QObject::connect(page.get(), &Page::confirmAgain, page.get(), [this] { ++asked; });
        QObject::connect(page.get(), &Page::targetChangedSinceAnalysis, page.get(), [this] { ++notTheDrive; });
        QObject::connect(page.get(), &Page::busyChanged, page.get(), [this, ran = false]() mutable {
            if (page->restoring()) {
                ran = true;
            } else if (std::exchange(ran, false) && beforeTheNewCount) {
                std::exchange(beforeTheNewCount, {})();
            }
        });
        page->setArchivePath(pathToQString(f.archive));
        lookAgain();
    }
    ~RestoreThatAsks()
    {
        using Page = seabass::gui::RestoreStickBackupController;
        stick->silent = false;
        page.reset();
        expect(seabass::tests::waitUntil([this] { return stick->hanging == 0; }), what + ": the looks end");
        driveAnswersWithinMs = 30000;
        Page::setTargetAskedHookForTesting({});
        Page::setTargetIdentifierForTesting({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
    RestoreThatAsks(const RestoreThatAsks &) = delete;
    RestoreThatAsks &operator=(const RestoreThatAsks &) = delete;

    void settle()
    {
        expect(seabass::tests::waitUntil([this] { return !page->busy(); }), what + ": it ends");
    }
    void lookAgain()
    {
        page->analyze(pathToQString(target));
        settle();
        expect(!page->preview().isEmpty(), what + ": compared" + said());
    }
    // The confirmation opens and is answered with yes.
    void confirmAndRestore()
    {
        page->confirming();
        page->restore(pathToQString(target), true);
        settle();
    }
    void add(const std::string &name) { writeFile(target / name, "keep me too"); }
    bool untouched() const
    {
        return fs::exists(target / "of-this-stick.txt") && fs::exists(target / "came-since.txt") && !fs::exists(target / "PIONEER");
    }
    bool restored() const
    {
        return page->errorMessage().isEmpty() && fs::exists(target / "PIONEER") && !fs::exists(target / "of-this-stick.txt")
            && !fs::exists(target / "came-since.txt");
    }
    std::string said() const
    {
        return " (" + page->errorMessage().toStdString() + " | " + page->statusMessage().toStdString() + ")";
    }
};

// A restore that asks again (#631) asks about the stick that was confirmed
// first. Another one put there before the new count, or while the second
// question is open, gets nothing written, however often it is confirmed.
void askedAgainIsAboutTheStickConfirmedFirst()
{
    for (const bool beforeTheNewCount : {true, false}) {
        RestoreThatAsks r(std::string("another stick ") + (beforeTheNewCount ? "before the new count" : "while it is asked again"),
                          RestoreThatAsks::ToldApartBy::Number);
        r.add("came-since.txt");
        if (beforeTheNewCount) {
            r.beforeTheNewCount = [&r] { r.stick->exchanged = true; };
        }
        r.confirmAndRestore();
        const int questions = beforeTheNewCount ? 0 : 1;
        expect(r.asked == questions && r.notTheDrive == 0, r.what + ": asked again only about the first stick" + r.said());
        if (beforeTheNewCount) {
            expect(r.page->errorMessage().contains(QStringLiteral("Another stick is where")), r.what + ": said at once" + r.said());
        } else {
            r.stick->exchanged = true;
            r.add("of-the-other.txt");
        }
        for (const int time : {1, 2}) {
            r.confirmAndRestore();
            expect(r.asked == questions && r.notTheDrive == time,
                   r.what + ", confirmed " + std::to_string(time) + " times: not the drive that was confirmed" + r.said());
            expect(r.untouched() && fs::exists(r.target / "of-the-other.txt") != beforeTheNewCount,
                   r.what + ", confirmed " + std::to_string(time) + " times: nothing written, nothing removed");
        }

        // The first one is back, as it was counted.
        fs::remove(r.target / "of-the-other.txt");
        r.stick->exchanged = false;
        r.confirmAndRestore();
        expect(r.restored() && r.asked == questions && r.notTheDrive == 2, r.what + ", the first one put back: restored" + r.said());
    }
}

// The same when only the volume number tells the two apart: asked whether to
// look again, and only after that the other stick can be restored to.
void anotherVolumeAtTheNewCount()
{
    RestoreThatAsks r("another volume number at the new count", RestoreThatAsks::ToldApartBy::VolumeOnly);
    r.add("came-since.txt");
    r.beforeTheNewCount = [&r] { r.stick->exchanged = true; };
    r.confirmAndRestore();
    expect(r.asked == 0 && r.notTheDrive == 1 && r.untouched(), r.what + ": not asked again, but to look again" + r.said());
    r.confirmAndRestore();
    expect(r.asked == 0 && r.notTheDrive == 2 && r.untouched(), r.what + ", confirmed all the same: not touched" + r.said());
    r.lookAgain();
    expect(r.notTheDrive == 2 && r.untouched(), r.what + ", looked at again: nothing starts by itself" + r.said());
    r.confirmAndRestore();
    expect(r.restored() && r.notTheDrive == 2, r.what + ", looked at again and confirmed: restored" + r.said());
}

// The target gives no answer at the new count, nor when Restore is pressed
// then. Try Again still compares with the stick that was confirmed (#637).
void noAnswerAtTheNewCount()
{
    for (const bool exchanged : {true, false}) {
        RestoreThatAsks r(std::string("no answer at the new count, then ") + (exchanged ? "another stick" : "the same stick"),
                          RestoreThatAsks::ToldApartBy::Number);
        r.add("came-since.txt");
        r.beforeTheNewCount = [&r] {
            driveAnswersWithinMs = 500;
            r.stick->silent = true;
        };
        r.confirmAndRestore();
        expect(r.asked == 0 && r.page->canTryAgain() && r.untouched(), r.what + ": said, and it can be tried again" + r.said());
        r.confirmAndRestore();
        expect(r.notTheDrive == 0 && r.page->canTryAgain() && r.untouched(), r.what + ", Restore pressed: the same" + r.said());
        r.stick->exchanged = exchanged;
        driveAnswersWithinMs = seabass::tests::HangLimitMs;
        r.stick->silent = false;
        r.page->tryAgain();
        r.settle();
        expect(r.page->errorMessage().contains(QStringLiteral("Another stick is where")) == exchanged && !r.page->canTryAgain()
                   && r.untouched(),
               r.what + ", tried again: " + (exchanged ? "said" : "compared") + r.said());
        r.confirmAndRestore();
        if (exchanged) {
            expect(r.notTheDrive == 1 && r.untouched(), r.what + ", confirmed: not touched" + r.said());
        } else {
            expect(r.notTheDrive == 0 && r.restored(), r.what + ", confirmed: restored" + r.said());
        }
    }
}

// The same, and nobody presses anything: the drive's row turns silent and then
// normal, which compares by itself (#637). It is still the stick that was
// confirmed first that counts (#631).
void theRowTurnsAfterNoAnswerAtTheNewCount()
{
    namespace media = seabass::infrastructure::media;
    struct List
    {
        std::atomic<bool> silent{false};
        std::atomic<bool> exchanged{false};
        std::atomic<int> hanging{0};
    };
    // The drive list has it as a stick, so it is written to only while it is
    // one: a mounted drive, or a folder this rule takes for one.
    const fs::path target = seabass::testing::scratchRoot() / "stick_backup_swapped_test" / "TARGET";
    seabass::infrastructure::paths::setStickRootRuleForTesting([target](const fs::path &root) { return root == target; });
    for (const bool exchanged : {true, false}) {
        const auto list = std::make_shared<List>();
        media::setStandInSticksForTesting([list, target] {
            DetectedStick stick;
            stick.mounted = true;
            stick.devicePath = "/dev/target1";
            stick.mountPoint = seabass::pathToUtf8(target);
            stick.label = stick.identity.label = "TARGET";
            stick.identity.filesystemUuid = list->exchanged ? "O" : "T";
            return std::vector<DetectedStick>{stick};
        });
        media::setStandInDriveAskedForTesting([list](const std::string &) {
            ++list->hanging;
            seabass::tests::holdUntil("the list's look", [&] { return !list->silent.load(); });
            --list->hanging;
        });
        {
            RestoreThatAsks r(std::string("no answer at the new count, then the row turns with ")
                                  + (exchanged ? "another stick" : "the same stick"),
                              RestoreThatAsks::ToldApartBy::Number);
            const auto listedSilent = [&r] {
                return !r.page->disks().isEmpty() && r.page->disks().front().toMap().value(QStringLiteral("silent")).toBool();
            };
            expect(seabass::tests::waitUntil([&r] { return !r.page->disks().isEmpty(); }), r.what + ": listed");
            r.add("came-since.txt");
            r.beforeTheNewCount = [&r] {
                driveAnswersWithinMs = 500;
                r.stick->silent = true;
            };
            r.confirmAndRestore();
            expect(r.asked == 0 && r.page->canTryAgain() && r.untouched(), r.what + ": said" + r.said());
            media::driveListedWithinMs = 300;
            list->silent = true;
            r.page->refresh();
            expect(seabass::tests::waitUntil(listedSilent), r.what + ": listed as silent");
            expect(r.page->canTryAgain() && r.untouched(), r.what + ": nothing is compared yet" + r.said());

            r.stick->exchanged = exchanged;
            list->exchanged = exchanged;
            driveAnswersWithinMs = seabass::tests::HangLimitMs;
            media::driveListedWithinMs = seabass::tests::HangLimitMs;
            r.stick->silent = false;
            list->silent = false;
            expect(seabass::tests::waitUntil([&r] { return !r.page->canTryAgain() && !r.page->busy(); }),
                   r.what + ": compared by itself" + r.said());
            expect(!listedSilent() && r.page->errorMessage().contains(QStringLiteral("Another stick is where")) == exchanged,
                   r.what + ": " + (exchanged ? "said" : "nothing to say") + r.said());
            expect(r.asked == 0 && r.notTheDrive == 0 && r.untouched(), r.what + ": nothing written, nothing removed" + r.said());
            if (exchanged) {
                r.confirmAndRestore();
                expect(r.notTheDrive == 1 && r.untouched(), r.what + ", confirmed: not touched" + r.said());
                r.stick->exchanged = false;
                list->exchanged = false;
            }
            r.confirmAndRestore();
            expect(r.restored() && r.asked == 0 && r.notTheDrive == (exchanged ? 1 : 0),
                   r.what + (exchanged ? ", the first one put back" : "") + ", confirmed: restored" + r.said());
        }
        expect(seabass::tests::waitUntil([&] { return list->hanging == 0; }), "the list's looks end");
        media::driveListedWithinMs = 3000;
        media::setStandInDriveAskedForTesting({});
        media::setStandInSticksForTesting({});
    }
    seabass::infrastructure::paths::setStickRootRuleForTesting({});
}

// Asked a second and a third time, it is still the first stick that counts.
void askedAThirdTime()
{
    RestoreThatAsks r("asked again three times", RestoreThatAsks::ToldApartBy::Number);
    for (const int time : {1, 2, 3}) {
        r.add(time == 1 ? "came-since.txt" : "came-since-" + std::to_string(time) + ".txt");
        r.confirmAndRestore();
        expect(r.asked == time && r.untouched(), r.what + ": time " + std::to_string(time) + r.said());
    }
    r.stick->exchanged = true;
    r.confirmAndRestore();
    expect(r.asked == 3 && r.notTheDrive == 1 && r.untouched(), r.what + ", another stick: not touched" + r.said());
    r.stick->exchanged = false;
    r.confirmAndRestore();
    expect(r.restored() && r.asked == 3, r.what + ", the first one put back: restored" + r.said());
}

// Another backup is picked while the drive is counted anew: what was
// confirmed was the restore of the first one, so nothing is asked again.
void anotherBackupPickedAtTheNewCount()
{
    RestoreThatAsks r("another backup picked at the new count", RestoreThatAsks::ToldApartBy::Number);
    const fs::path other = r.f.backups / "ANOTHER.zip";
    fs::copy_file(r.f.archive, other);
    r.add("came-since.txt");
    // Behind the new count, which starts in the same call.
    r.beforeTheNewCount = [&r, other] {
        QMetaObject::invokeMethod(
            r.page.get(),
            [&r, other] {
                r.page->setArchivePath(pathToQString(other));
                r.page->analyze(pathToQString(r.target));
            },
            Qt::QueuedConnection);
        // Held until then: the new count must not have ended before.
        r.stick->silent = true;
    };
    r.page->confirming();
    r.page->restore(pathToQString(r.target), true);
    expect(seabass::tests::waitUntil([&r, other] { return r.page->archivePath() == pathToQString(other); }), r.what + ": picked");
    r.stick->silent = false;
    r.settle();
    expect(!r.page->preview().isEmpty() && r.asked == 0 && r.untouched(), r.what + ": compared, not asked" + r.said());
}

// After a comparison without an answer the target is compared again by itself:
// when its row in the list turns normal, and after each of two saves. It never
// answers for the person who has the confirmation open (#637).
void aSilentTargetIsComparedAgain()
{
    enum class Again { TheListTurns, TwoSaves, TheDialogIsOpen };
    struct Drive
    {
        std::atomic<bool> silent{true};
        std::atomic<bool> listSilent{false};
        std::atomic<int> hanging{0};
        std::atomic<int> asked{0};
    };
    namespace media = seabass::infrastructure::media;
    using Page = seabass::gui::RestoreStickBackupController;
    auto *registry = EditSessionRegistry::instance();
    for (const Again again : {Again::TheListTurns, Again::TwoSaves, Again::TheDialogIsOpen}) {
        const std::string what = std::string("compared again, ")
            + (again == Again::TheListTurns ? "the list turns normal"
               : again == Again::TwoSaves   ? "two saves"
                                            : "the dialog is open");
        Fixture f;
        f.backUpA(f.archive);
        const fs::path target = f.root / "TARGET";
        const QString targetQ = pathToQString(target);
        writeFile(target / "of-this-stick.txt", "keep me");
        const auto drive = std::make_shared<Drive>();
        media::setStandInSticksForTesting([target] {
            DetectedStick stick;
            stick.mounted = true;
            stick.devicePath = "/dev/target1";
            stick.mountPoint = seabass::pathToUtf8(target);
            stick.label = "TARGET";
            return std::vector<DetectedStick>{stick};
        });
        media::setStandInDriveAskedForTesting([drive](const std::string &) {
            ++drive->hanging;
            seabass::tests::holdUntil("the list's look", [&] { return !drive->listSilent.load(); });
            --drive->hanging;
        });
        Page::setTargetAskedHookForTesting([drive] {
            ++drive->hanging;
            ++drive->asked;
            seabass::tests::holdUntil("the target that does not answer", [&] { return !drive->silent.load(); });
            --drive->hanging;
        });
        EditSessionRegistry::setStickIdentityProbeForTesting([target](const QString &root) {
            EditSessionRegistry::ProbedIdentity stick;
            stick.strong = seabass::gui::pathFromQString(root) == target;
            stick.id = stick.strong ? QStringLiteral("uuid-T") : QString();
            return stick;
        });
        const QString id = QStringLiteral("compared-again");
        {
            Page page;
            int askedAgain = 0;
            QObject::connect(&page, &Page::confirmAgain, &page, [&] { ++askedAgain; });
            const auto until = [&](const std::function<bool()> &done, const std::string &step) {
                expect(seabass::tests::waitUntil([&] { return !page.busy() && done(); }),
                       what + ": " + step + " (" + page.errorMessage().toStdString() + ")");
            };
            const auto compared = [&] { return !page.preview().isEmpty() && page.errorMessage().isEmpty(); };
            const auto answers = [&] {
                driveAnswersWithinMs = seabass::tests::HangLimitMs;
                drive->silent = false;
                expect(seabass::tests::waitUntil([&] { return drive->hanging == 0; }), what + ": the looks end");
            };
            until([&] { return !page.disks().isEmpty(); }, "listed");
            page.setArchivePath(pathToQString(f.archive));
            driveAnswersWithinMs = 500;

            if (again == Again::TheListTurns) {
                page.analyze(targetQ);
                until([&] { return page.canTryAgain(); }, "the comparison ends");
                media::driveListedWithinMs = 300;
                drive->listSilent = true;
                page.refresh();
                until([&] { return page.disks().front().toMap().value(QStringLiteral("silent")).toBool(); }, "listed as silent");
                expect(page.canTryAgain() && drive->asked == 1, what + ": nothing is compared while it is silent");
                media::driveListedWithinMs = seabass::tests::HangLimitMs;
                drive->listSilent = false;
                // The list turns, but the comparison gets no answer again: said, and not tried on and on.
                until([&] { return drive->asked == 2 && page.canTryAgain(); }, "compared as the row turns");
                page.refresh();
                (void)seabass::tests::waitUntil([] { return false; }, 1000);
                expect(drive->asked == 2 && page.canTryAgain(), what + ": once for each turn");
                answers();
                page.tryAgain();
                until(compared, "compared");
            } else if (again == Again::TwoSaves) {
                auto *session = registry->openSession(id, QStringLiteral("TARGET"), pathToQString(target / "PIONEER"));
                const auto save = [&] {
                    const auto mayEnd = std::make_shared<std::atomic<bool>>(false);
                    expect(session->stage(std::make_unique<HeldChange>(mayEnd)), what + ": staged");
                    session->saveInBackground();
                    expect(session->writing(), what + ": the save runs");
                    return mayEnd;
                };
                const auto saysSaving = [&] {
                    return page.canTryAgain() && page.errorMessage().contains(QStringLiteral("Seabass is still saving."));
                };
                const auto first = save();
                page.analyze(targetQ);
                until(saysSaving, "said during the first save");
                *first = true;
                expect(seabass::tests::waitUntil([&] { return !session->writing() && drive->asked == 2; }),
                       what + ": compared after the first save");
                const auto second = save();
                until(saysSaving, "no answer, said during the second save");
                expect(drive->asked == 2, what + ": one comparison for the first save");
                answers();
                *second = true;
                until(compared, "compared after the second save");
                expect(drive->asked == 3, what + ": and one for the second");
                expect(seabass::tests::waitUntil([&] { return !session->writing(); }), what + ": the save ends");
                registry->closeSession(id);
            } else {
                drive->silent = false;
                page.analyze(targetQ);
                until([&] { return page.preview().value(QStringLiteral("extras")).toInt() == 1; }, "compared at first");
                drive->silent = true;
                expect(!registry
                            ->enterDirectWrite(id, QStringLiteral("STICK"), EditSessionRegistry::HoldKind::Plain, true,
                                               QStringLiteral("restore"), targetQ)
                            .has_value(),
                       what + ": the write is held");
                page.confirming();
                page.restore(targetQ, true);
                expect(page.canTryAgain() && !page.busy(), what + ": Restore got no answer");
                page.confirming();  // the dialog is open again, for one file
                writeFile(target / "came-since.txt", "keep me too");
                answers();
                registry->leaveDirectWrite(id);
                until([&] { return page.preview().value(QStringLiteral("extras")).toInt() == 2; }, "compared by itself");
                expect(askedAgain == 0 && !page.restoring(), what + ": nothing is answered for the person");
                page.restore(targetQ, true);
                until([&] { return askedAgain != 0; }, "accepted, it asks again: two files now");
                expect(askedAgain == 1 && fs::exists(target / "came-since.txt"), what + ": asked once, nothing removed");
            }
            expect(fs::exists(target / "of-this-stick.txt") && !fs::exists(target / "PIONEER"), what + ": nothing is restored by itself");
        }
        driveAnswersWithinMs = 30000;
        media::driveListedWithinMs = 3000;
        Page::setTargetAskedHookForTesting({});
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        media::setStandInDriveAskedForTesting({});
        media::setStandInSticksForTesting({});
    }
}

// Unsaved changes stay while their stick does not answer (#637), and are only
// spoken of as those of a pulled stick when it really is pulled.
void aSilentStickKeepsItsChanges()
{
    namespace media = seabass::infrastructure::media;
    struct Drive
    {
        std::atomic<bool> silent{false};
        std::atomic<bool> plugged{true};
        std::atomic<int> hanging{0};
    };
    const std::string what = "unsaved changes on a silent stick";
    Fixture f;
    const fs::path root = f.root / "EDITED";
    fs::create_directories(root / "PIONEER" / "rekordbox");
    const auto drive = std::make_shared<Drive>();
    DetectedStick stick;
    stick.devicePath = "/dev/edited1";
    stick.mountPoint = seabass::pathToUtf8(root);
    stick.mounted = true;
    stick.label = stick.identity.label = "EDITED";
    stick.identity.filesystemUuid = "EDITED-0637";
    media::setStandInSticksForTesting([drive, stick] {
        return drive->plugged ? std::vector<DetectedStick>{stick} : std::vector<DetectedStick>{};
    });
    media::setStandInDriveAskedForTesting([drive](const std::string &) {
        ++drive->hanging;
        seabass::tests::holdUntil("the edited stick", [&] { return !drive->silent.load(); });
        --drive->hanging;
    });
    auto *registry = EditSessionRegistry::instance();
    {
        seabass::gui::MediaController window;
        expect(seabass::tests::waitUntil([&] { return window.sticksModel()->sticks().size() == 1; }), what + ": listed");
        registry->setMediaController(&window);
        const QString id = QString::fromStdString(stick.identity.libraryId());
        auto *session = registry->openSession(id, QStringLiteral("EDITED"), pathToQString(root / "PIONEER"));
        const auto mayEnd = std::make_shared<std::atomic<bool>>(true);
        expect(session->stage(std::make_unique<HeldChange>(mayEnd)) && session->dirty(), what + ": staged");

        media::driveListedWithinMs = 300;
        drive->silent = true;
        window.detectNow();
        QCoreApplication::processEvents();
        expect(window.sticksModel()->sticks().front().silent, what + ": it does not answer");
        expect(session->dirty() && session->stickPresent() && !registry->stickRemovedSession(), what + ": they stay, no notice");

        drive->plugged = false;
        window.detectNow();
        QCoreApplication::processEvents();
        expect(session->dirty() && !session->stickPresent() && registry->stickRemovedSession() == session,
               what + ": pulled, the notice comes");

        drive->silent = false;
        expect(seabass::tests::waitUntil([&] { return drive->hanging == 0; }), what + ": the look ends");
        media::driveListedWithinMs = 3000;
        drive->plugged = true;
        window.detectNow();
        QCoreApplication::processEvents();
        expect(session->dirty() && session->stickPresent(), what + ": back, and nothing is lost");
        registry->acknowledgeStickReturned();
        session->discard();
        registry->closeSession(id);
        registry->setMediaController(nullptr);
    }
    media::setStandInDriveAskedForTesting({});
    media::setStandInSticksForTesting({});
}

// The same for a restore (#626): the drive that was previewed is looked at
// again before the first write and before the extras are removed.
void anotherTargetThanTheOneRestoredTo()
{
    enum class When { Never, BeforeTheFirstWrite, BeforeTheExtrasGo, NoNumber, KnownLater, GoneAtTheFirstLook, GoneBeforeTheExtrasGo,
                      GoneAfterAStoppedOne };
    // Never first: only as an undisturbed restore writes and removes here
    // does "not touched" say anything.
    for (const When when : {When::Never, When::BeforeTheFirstWrite, When::BeforeTheExtrasGo, When::NoNumber, When::KnownLater,
                            When::GoneAtTheFirstLook, When::GoneBeforeTheExtrasGo, When::GoneAfterAStoppedOne}) {
        const std::string what = "restore, the target "
            + std::string(when == When::Never                 ? "left alone"
                          : when == When::BeforeTheFirstWrite ? "exchanged after Restore was pressed"
                          : when == When::BeforeTheExtrasGo   ? "exchanged while it is written"
                          : when == When::NoNumber            ? "without any number"
                          : when == When::GoneAtTheFirstLook  ? "gone after Restore was pressed"
                          : when == When::GoneBeforeTheExtrasGo ? "gone once it is written"
                          : when == When::GoneAfterAStoppedOne ? "gone again, after a restore of it that stopped"
                                                              : "with a number that can only be read later");
        Fixture f;
        f.backUpA(f.archive);
        const fs::path target = f.root / "TARGET";
        const fs::path extra = target / "of-this-stick.txt";
        const fs::path library = target / "PIONEER" / "rekordbox" / "export.pdb";
        writeFile(extra, "keep me");
        const fs::path away = f.root / "AWAY";
        // Every case has a stick of its own: a restore that stops is noted
        // for its stick until one ends complete, and changes what the next
        // one says. The last case is the stick of the one before it, for that.
        const char own = static_cast<char>('a' + static_cast<int>(when == When::GoneAfterAStoppedOne ? When::GoneBeforeTheExtrasGo : when));
        std::atomic<bool> pressed = false;
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([&pressed, when, own, target, library, away](const QString &root) {
            char id = '-';
            // Pulled as the restore itself looks, on its own thread.
            const bool restoreAsks = pressed && QThread::currentThread() != QCoreApplication::instance()->thread();
            if (restoreAsks && fs::exists(target)
                && (when == When::GoneAtTheFirstLook || when == When::GoneAfterAStoppedOne
                    || (when == When::GoneBeforeTheExtrasGo && fs::exists(library)))) {
                fs::rename(target, away);
            }
            if (seabass::gui::pathFromQString(root) == target && fs::exists(target)) {
                const bool other = (when == When::BeforeTheFirstWrite && pressed)
                    || (when == When::BeforeTheExtrasGo && fs::exists(library));
                const bool none = when == When::NoNumber || (when == When::KnownLater && !pressed);
                id = none ? '-' : other ? 'O' : own;
            }
            seabass::gui::EditSessionRegistry::ProbedIdentity stick;
            stick.strong = id != '-';
            stick.id = id == '-' ? QString() : QStringLiteral("uuid-") + QLatin1Char(id);
            return stick;
        });
        seabass::gui::RestoreStickBackupController page;
        const auto wait = [&page](const std::function<bool()> &done) {
            for (int i = 0; i < 3000 && (page.busy() || !done()); ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents);
                QThread::msleep(10);
            }
            assert(!page.busy() && done());
        };
        page.setArchivePath(pathToQString(f.archive));
        page.analyze(pathToQString(target));
        wait([&page] { return !page.preview().isEmpty(); });
        // Once it runs: at the press the page looks for itself.
        QObject::connect(&page, &seabass::gui::RestoreStickBackupController::busyChanged, &page, [&] {
            if (page.restoring()) {
                pressed = true;
            }
        });
        page.restore(pathToQString(target), true);
        wait([&page] { return !page.errorMessage().isEmpty() || !page.statusMessage().isEmpty(); });
        const QString why = page.errorMessage();
        const std::string said = " (" + why.toStdString() + " | " + page.statusMessage().toStdString() + ")";
        if (when == When::Never || when == When::NoNumber) {
            expect(why.isEmpty() && fs::exists(library) && !fs::exists(extra), what + ": restored, and the extra is gone" + said);
        } else if (when == When::GoneAtTheFirstLook || when == When::GoneBeforeTheExtrasGo || when == When::GoneAfterAStoppedOne) {
            expect(!fs::exists(target) && fs::exists(away / "of-this-stick.txt")
                       && fs::exists(away / "PIONEER") == (when == When::GoneBeforeTheExtrasGo),
                   what + ": nothing is written or removed after that" + said);
            expect(page.result().value(QStringLiteral("extrasRemoved")).toInt() == 0, what + ": and none counted as removed");
            expect(when == When::GoneAfterAStoppedOne
                       ? why.contains(QStringLiteral("It is still only partly restored from the restore that stopped earlier: "
                                                     "reconnect it and carry on, or restore again."))
                       : why.contains(QStringLiteral("Reconnect it and restore again")),
                   what + ": said, with a way on" + said);
        } else if (when == When::BeforeTheExtrasGo) {
            expect(fs::exists(library) && fs::exists(extra), what + ": nothing is removed" + said);
            expect(why.contains(QStringLiteral("Nothing was removed")) && why.contains(QStringLiteral("start again")),
                   what + ": said, with a way on" + said);
        } else {
            expect(!fs::exists(library) && !fs::exists(target / "Contents") && fs::exists(extra), what + ": not touched" + said);
            expect(why.contains(QStringLiteral("The target was not touched."))
                       && why.contains(QStringLiteral("in the list of drives"))
                       && why.contains(when == When::KnownLater ? QStringLiteral("could not make sure") : QStringLiteral("Another stick is where")),
                   what + ": said, with a way on" + said);
        }
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
}

// A drive that does not answer (#637): another one holds nothing up, and the
// target is waited for only so long. Cancel ends the wait, and so does
// closing the page, while the look at the drive still hangs.
void aDriveThatDoesNotAnswer()
{
    enum class When { AnotherIsSilent, TargetIsSilent, SilentBeforeTheExtras, Cancelled, Closed };
    struct Drives
    {
        std::atomic<bool> silent{false};
        std::atomic<bool> armed{false};
        std::atomic<int> hanging{0};
        std::atomic<int> asked{0};
    };
    for (const bool restores : {false, true}) {
        for (const When when : {When::AnotherIsSilent, When::TargetIsSilent, When::SilentBeforeTheExtras, When::Cancelled, When::Closed}) {
            const std::string what = std::string(restores ? "restore, " : "clone, ")
                + (when == When::AnotherIsSilent  ? "another drive does not answer"
                   : when == When::TargetIsSilent ? "the target does not answer"
                   : when == When::SilentBeforeTheExtras ? "the target does not answer once it is written"
                   : when == When::Cancelled      ? "the target does not answer, Cancel"
                                                  : "the target does not answer, the page is closed");
            Fixture f;
            f.backUpA(f.archive);
            const fs::path target = f.root / "TARGET";
            const fs::path library = target / "PIONEER" / "rekordbox" / "export.pdb";
            const fs::path extra = target / "of-this-stick.txt";
            writeFile(extra, "keep me");
            seabass::infrastructure::paths::setStickRootRuleForTesting([target](const fs::path &root) { return root == target; });
            // Outlives the looks that were left behind.
            const auto drives = std::make_shared<Drives>();
            const std::string silentAt = when == When::AnotherIsSilent ? "/seabass-another-drive" : seabass::pathToUtf8(target);
            // The system is asked, not the fixture's stand-in for it.
            EditSessionRegistry::setStickIdentityProbeForTesting({});
            using namespace seabass::infrastructure::media;
            setStandInSticksForTesting([target] {
                DetectedStick picked;
                picked.mounted = true;
                picked.mountPoint = seabass::pathToUtf8(target);
                picked.label = "TARGET";
                DetectedStick another;
                another.mounted = true;
                another.mountPoint = "/seabass-another-drive";
                another.label = "ANOTHER";
                return std::vector<DetectedStick>{another, picked};
            });
            setStandInDriveAskedForTesting([drives, silentAt, target, when](const std::string &mountPoint) {
                ++drives->asked;
                if (when == When::SilentBeforeTheExtras && drives->armed && fs::exists(target / "PIONEER")) {
                    drives->armed = false;
                    drives->silent = true;
                }
                if (mountPoint == silentAt && drives->silent) {
                    ++drives->hanging;
                    seabass::tests::holdUntil("the drive that does not answer", [&] { return !drives->silent.load(); });
                    --drives->hanging;
                }
            });
            seabass::gui::CloneStickController::setStickReaderForTesting([](const QString &) {
                seabass::infrastructure::system::StickHardwareInfo info;
                info.stickIdentifier = "uuid-A";
                return info;
            });
            const auto until = [&what](const std::function<bool()> &done) {
                expect(seabass::tests::waitUntil(done), what + ": it ends");
            };
            std::unique_ptr<seabass::gui::CloneStickController> clone;
            std::unique_ptr<seabass::gui::RestoreStickBackupController> restore;
            if (restores) {
                restore = std::make_unique<seabass::gui::RestoreStickBackupController>();
                until([&] { return !restore->disks().isEmpty(); });
                restore->setArchivePath(pathToQString(f.archive));
                restore->analyze(pathToQString(target));
                until([&] { return !restore->preview().isEmpty(); });
            } else {
                clone = std::make_unique<seabass::gui::CloneStickController>();
                clone->configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(target),
                                 QStringLiteral("TARGET"), pathToQString(f.backups));
                until([&] { return !clone->busy(); });
            }
            // The window's own list, told of a written stick as Main.qml tells it:
            // it looks at that very drive, and must not wait for it.
            seabass::gui::MediaController window;
            until([&] { return window.sticksModel()->sticks().size() == 2; });
            int written = 0;
            int gone = 0;
            const auto told = [&] {
                ++written;
                window.detect();
            };
            if (restores) {
                QObject::connect(restore.get(), &seabass::gui::RestoreStickBackupController::stickContentsChanged, &window, told);
            } else {
                QObject::connect(clone.get(), &seabass::gui::CloneStickController::stickContentsChanged, &window, told);
            }
            QObject::connect(&window, &seabass::gui::MediaController::stickGone, [&] { ++gone; });
            driveListedWithinMs = 300;
            // As long as the test may take, where the limit has no part in it.
            driveAnswersWithinMs = when == When::TargetIsSilent || when == When::SilentBeforeTheExtras ? 1000 : seabass::tests::HangLimitMs;
            drives->asked = 0;
            drives->armed = true;
            // At the press the restore page looks for itself, and says so
            // (aSilentTargetThatIsWritten()): here it is the run that looks.
            const bool silentOnceItRuns = restores && when != When::AnotherIsSilent && when != When::SilentBeforeTheExtras;
            if (silentOnceItRuns) {
                QObject::connect(restore.get(), &seabass::gui::RestoreStickBackupController::busyChanged, restore.get(),
                                 [&restore, drives] {
                                     if (restore && restore->restoring()) {
                                         drives->silent = true;
                                     }
                                 });
            }
            drives->silent = !silentOnceItRuns && when != When::SilentBeforeTheExtras;
            const auto busy = [&] { return restores ? restore->busy() : clone->busy(); };
            if (restores) {
                restore->restore(pathToQString(target), true);
            } else {
                clone->start(true);
            }
            if (when == When::Cancelled || when == When::Closed) {
                until([&] { return drives->hanging.load() > 0; });
                expect(busy(), what + ": it waits");
            }
            if (when == When::Cancelled) {
                restores ? restore->cancel() : clone->cancel();
            }
            if (when == When::Closed) {
                clone.reset();
                restore.reset();
            } else {
                until([&] { return !busy(); });
            }
            const QString said = when == When::Closed ? QString() : restores ? restore->errorMessage() : clone->errorMessage();
            if (when == When::AnotherIsSilent) {
                expect(drives->asked > 0, what + ": the target was asked");
                expect(said.isEmpty() && fs::exists(library) && !fs::exists(extra), what + ": done (" + said.toStdString() + ")");
            } else if (when == When::SilentBeforeTheExtras) {
                expect(drives->hanging > 0, what + ": the drive still hangs");
                expect(fs::exists(library) && fs::exists(extra), what + ": written, and nothing removed");
                expect(said.startsWith(QStringLiteral("USB stick TARGET doesn't answer. Nothing was removed from it")),
                       what + ": said (" + said.toStdString() + ")");
                expect(written == 1, what + ": the stick list is told");
                until([&] {
                    const auto &sticks = window.sticksModel()->sticks();
                    return std::any_of(sticks.begin(), sticks.end(), [](const DetectedStick &stick) { return stick.silent; });
                });
                expect(drives->hanging > 0, what + ": the list did not wait for the drive");
                expect(window.sticksModel()->sticks().size() == 2 && gone == 0, what + ": it is not taken for pulled");
            } else {
                expect(drives->hanging > 0, what + ": the drive still hangs");
                expect(!fs::exists(library) && fs::exists(extra), what + ": not touched");
            }
            if (when == When::TargetIsSilent) {
                expect(said.startsWith(QStringLiteral("USB stick TARGET doesn't answer. Nothing was written to it. Try again in a moment.")),
                       what + ": said, with a way on (" + said.toStdString() + ")");
            }
            // The page looks at its drives again after a run: all let go first.
            drives->silent = false;
            clone.reset();
            restore.reset();
            until([&] { return drives->hanging.load() == 0; });
            driveAnswersWithinMs = 30000;
            driveListedWithinMs = 3000;
            setStandInDriveAskedForTesting({});
            setStandInSticksForTesting({});
            seabass::infrastructure::paths::setStickRootRuleForTesting({});
            seabass::gui::CloneStickController::setStickReaderForTesting({});
        }
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path sandbox = seabass::testing::scratchRoot() / "stick_backup_swapped_test_home";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    seabass::testing::sandboxSeabassHome(sandbox / "home");
    seabass::testing::sandboxSettings(sandbox / "config");
    QCoreApplication app(argc, argv);
    stickWaitForTesting = [] {};

    exchangedForOneWithTheSameName();
    exchangedForCertain();
    pulledWhileThePageLooks();
    startedAtOnce();
    goneAtThePress();
    goneWhileThePageLooksAgain();
    replaceAsksWhichStickIsThere();
    pulledDuringTheWalk();
    pulledDuringAClone();
    anotherTargetThanTheOnePicked();
    anotherTargetThanTheOneRestoredTo();
    aCopyGoesByWhatItsDialogOpenedWith();
    aRestoreGoesByWhatItsDialogOpenedWith();
    askedAgainIsAboutTheStickConfirmedFirst();
    anotherVolumeAtTheNewCount();
    noAnswerAtTheNewCount();
    theRowTurnsAfterNoAnswerAtTheNewCount();
    askedAThirdTime();
    anotherBackupPickedAtTheNewCount();
    aDriveThatDoesNotAnswer();
    aSilentTargetThatIsWritten();
    aSilentTargetIsComparedAgain();
    aSilentStickKeepsItsChanges();
    pulledCloneRunsAgainWhenTheStickIsBack();
    pullHeardLateCountsOnlyWhenTheBackupBrokeOff();
    pulledBackupRunsAgainWhenTheStickIsBack();
    backupPullHeardLateCountsOnlyWhenItBrokeOff();
    compactWithTheDrivePulledSaysSo();
    pulledBackupComesBackToABusyPage();
    archiveStickPulledDuringTheWrite();

    fs::remove_all(sandbox, ec);
    assert(failures == 0);
    std::cout << "stick_backup_swapped_test: ok\n";
    return failures == 0 ? 0 : 1;
}
