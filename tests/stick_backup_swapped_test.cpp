// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Full Stick Backup when the stick the page looked at is not the one that
// is there any more: exchanged for another one with the same name at the
// same mount point, or pulled (#249). Every backup keeps holding the stick
// its identifier names.

#include <QCoreApplication>
#include <QThread>

#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>

#include "application/bounded_look.hpp"
#include "application/ports/removable_media_locator.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "gui/clone_stick_controller.hpp"
#include "gui/restore_stick_backup_controller.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_backup_controller.hpp"
#include "infrastructure/media/media_factory.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "hang_limit.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using seabass::gui::pathToQString;
using seabass::gui::StickBackupController;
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

// Which stick a folder is: the test's stand-in for a filesystem's UUID.
std::string stickAt(const fs::path &root)
{
    return fs::exists(root / "Contents" / "a.mp3") ? "uuid-A" : fs::exists(root / "Contents" / "b.mp3") ? "uuid-B" : "MYSTICK-0";
}

struct Fixture
{
    fs::path root = seabass::testing::scratchRoot() / "stick_backup_swapped_test";
    fs::path mount = root / "MYSTICK";
    fs::path backups = root / "Backups";
    fs::path archive = backups / "MYSTICK.zip";
    // Called after the controller has read which stick is there.
    std::function<void()> afterRead;
    std::unique_ptr<StickBackupController> page;
    int previews = 0;

    Fixture()
    {
        fs::remove_all(root);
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
    }
    ~Fixture()
    {
        page.reset();
        StickBackupController::setStickReaderForTesting({});
        std::error_code ec;
        fs::remove_all(root, ec);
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
        for (int i = 0; i < 3000; ++i) {
            QCoreApplication::processEvents(QEventLoop::AllEvents);
            QThread::msleep(10);
            if (previews > before && !page->previewing() && !page->busy()) {
                return;
            }
        }
        assert(false && "the controller never settled");
    }
    void backUp()
    {
        page->backUp();
        settle();
    }
    void pull() { fs::rename(mount, root / "A"); }
    void plugInB() { fs::rename(root / "B", mount); }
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
    fs::rename(f.mount, f.root / "B");
    f.page->replaceCollidingBackup();
    expect(readFile(f.archive) == before
               && f.page->errorMessage() == QStringLiteral("The stick could not be read, so MYSTICK.zip was not replaced."),
           "Replace it, with the stick gone: refused, and said");
    fs::rename(f.root / "A", f.mount);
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
    fs::rename(f.mount, f.root / "B");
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
            for (int i = 0; i < 3000 && clone.busy(); ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents);
                QThread::msleep(10);
            }
            assert(!clone.busy());
        };
        clone.configure(QStringLiteral("MYSTICK"), pathToQString(f.mount / "PIONEER"), QString(), pathToQString(target),
                        QStringLiteral("TARGET"), pathToQString(f.backups));
        wait();
        clone.start(false);
        wait();
        seabass::gui::CloneStickController::setStickReaderForTesting({});
        expect(readFile(f.archive) == before && fs::is_empty(target)
                   && clone.result().value("message").toString().contains(QStringLiteral("The stick could not be read, so the backup was not changed.")),
               std::string("pulled during a clone, ") + (lost == 2 ? "the walk" : "the reading") + ": nothing is written, and said");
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
        const fs::path control = f.root / "CONTROL";
        writeFile(control / "of-this-stick.txt", "keep me");
        std::atomic<char> there = when == When::NoNumber || when == When::KnownLater ? '-' : 'T';
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([&there, target, control](const QString &root) {
            StickIdentity stick;
            if (seabass::gui::pathFromQString(root) == control) {
                stick.filesystemUuid = "uuid-control";
            } else if (seabass::gui::pathFromQString(root) == target && there != '-') {
                stick.filesystemUuid = there == 'O' ? "uuid-O" : "uuid-T";
                stick.hardwareSerial = there == 'T' ? "serial-T" : "serial-O";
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
        std::atomic<bool> exchanged = false;
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([&exchanged, target](const QString &root) {
            StickIdentity stick;
            if (seabass::gui::pathFromQString(root) == target) {
                stick.filesystemUuid = exchanged ? "uuid-O" : "uuid-T";
            }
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
            StickIdentity stick;
            if (seabass::gui::pathFromQString(root) == target) {
                stick.filesystemUuid = exchanged ? "uuid-O" : "uuid-T";
            }
            return stick;
        });
        seabass::gui::RestoreStickBackupController page;
        bool askedAgain = false;
        QObject::connect(&page, &seabass::gui::RestoreStickBackupController::confirmAgain, &page, [&] { askedAgain = true; });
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
        wait([&] { return askedAgain || !page.errorMessage().isEmpty() || !page.statusMessage().isEmpty(); });
        const std::string said = " (" + page.errorMessage().toStdString() + " | " + page.statusMessage().toStdString() + ")";
        expect(fs::exists(target / "of-this-stick.txt") && fs::exists(target / "came-since.txt") && !fs::exists(target / "PIONEER"),
               what + ": not touched" + said);
        if (anotherStick) {
            expect(!askedAgain && page.errorMessage().contains(QStringLiteral("Another stick is where"))
                       && page.errorMessage().contains(QStringLiteral("The target was not touched.")),
                   what + ": said, with a way on" + said);
        } else {
            expect(askedAgain, what + ": asked again" + said);
            page.confirming();
            page.restore(pathToQString(target), true);
            wait([&page] { return !page.errorMessage().isEmpty() || !page.statusMessage().isEmpty(); });
            expect(page.errorMessage().isEmpty() && !fs::exists(target / "came-since.txt") && fs::exists(target / "PIONEER"),
                   what + ": confirmed with the new number, restored");
        }
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
}

// A restore that asks again (#631) asks about the stick that was confirmed
// first. Another one put there before the new count, or while the second
// question is open, gets nothing written, however often it is confirmed.
void askedAgainIsAboutTheStickConfirmedFirst()
{
    for (const bool beforeTheNewCount : {true, false}) {
        const std::string what =
            std::string("restore, another stick ") + (beforeTheNewCount ? "before the new count" : "while it is asked again");
        Fixture f;
        f.backUpA(f.archive);
        const fs::path target = f.root / "TARGET";
        writeFile(target / "of-this-stick.txt", "keep me");
        std::atomic<bool> exchanged = false;
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([&exchanged, target](const QString &root) {
            StickIdentity stick;
            if (seabass::gui::pathFromQString(root) == target) {
                stick.filesystemUuid = exchanged ? "uuid-O" : "uuid-T";
            }
            return stick;
        });
        seabass::gui::RestoreStickBackupController page;
        int asked = 0;
        bool pressed = false;
        QObject::connect(&page, &seabass::gui::RestoreStickBackupController::confirmAgain, &page, [&] { ++asked; });
        // The restore has ended and the new count has not begun.
        QObject::connect(&page, &seabass::gui::RestoreStickBackupController::busyChanged, &page, [&] {
            if (beforeTheNewCount && pressed && !page.busy()) {
                exchanged = true;
            }
        });
        const auto wait = [&page](const std::function<bool()> &done) {
            for (int i = 0; i < 3000 && (page.busy() || !done()); ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents);
                QThread::msleep(10);
            }
            assert(!page.busy() && done());
        };
        const auto restore = [&] {
            const int before = asked;
            page.confirming();
            page.restore(pathToQString(target), true);
            wait([&] { return asked > before || !page.errorMessage().isEmpty() || !page.statusMessage().isEmpty(); });
        };
        const auto said = [&page] {
            return " (" + page.errorMessage().toStdString() + " | " + page.statusMessage().toStdString() + ")";
        };
        page.setArchivePath(pathToQString(f.archive));
        page.analyze(pathToQString(target));
        wait([&page] { return !page.preview().isEmpty(); });
        writeFile(target / "came-since.txt", "keep me too");
        pressed = true;
        restore();
        pressed = false;
        const int questions = beforeTheNewCount ? 0 : 1;
        expect(asked == questions, what + ": asked again only about the first stick" + said());
        if (beforeTheNewCount) {
            expect(page.errorMessage().contains(QStringLiteral("Another stick is where")), what + ": said at once" + said());
        } else {
            exchanged = true;
            writeFile(target / "of-the-other.txt", "keep me as well");
        }
        for (const std::string time : {"confirmed", "confirmed once more"}) {
            restore();
            expect(asked == questions && page.errorMessage().contains(QStringLiteral("Another stick is where")),
                   what + ", " + time + ": refused" + said());
            expect(fs::exists(target / "of-this-stick.txt") && fs::exists(target / "came-since.txt")
                       && fs::exists(target / "of-the-other.txt") != beforeTheNewCount && !fs::exists(target / "PIONEER"),
                   what + ", " + time + ": nothing written, nothing removed");
        }

        // The first one is back, as it was counted.
        fs::remove(target / "of-the-other.txt");
        exchanged = false;
        restore();
        expect(page.errorMessage().isEmpty() && asked == questions && !fs::exists(target / "came-since.txt")
                   && fs::exists(target / "PIONEER"),
               what + ", the first one put back: restored" + said());
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
    }
}

// The same for a restore (#626): the drive that was previewed is looked at
// again before the first write and before the extras are removed.
void anotherTargetThanTheOneRestoredTo()
{
    enum class When { Never, BeforeTheFirstWrite, BeforeTheExtrasGo, NoNumber, KnownLater, GoneAtTheFirstLook, GoneBeforeTheExtrasGo };
    // Never first: only as an undisturbed restore writes and removes here
    // does "not touched" say anything.
    for (const When when : {When::Never, When::BeforeTheFirstWrite, When::BeforeTheExtrasGo, When::NoNumber, When::KnownLater,
                            When::GoneAtTheFirstLook, When::GoneBeforeTheExtrasGo}) {
        const std::string what = "restore, the target "
            + std::string(when == When::Never                 ? "left alone"
                          : when == When::BeforeTheFirstWrite ? "exchanged after Restore was pressed"
                          : when == When::BeforeTheExtrasGo   ? "exchanged while it is written"
                          : when == When::NoNumber            ? "without any number"
                          : when == When::GoneAtTheFirstLook  ? "gone after Restore was pressed"
                          : when == When::GoneBeforeTheExtrasGo ? "gone once it is written"
                                                              : "with a number that can only be read later");
        Fixture f;
        f.backUpA(f.archive);
        const fs::path target = f.root / "TARGET";
        const fs::path extra = target / "of-this-stick.txt";
        const fs::path library = target / "PIONEER" / "rekordbox" / "export.pdb";
        writeFile(extra, "keep me");
        const fs::path away = f.root / "AWAY";
        std::atomic<bool> pressed = false;
        seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting([&pressed, when, target, library, away](const QString &root) {
            char id = '-';
            // Pulled as the restore itself looks, on its own thread.
            const bool restoreAsks = pressed && QThread::currentThread() != QCoreApplication::instance()->thread();
            if (restoreAsks && fs::exists(target)
                && (when == When::GoneAtTheFirstLook || (when == When::GoneBeforeTheExtrasGo && fs::exists(library)))) {
                fs::rename(target, away);
            }
            if (seabass::gui::pathFromQString(root) == target && fs::exists(target)) {
                const bool other = (when == When::BeforeTheFirstWrite && pressed)
                    || (when == When::BeforeTheExtrasGo && fs::exists(library));
                const bool none = when == When::NoNumber || (when == When::KnownLater && !pressed);
                id = none ? '-' : other ? 'O' : 'T';
            }
            StickIdentity stick;
            stick.filesystemUuid = id == '-' ? std::string() : std::string("uuid-") + id;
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
        pressed = true;
        page.restore(pathToQString(target), true);
        wait([&page] { return !page.errorMessage().isEmpty() || !page.statusMessage().isEmpty(); });
        const QString why = page.errorMessage();
        const std::string said = " (" + why.toStdString() + " | " + page.statusMessage().toStdString() + ")";
        if (when == When::Never || when == When::NoNumber) {
            expect(why.isEmpty() && fs::exists(library) && !fs::exists(extra), what + ": restored, and the extra is gone" + said);
        } else if (when == When::GoneAtTheFirstLook || when == When::GoneBeforeTheExtrasGo) {
            expect(!fs::exists(target) && fs::exists(away / "of-this-stick.txt")
                       && fs::exists(away / "PIONEER") == (when == When::GoneBeforeTheExtrasGo),
                   what + ": nothing is written or removed after that" + said);
            expect(page.result().value(QStringLiteral("extrasRemoved")).toInt() == 0, what + ": and none counted as removed");
            expect(why.contains(QStringLiteral("Reconnect it and restore again")), what + ": said, with a way on" + said);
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
    enum class When { AnotherIsSilent, TargetIsSilent, Cancelled, Closed };
    struct Drives
    {
        std::atomic<bool> silent{false};
        std::atomic<int> hanging{0};
        std::atomic<int> asked{0};
    };
    for (const bool restores : {false, true}) {
        for (const When when : {When::AnotherIsSilent, When::TargetIsSilent, When::Cancelled, When::Closed}) {
            const std::string what = std::string(restores ? "restore, " : "clone, ")
                + (when == When::AnotherIsSilent  ? "another drive does not answer"
                   : when == When::TargetIsSilent ? "the target does not answer"
                   : when == When::Cancelled      ? "the target does not answer, Cancel"
                                                  : "the target does not answer, the page is closed");
            Fixture f;
            f.backUpA(f.archive);
            const fs::path target = f.root / "TARGET";
            const fs::path library = target / "PIONEER" / "rekordbox" / "export.pdb";
            const fs::path extra = target / "of-this-stick.txt";
            writeFile(extra, "keep me");
            // Outlives the looks that were left behind.
            const auto drives = std::make_shared<Drives>();
            const std::string silentAt = when == When::AnotherIsSilent ? "/seabass-another-drive" : seabass::pathToUtf8(target);
            // The system is asked, not the fixture's stand-in for it.
            seabass::gui::EditSessionRegistry::setStickIdentityProbeForTesting({});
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
            setStandInDriveAskedForTesting([drives, silentAt](const std::string &mountPoint) {
                ++drives->asked;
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
                const auto limit = std::chrono::steady_clock::now() + seabass::tests::HangLimit;
                while (!done() && std::chrono::steady_clock::now() < limit) {
                    QCoreApplication::processEvents(QEventLoop::AllEvents);
                    QThread::msleep(10);
                }
                expect(done(), what + ": it ends");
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
            // As long as the test may take, where the limit has no part in it.
            driveAnswersWithinMs = when == When::TargetIsSilent ? 1000 : seabass::tests::HangLimitMs;
            drives->asked = 0;
            drives->silent = true;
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
            setStandInDriveAskedForTesting({});
            setStandInSticksForTesting({});
            seabass::gui::CloneStickController::setStickReaderForTesting({});
        }
    }
}

}  // namespace

int main(int argc, char **argv)
{
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path sandbox = seabass::testing::scratchRoot() / "stick_backup_swapped_test_home";
    std::error_code ec;
    fs::remove_all(sandbox, ec);
    seabass::testing::sandboxSeabassHome(sandbox / "home");
    seabass::testing::sandboxSettings(sandbox / "config");
    QCoreApplication app(argc, argv);
    stickWaitForTesting = [] {};

    exchangedForOneWithTheSameName();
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
    aDriveThatDoesNotAnswer();

    fs::remove_all(sandbox, ec);
    assert(failures == 0);
    std::cout << "stick_backup_swapped_test: ok\n";
    return failures == 0 ? 0 : 1;
}
