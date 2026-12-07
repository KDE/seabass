// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// StickBackupController's Name field against real archives in scratch.
// A name chooses which archive the next run writes and never moves one:
// a new name starts a new full backup beside the old one, this stick's
// old name goes back to the old backup, and another stick's name is the
// collision it always was. Every archive is hashed before and after, so
// "nothing moved" is checked on the bytes, not on a path string.

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QThread>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/manage_stick_backups.hpp"
#include "gui/clone_stick_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_backup_controller.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros.
#include "folder_link.hpp"

using namespace seabass::application;
using seabass::gui::pathToQString;
using seabass::gui::StickBackupController;
namespace fs = std::filesystem;

namespace
{

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << content;
}

QByteArray sha(const fs::path &path)
{
    QFile file(pathToQString(path));
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex();
}

// Until the controller has settled: no preview running, no run going.
// A collision steps through names with a preview each, and only the last
// one emits previewChanged, so the count says the chain has ended.
void settle(StickBackupController &controller, int &previews)
{
    const int before = previews;
    for (int i = 0; i < 3000; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        QThread::msleep(10);
        if (previews > before && !controller.previewing() && !controller.busy()) {
            return;
        }
    }
    assert(false && "the controller never settled");
}

// Write-protected the way the release rig keeps its references, or not.
void protect(const fs::path &path, bool on)
{
    fs::permissions(path, fs::perms::owner_write, on ? fs::perm_options::remove : fs::perm_options::add);
    if (on) {
        fs::permissions(path, fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
    }
}

bool endsWith(const QString &path, const char *fileName)
{
    return path.endsWith(QLatin1Char('/') + QString::fromUtf8(fileName));
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "stick_backup_name_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path backups = scratch / "Backups";
    const fs::path stick = scratch / "MYSTICK";
    writeFile(stick / "Contents" / "a.mp3", std::string(20'000, 'a'));
    writeFile(stick / "Contents" / "b.mp3", std::string(30'000, 'b'));
    writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", std::string(4096, 'p'));

    // A third stick's backup, planted under the name THIRD.
    const fs::path other = scratch / "OTHER";
    writeFile(other / "Contents" / "z.mp3", std::string(10'000, 'z'));
    const fs::path third = backups / "THIRD.zip";
    {
        BackupStickOptions options;
        options.stickRoot = other;
        options.archivePath = third;
        options.stickIdentifier = "uuid-OTHER";
        options.stickLabel = "OTHER";
        options.userName = "THIRD";
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
    }
    const QByteArray thirdSha = sha(third);

    StickBackupController controller;
    int previews = 0;
    QObject::connect(&controller, &StickBackupController::previewChanged, [&previews] { ++previews; });

    controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(),
                         pathToQString(backups));
    settle(controller, previews);
    assert(endsWith(controller.archivePath(), "MYSTICK.zip"));
    assert(!controller.lastBackup().value("exists").toBool());

    // ---- the first backup, under the default name ----
    controller.backUp();
    settle(controller, previews);
    const fs::path a = backups / "MYSTICK.zip";
    assert(fs::exists(a));
    const QByteArray aSha = sha(a);
    assert(!aSha.isEmpty());
    assert(controller.lastBackup().value("exists").toBool());
    std::cout << "ok: the first backup is MYSTICK.zip\n";

    // ---- a new name: nothing moves, the next run is a new full backup ----
    controller.setBackupName(QStringLiteral("B"));
    // Straight away as well as after the preview: a move and a move back
    // by the preview that follows would leave the end state looking fine.
    assert(fs::exists(a) && "typing a name must not move the stick's backup");
    settle(controller, previews);
    assert(fs::exists(a));
    assert(sha(a) == aSha);
    assert(endsWith(controller.archivePath(), "B.zip"));
    assert(!fs::exists(backups / "B.zip") && "nothing is written before Back Up Now");
    {
        const QVariantMap last = controller.lastBackup();
        const QVariantMap since = controller.sinceLastBackup();
        assert(!last.value("exists").toBool());
        assert(last.value("keptArchiveName").toString() == QStringLiteral("MYSTICK.zip")
               && "the page names the backup that stays");
        assert(since.value("added").toLongLong() == since.value("entriesOnStick").toLongLong()
               && since.value("added").toLongLong() > 0 && "every file is to copy");
        assert(since.value("unchanged").toLongLong() == 0);
    }
    std::cout << "ok: a new name leaves MYSTICK.zip alone and previews a full backup\n";

    controller.backUp();
    settle(controller, previews);
    const fs::path b = backups / "B.zip";
    assert(fs::exists(b));
    assert(sha(a) == aSha && "the old backup is byte for byte what it was");
    assert(sha(third) == thirdSha);
    {
        int mine = 0;
        for (const ManagedStickBackup &backup : ManageStickBackups::list(backups, {})) {
            if (backup.description.stickLabel == "MYSTICK") {
                ++mine;
                const fs::path file = backup.description.archivePath.filename();
                assert((file == "MYSTICK.zip" && backup.description.userName == "MYSTICK")
                       || (file == "B.zip" && backup.description.userName == "B"));
            }
        }
        assert(mine == 2 && "Manage Backups lists both of this stick's backups");
    }
    const QByteArray bSha = sha(b);
    std::cout << "ok: Back Up Now wrote B.zip beside MYSTICK.zip, both listed\n";

    // ---- a name typed while a run writes: it takes effect when the run ends ----
    // The field is disabled while a run is in flight, but the rule lives in
    // the controller: the run writes the archive it started with (B.zip),
    // and the moment it ends the page targets the typed name, so the next
    // Back Up Now cannot update B.zip under the name C.
    controller.backUp();
    assert(controller.busy() && "the run is in flight");
    controller.setBackupName(QStringLiteral("C"));
    assert(endsWith(controller.archivePath(), "B.zip") && "the running update keeps its archive");
    settle(controller, previews);
    assert(endsWith(controller.archivePath(), "C.zip") && "the typed name took effect when the run ended");
    assert(!fs::exists(backups / "C.zip") && "and nothing was written under it yet");
    assert(fs::exists(b) && "B.zip is the one the run wrote");
    assert(sha(a) == aSha);
    {
        const QVariantMap last = controller.lastBackup();
        assert(!last.value("exists").toBool());
        assert(!last.value("keptArchiveName").toString().isEmpty() && "the page names a backup that stays");
    }
    std::cout << "ok: a name typed during a run targets a new backup once the run ends\n";

    // ---- the old name again: back to the old backup, as an update ----
    controller.setBackupName(QStringLiteral("MYSTICK"));
    settle(controller, previews);
    assert(endsWith(controller.archivePath(), "MYSTICK.zip"));
    {
        const QVariantMap last = controller.lastBackup();
        const QVariantMap since = controller.sinceLastBackup();
        assert(last.value("exists").toBool());
        assert(last.value("keptArchiveName").toString().isEmpty());
        assert(since.value("added").toLongLong() == 0 && since.value("changed").toLongLong() == 0
               && since.value("unchanged").toLongLong() > 0 && "an update, nothing to copy");
    }
    assert(sha(a) == aSha && sha(b) == bSha);
    std::cout << "ok: the old name targets MYSTICK.zip again and previews an update\n";

    // ---- another stick's name: the collision, and nothing moved ----
    controller.setBackupName(QStringLiteral("THIRD"));
    settle(controller, previews);
    assert(controller.nameCollidedWith() == QStringLiteral("OTHER"));
    assert(endsWith(controller.archivePath(), "THIRD (2).zip"));
    assert(!fs::exists(backups / "THIRD (2).zip"));
    assert(sha(third) == thirdSha && sha(a) == aSha && sha(b) == bSha);
    std::cout << "ok: another stick's name collides, every archive untouched\n";

    // ---- two other sticks under the name: "Replace it" deletes the one it names (#240) ----
    {
        const fs::path secondOther = backups / "THIRD (2).zip";
        BackupStickOptions options;
        options.stickRoot = other;
        options.archivePath = secondOther;
        options.stickIdentifier = "uuid-SECONDOTHER";
        options.stickLabel = "SECONDOTHER";
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
        const QByteArray secondSha = sha(secondOther);
        const fs::path kept = scratch / "THIRD kept.zip";
        fs::copy_file(third, kept);

        controller.setBackupName(QStringLiteral("MYSTICK"));
        settle(controller, previews);
        controller.setBackupName(QStringLiteral("THIRD"));
        settle(controller, previews);
        assert(endsWith(controller.archivePath(), "THIRD (3).zip"));
        assert(controller.nameCollidedWith() == QStringLiteral("OTHER") && "THIRD.zip's stick, not THIRD (2).zip's");

        // Another stick's backup has the file by now: not the one named.
        fs::copy_file(secondOther, third, fs::copy_options::overwrite_existing);
        controller.replaceCollidingBackup();
        assert(sha(third) == secondSha && "a backup the dialog did not name stays");
        assert(controller.errorMessage()
               == QStringLiteral("THIRD.zip is no longer the backup of OTHER, so it was not replaced."));

        // Nor one that cannot be read, which may still be the one named.
        writeFile(third, "not a zip");
        const QByteArray damagedSha = sha(third);
        controller.replaceCollidingBackup();
        assert(sha(third) == damagedSha);
        assert(controller.errorMessage() == QStringLiteral("THIRD.zip could not be read, so it was not replaced."));

        fs::copy_file(kept, third, fs::copy_options::overwrite_existing);
        controller.replaceCollidingBackup();
        assert(!fs::exists(third) && sha(secondOther) == secondSha);
        settle(controller, previews);
        assert(endsWith(controller.archivePath(), "THIRD.zip"));
        fs::remove(secondOther);
        fs::rename(kept, third);
        std::cout << "ok: Replace it deletes the backup it names, and no other\n";
    }

    // ---- a write-protected backup: said on the page, nothing written (#233) ----
    controller.setBackupName(QStringLiteral("MYSTICK"));
    settle(controller, previews);
    protect(a, true);
    controller.refresh();
    settle(controller, previews);
    {
        const QVariantMap last = controller.lastBackup();
        assert(last.value("exists").toBool() && last.value("error").toString().isEmpty());
        assert(last.value("updateRefusal").toString().startsWith(
            QStringLiteral("This backup is write-protected, so it is not updated.")));
        assert(last.value("compactRefusal").toString()
               == QStringLiteral("This backup is write-protected, so it is not compacted."));
        assert(last.value("deleteRefusal").toString().startsWith(
            QStringLiteral("This backup is write-protected, so it is not deleted.")));
        assert(controller.compactionPreflight().value("refused") == last.value("compactRefusal"));
    }
    controller.backUp();
    settle(controller, previews);
    assert(controller.errorMessage().startsWith(QStringLiteral("This backup is write-protected, so it is not updated.")));
    controller.compact();
    settle(controller, previews);
    assert(controller.errorMessage() == QStringLiteral("This backup is write-protected, so it is not compacted."));
    assert(sha(a) == aSha);
    std::cout << "ok: a write-protected backup is neither updated nor compacted, and the page says so\n";

    // The damaged-backup dialog's Delete goes by the same rule.
    controller.deleteBackup();
    settle(controller, previews);
    assert(controller.errorMessage().startsWith(QStringLiteral("This backup is write-protected, so it is not deleted.")));
    assert(sha(a) == aSha);
    std::cout << "ok: nor is it deleted from this page\n";
    // Gone by itself: the journal it left goes.
    protect(a, false);
    fs::rename(a, scratch / "a kept.zip");
    writeFile(BackupStick::journalPathFor(a), "left behind");
    controller.deleteBackup();
    settle(controller, previews);
    assert(!fs::exists(BackupStick::journalPathFor(a)));
    assert(controller.statusMessage().startsWith(QStringLiteral("The backup was already gone.")));
    fs::rename(scratch / "a kept.zip", a);

    protect(a, false);

    // ---- "Replace it...": the other stick's backup goes by the same rule ----
    {
        controller.setBackupName(QStringLiteral("THIRD"));
        settle(controller, previews);
        assert(controller.nameCollidedWith() == QStringLiteral("OTHER"));
        const fs::path lockFile = seabass::infrastructure::stick_backup::journal::lockPathFor(third);
        const fs::path journalFile = BackupStick::journalPathFor(third);
        fs::remove(lockFile);
        writeFile(journalFile, "a journal");
        const auto refused = [&](const char *why) {
            controller.replaceCollidingBackup();
            assert(controller.errorMessage().startsWith(QStringLiteral("THIRD.zip was not replaced. ")
                                                        + QString::fromUtf8(why)));
            assert(controller.nameCollidedWith() == QStringLiteral("OTHER")
                   && endsWith(controller.archivePath(), "THIRD (2).zip") && "this stick keeps its own name");
            assert(sha(journalFile) == QCryptographicHash::hash("a journal", QCryptographicHash::Sha256).toHex());
        };
        protect(third, true);
        refused("This backup is write-protected, so it is not deleted.");
        assert(sha(third) == thirdSha && !fs::exists(lockFile));
        protect(third, false);

        const fs::path elsewhere = scratch / "elsewhere";
        fs::create_directories(elsewhere);
        fs::rename(third, elsewhere / "THIRD.zip");
        for (const bool refuseFileLink : {false, true}) {
            const auto made =
                seabass::testing::linkFileOrFolder(elsewhere / "THIRD.zip", elsewhere, third, refuseFileLink);
            assert(made.error.empty());
            refused("This backup is a link to another file, so it is not deleted.");
            assert(seabass::infrastructure::isSymlinkOrJunction(third, ec) && "the link is still a link");
            assert(sha(elsewhere / "THIRD.zip") == thirdSha && !fs::exists(lockFile));
            if (made.kind == "file symlink") {
                fs::remove(third);
            } else {
                assert(seabass::testing::unlinkFolder(third).empty());
            }
        }
        fs::rename(elsewhere / "THIRD.zip", third);
        {
            seabass::infrastructure::backup::StickWriteLock writer(seabass::pathToUtf8(lockFile));
            refused("Something is writing to THIRD.zip right now");
            assert(sha(third) == thirdSha);
        }
        // Gone by itself: the journal it left goes, and the name is taken.
        fs::rename(third, elsewhere / "THIRD.zip");
        controller.replaceCollidingBackup();
        assert(!fs::exists(journalFile) && "an orphan journal would fail the next backup");
        settle(controller, previews);
        assert(endsWith(controller.archivePath(), "THIRD.zip"));
        fs::rename(elsewhere / "THIRD.zip", third);
        writeFile(journalFile, "a journal");
        controller.setBackupName(QStringLiteral("MYSTICK"));
        settle(controller, previews);
        controller.setBackupName(QStringLiteral("THIRD"));
        settle(controller, previews);
        assert(controller.nameCollidedWith() == QStringLiteral("OTHER"));

        controller.replaceCollidingBackup();
        assert(!fs::exists(third) && !fs::exists(journalFile) && "an ordinary one is replaced as before");
        settle(controller, previews);
        assert(endsWith(controller.archivePath(), "THIRD.zip") && controller.nameCollidedWith().isEmpty());
        std::cout << "ok: Replace it leaves a write-protected, linked or busy backup alone\n";
    }

    // ---- the usual backup refused: no other one is taken instead, here or for a clone ----
    {
        const auto hardware = seabass::infrastructure::system::readStickHardwareInfo(seabass::pathToUtf8(stick), "MYSTICK");
        struct Beside
        {
            const char *what;
            std::string identifier;
        };
        // Not every system has a legacy identifier for a scratch folder;
        // without one the third is only shaped like it.
        const Beside others[] = {
            {"this stick's", hardware.stickIdentifier},
            {"the same label, no identifier", ""},
            {"the legacy identifier",
             hardware.legacyStickIdentifier.empty() ? "MYSTICK-1000" : hardware.legacyStickIdentifier},
        };
        const fs::path dir = scratch / "Refused";
        const fs::path usual = dir / "MYSTICK.zip";
        const fs::path beside = dir / "BEFORE TOUR.zip";
        const fs::path real = scratch / "refused elsewhere" / "MYSTICK.zip";
        const fs::path target = scratch / "TARGET";
        const auto make = [&](const fs::path &archive, const std::string &identifier) {
            BackupStickOptions options;
            options.stickRoot = stick;
            options.archivePath = archive;
            options.stickIdentifier = identifier;
            options.stickLabel = "MYSTICK";
            assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
        };
        const auto open = [&] {
            controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(dir));
            settle(controller, previews);
        };
        const auto cloned = [](seabass::gui::CloneStickController &clone) {
            for (int i = 0; i < 3000 && clone.busy(); ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents);
                QThread::msleep(10);
            }
            assert(!clone.busy());
        };
        enum class Usual { WriteProtected, Link, DeadLink };
        for (const Usual kind : {Usual::WriteProtected, Usual::Link, Usual::DeadLink}) {
            for (const Beside &other : others) {
                fs::remove_all(target, ec);
                fs::create_directories(target);
                make(beside, other.identifier);
                std::string linkKind;
                if (kind == Usual::WriteProtected) {
                    make(usual, hardware.stickIdentifier);
                    protect(usual, true);
                } else {
                    make(real, hardware.stickIdentifier);
                    const auto made = seabass::testing::linkFileOrFolder(real, real.parent_path(), usual);
                    assert(made.error.empty());
                    linkKind = made.kind;
                    if (kind == Usual::DeadLink) {
                        fs::rename(real.parent_path(), scratch / "moved away");
                    }
                }
                const QByteArray usualSha = sha(usual);
                const QByteArray besideSha = sha(beside);
                const QString opening = kind == Usual::WriteProtected
                    ? QStringLiteral("This backup is write-protected, so it is not updated.")
                    : QStringLiteral("This backup is a link to another file, so it is not updated.");
                const auto untouched = [&] { return sha(usual) == usualSha && sha(beside) == besideSha; };

                open();
                assert(endsWith(controller.archivePath(), "MYSTICK.zip") && "no other backup is chosen");
                controller.backUp();
                settle(controller, previews);
                assert(controller.errorMessage().startsWith(opening));
                assert(endsWith(controller.archivePath(), "MYSTICK.zip") && untouched());

                seabass::gui::CloneStickController clone;
                clone.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(),
                                pathToQString(target), QStringLiteral("TARGET"), pathToQString(dir));
                cloned(clone);
                assert(endsWith(clone.archivePath(), "MYSTICK.zip") && !clone.preview().value("ready").toBool());
                assert(clone.preview().value("error").toString().startsWith(opening));
                assert(!clone.preview().value("error").toString().contains(QStringLiteral("another name")));
                clone.start(false);
                cloned(clone);
                assert(clone.result().value("message").toString().startsWith(opening));
                assert(endsWith(clone.archivePath(), "MYSTICK.zip") && untouched() && fs::is_empty(target));

                // What the refusal offers: a name typed for this backup.
                // The next visit starts with the refused one again.
                controller.setBackupName(QStringLiteral("NEW"));
                settle(controller, previews);
                controller.backUp();
                settle(controller, previews);
                assert(fs::exists(dir / "NEW.zip") && untouched());
                open();
                assert(endsWith(controller.archivePath(), "MYSTICK.zip") && untouched());

                if (kind == Usual::WriteProtected) {
                    protect(usual, false);
                } else if (linkKind == "file symlink") {
                    fs::remove(usual);
                } else {
                    assert(seabass::testing::unlinkFolder(usual).empty());
                }
                fs::remove_all(dir, ec);
                fs::remove_all(real.parent_path(), ec);
                fs::remove_all(scratch / "moved away", ec);
                std::cout << "ok: refused, and not exchanged for the one beside it (" << other.what << ")\n";
            }
        }
    }

    // ---- an archive not yet called after its stored name: moved, unless it is refused ----
    {
        // B.zip, under the stick's label as older versions wrote it.
        const QByteArray storedBSha = sha(b);
        const fs::path elsewhere = scratch / "renamed elsewhere";
        fs::create_directories(elsewhere);
        fs::remove(a);
        fs::rename(b, a);
        const auto open = [&] {
            controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(),
                                 pathToQString(backups));
            settle(controller, previews);
        };
        const auto stays = [&] {
            open();
            assert(endsWith(controller.archivePath(), "MYSTICK.zip"));
            assert(sha(a) == storedBSha && !fs::exists(b) && "opening the page renamed it");
        };
        protect(a, true);
        stays();
        protect(a, false);
        archiveCheckErrorForTesting = [](const fs::path &, ArchiveCheck) {
            return std::make_error_code(std::errc::io_error);
        };
        stays();
        archiveCheckErrorForTesting = nullptr;
        fs::rename(a, elsewhere / "REAL.zip");
        const auto made = seabass::testing::linkFileOrFolder(elsewhere / "REAL.zip", elsewhere, a);
        assert(made.error.empty());
        std::cout << "rename: made a " << made.kind << "\n";
        open();
        assert(seabass::infrastructure::isSymlinkOrJunction(a, ec) && !fs::exists(b) && "the link keeps its name");
        assert(sha(elsewhere / "REAL.zip") == storedBSha);
        if (made.kind == "file symlink") {
            fs::remove(a);
        } else {
            assert(seabass::testing::unlinkFolder(a).empty());
        }
        fs::rename(elsewhere / "REAL.zip", a);
        // The new name is taken by a dead link, or by a journal.
        for (const bool refuseFileLink : {false, true}) {
            const auto dead = seabass::testing::linkFileOrFolder(scratch / "nowhere.zip", scratch / "nowhere", b, refuseFileLink);
            assert(dead.error.empty());
            stays();
            assert(seabass::infrastructure::isSymlinkOrJunction(b, ec) && "the dead link is still there");
            if (dead.kind == "file symlink") {
                fs::remove(b);
            } else {
                assert(seabass::testing::unlinkFolder(b).empty());
            }
        }
        writeFile(BackupStick::journalPathFor(b), "another archive's");
        stays();
        fs::remove(BackupStick::journalPathFor(b));
#if !defined(_WIN32)
        // A journal the system cannot look at: a link to itself.
        fs::create_symlink(BackupStick::journalPathFor(b), BackupStick::journalPathFor(b));
        stays();
        fs::remove(BackupStick::journalPathFor(b));
#endif
        open();
        assert(endsWith(controller.archivePath(), "B.zip") && !fs::exists(a) && sha(b) == storedBSha
               && "an ordinary one is called after its name, as before");
        std::cout << "ok: opening the page renames no write-protected or linked backup\n";
    }

    fs::remove_all(scratch, ec);
    std::cout << "stick_backup_name_test passed\n";
    return 0;
}
