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

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/manage_stick_backups.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "gui/clone_stick_controller.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_backup_controller.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros.
#include "folder_link.hpp"
#include "wait_until.hpp"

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
    assert(seabass::tests::waitUntil([&] { return previews > before && !controller.previewing() && !controller.busy(); })
           && "the controller settles");
}

// A scan for DJ software that finds none and cancels the run asking on its
// second whole scan: the first is the run's own refusal check, before it
// looks for the backup; the second is the probe before the run's first
// file, inside the run. A run asks before its first file, so it stops
// there, its decision pending. Every whole scan asks about "rekordbox"
// first, so that name is what counts the scans.
StickBackupController *cancelledByScan = nullptr;
int scanCount = 0;
bool cancellingScan(const std::string &name)
{
    if (name == "rekordbox" && ++scanCount == 2) {
        cancelledByScan->cancel();
    }
    return false;
}

// Write-protected the way the release rig keeps its references, or not.
// All three in one call: MSVC marks a file read-only only when a single
// call takes every write permission away.
void protect(const fs::path &path, bool on)
{
    const fs::perms allWrite = fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write;
    fs::permissions(path, on ? allWrite : fs::perms::owner_write, on ? fs::perm_options::remove : fs::perm_options::add);
}

bool endsWith(const QString &path, const char *fileName)
{
    return path.endsWith(QLatin1Char('/') + QString::fromUtf8(fileName));
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::testing::everyScratchFolderIsAStick();  // the fake sticks are bare scratch folders
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "stick_backup_name_test";
    // On such a disk each case with a link leaves the link out and says so.
    const bool noLinks = seabass::testing::diskHoldsNoLinks(scratch.parent_path());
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
    const fs::path thirdKept = scratch / "THIRD as made.zip";
    fs::copy_file(third, thirdKept);

    // A volume with an identifier of its own: the library here cannot be
    // read, so without one every run would be beside the last (#243,
    // stick_backup_same_library_test).
    auto hardware = seabass::infrastructure::system::readStickHardwareInfo(seabass::pathToUtf8(stick), "MYSTICK");
    hardware.stickIdentifier = "ABCD-1234";
    hardware.legacyStickIdentifier = "MYSTICK-1000";
    StickBackupController::setStickReaderForTesting([hardware](const QString &) { return hardware; });
    seabass::gui::CloneStickController::setStickReaderForTesting([hardware](const QString &) { return hardware; });

    StickBackupController controller;
    int previews = 0;
    QObject::connect(&controller, &StickBackupController::previewChanged, [&previews] { ++previews; });

    controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(),
                         pathToQString(backups));
    settle(controller, previews);
    assert(endsWith(controller.archivePath(), "MYSTICK.zip"));
    assert(!controller.lastBackup().value("exists").toBool());

    // ---- the first backup, under the default name ----
    // Beside a recording being saved as FLAC, which holds the stick shared
    // (#231), in both orders: the backup starts while one is saved, and
    // one starts while the backup runs. A cancelled one is discarded or
    // kept beside it too. Deleting the backup is refused.
    using Hold = seabass::gui::DirectWriteHold;
    const QString libraryId = seabass::gui::EditSessionRegistry::instance()->libraryIdForPath(pathToQString(stick));
    assert(!libraryId.isEmpty());
    Hold flac;
    assert(!flac.acquire({libraryId}, QString(), {}, {}, {}, Hold::Kind::Shared).has_value());
    for (const bool keep : {false, true}) {
        const auto ended = [&] {
            return seabass::tests::waitUntil([&] { return !(controller.busy() || controller.previewing()); });
        };
        cancelledByScan = &controller;
        scanCount = 0;
        seabass::infrastructure::system::setProcessScanForTesting(&cancellingScan);
        controller.backUp();
        assert(ended());
        seabass::tests::assumeNothingElseRunning();
        assert(controller.pendingCancelDecision() && "cancelled, to be kept or discarded");
        keep ? controller.keepPartial() : controller.discardPartial();
        assert(ended());
        assert(!controller.pendingCancelDecision() && "decided while a recording is saved as FLAC");
    }
    controller.backUp();
    assert(controller.busy() && "a backup starts while a recording is saved as FLAC");
    flac.release();
    assert(!flac.acquire({libraryId}, QString(), {}, {}, {}, Hold::Kind::Shared).has_value()
           && "and a recording is saved while the backup runs");
    Hold format;
    assert(format.acquire({libraryId}, QString()).has_value() && "a format is not let in");
    settle(controller, previews);
    const fs::path a = backups / "MYSTICK.zip";
    assert(fs::exists(a));
    controller.deleteBackup(pathToQString(a), StickBackupController::stampOf(pathToQString(a)));
    assert(!controller.busy() && fs::exists(a) && "deleting it waits for the recording");
    flac.release();
    assert(controller.lastBackup().value("exists").toBool());
    // An update that replaces a file leaves the old copy behind as dead
    // space, so the page offers Compact for MYSTICK.zip.
    writeFile(stick / "Contents" / "a.mp3", std::string(20'000, 'c'));
    controller.backUp();
    settle(controller, previews);
    assert(controller.deadSpace().value("deadBytes").toLongLong() > 0 && "Compact is offered");
    QByteArray aSha = sha(a);
    assert(!aSha.isEmpty());
    std::cout << "ok: the first backup is MYSTICK.zip, with dead space after an update\n";

    // ---- a new name: nothing moves, the next run is a new full backup ----
    const int previewsBeforeRename = previews;
    controller.setBackupName(QStringLiteral("B"));
    assert(previews > previewsBeforeRename && "the page is told at once that what it showed is gone");
    // Straight away as well as after the preview: a move and a move back
    // by the preview that follows would leave the end state looking fine.
    assert(fs::exists(a) && "typing a name must not move the stick's backup");
    // And straight away, before the preview of B.zip is back: nothing the
    // page shows is MYSTICK.zip's any more. No dead space, so no Compact,
    // and no backup under the new name. A Compact pressed anyway is
    // refused for B.zip, never run on it or on MYSTICK.zip.
    assert(controller.previewing() && "the check is made before the preview lands");
    assert(controller.deadSpace().value("deadBytes").toLongLong() == 0
           && "Compact is not offered for a name with no backup");
    assert(!controller.lastBackup().value("exists").toBool() && "no backup under the new name yet");
    assert(controller.sinceLastBackup().isEmpty() && "nor MYSTICK.zip's bytes to read, time or free space");
    {
        const QVariantMap pre = controller.compactionPreflight();
        assert(pre.value("refused").toString()
               == QStringLiteral("There is no backup under this name yet, so there is nothing to compact. "
                                 "Back Up Now makes one."));
        assert(pre.value("error").toString().isEmpty());
        assert(controller.errorMessage() == pre.value("refused").toString());
    }
    settle(controller, previews);
    assert(controller.deadSpace().value("deadBytes").toLongLong() == 0 && "nor once the preview is back");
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

    // ---- the page opened again on another folder: nothing of MYSTICK.zip stays ----
    // configure() points the page at another archive the same way a typed
    // name does, and before that folder's preview is back the page knows
    // nothing about it: no dead space to compact, no backup, no estimate.
    assert(controller.deadSpace().value("deadBytes").toLongLong() > 0 && "MYSTICK.zip still has dead space");
    {
        const fs::path emptyFolder = scratch / "Empty Backups";
        fs::create_directories(emptyFolder);
        controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(),
                             pathToQString(emptyFolder));
        assert(controller.previewing() && "the check is made before the preview lands");
        assert(controller.deadSpace().value("deadBytes").toLongLong() == 0
               && "Compact is not offered for another folder's archive");
        assert(!controller.lastBackup().value("exists").toBool());
        assert(controller.sinceLastBackup().isEmpty());
        assert(!controller.compactionPreflight().value("refused").toString().isEmpty());
        settle(controller, previews);
        assert(controller.deadSpace().value("deadBytes").toLongLong() == 0);
        assert(fs::is_empty(emptyFolder) && "nothing is written there");
        controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(),
                             pathToQString(backups));
        settle(controller, previews);
        assert(endsWith(controller.archivePath(), "MYSTICK.zip") && controller.lastBackup().value("exists").toBool());
        assert(sha(a) == aSha && sha(b) == bSha);
    }
    std::cout << "ok: the page opened on another folder shows nothing of MYSTICK.zip\n";

    // ---- MYSTICK.zip swapped for another stick's under the page ----
    // The preview finds another stick's backup at MYSTICK.zip and steps to
    // the next free name, then takes B.zip, this stick's own, by its
    // identifier. At that step what the page showed was the old
    // MYSTICK.zip's: it must be gone before the page shows the new name.
    // Then B.zip, taken that way, is swapped too: the page goes back to the
    // plain name, and forgets B.zip at that step the same way.
    assert(controller.deadSpace().value("deadBytes").toLongLong() > 0 && "MYSTICK.zip has dead space again");
    {
        const auto swapAndWatch = [&](const fs::path &archive, const char *stepTo) {
            const fs::path kept = scratch / "swapped kept.zip";
            fs::rename(archive, kept);
            fs::copy_file(third, archive);
            qlonglong deadAtStep = -1;
            bool backupAtStep = true;
            const auto watch = QObject::connect(&controller, &StickBackupController::configuredChanged, [&] {
                if (deadAtStep < 0 && endsWith(controller.archivePath(), stepTo)) {
                    deadAtStep = controller.deadSpace().value("deadBytes").toLongLong();
                    backupAtStep = controller.lastBackup().value("exists").toBool();
                }
            });
            controller.refresh();
            settle(controller, previews);
            QObject::disconnect(watch);
            assert(deadAtStep >= 0 && "stepped past the other stick's backup");
            assert(deadAtStep == 0 && !backupAtStep && "nothing of the swapped backup is shown at the step");
            fs::remove(archive);
            fs::rename(kept, archive);
        };
        swapAndWatch(a, "MYSTICK (2).zip");
        assert(!fs::exists(backups / "MYSTICK (2).zip"));
        assert(endsWith(controller.archivePath(), "B.zip") && controller.lastBackup().value("exists").toBool()
               && "this stick's own B.zip is taken");
        swapAndWatch(b, "MYSTICK.zip");
        controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(),
                             pathToQString(backups));
        settle(controller, previews);
        assert(endsWith(controller.archivePath(), "MYSTICK.zip") && controller.lastBackup().value("exists").toBool());
        assert(sha(a) == aSha && sha(b) == bSha && sha(third) == thirdSha);
    }
    std::cout << "ok: a step past another stick's backup shows nothing of the one before\n";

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

        // Whose it is is asked with its lock held, not before: something
        // that writes it right now would make the answer an old one.
        {
            seabass::infrastructure::backup::StickWriteLock writer(
                seabass::infrastructure::stick_backup::journal::lockPathFor(third));
            controller.replaceCollidingBackup();
            assert(sha(third) == secondSha);
            assert(controller.errorMessage().contains(QStringLiteral("Something is writing to THIRD.zip right now")));
        }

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
    controller.deleteBackup(pathToQString(a), StickBackupController::stampOf(pathToQString(a)));
    settle(controller, previews);
    assert(controller.errorMessage().startsWith(QStringLiteral("This backup is write-protected, so it is not deleted.")));
    assert(sha(a) == aSha);
    std::cout << "ok: nor is it deleted from this page\n";
    // Gone by itself: the journal it left goes.
    protect(a, false);
    fs::rename(a, scratch / "a kept.zip");
    writeFile(BackupStick::journalPathFor(a), "left behind");
    controller.deleteBackup(pathToQString(a), StickBackupController::stampOf(pathToQString(a)));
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
        if (noLinks) {
            std::cout << "a link in the place of a backup to replace: NOT CHECKED here, this disk holds no links\n";
        }
        for (const bool refuseFileLink : {false, true}) {
            if (noLinks) {
                break;
            }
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
        struct Beside
        {
            const char *what;
            std::string identifier;
        };
        const Beside others[] = {
            {"this stick's", hardware.stickIdentifier},
            {"the same label, no identifier", ""},
            {"the legacy identifier", hardware.legacyStickIdentifier},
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
            assert(seabass::tests::waitUntil([&] { return !clone.busy(); }) && "the clone ends");
        };
        enum class Usual { WriteProtected, Link, DeadLink };
        for (const Usual kind : {Usual::WriteProtected, Usual::Link, Usual::DeadLink}) {
            if (noLinks && kind != Usual::WriteProtected) {
                std::cout << (kind == Usual::Link ? "a link" : "a dead link")
                          << " as the usual backup: NOT CHECKED here, this disk holds no links\n";
                continue;
            }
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

    // ---- a name typed and Back Up Now at once, its preview not back yet (#536) ----
    {
        const fs::path dir = scratch / "Typed and clicked";
        controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(dir));
        settle(controller, previews);
        controller.backUp();
        settle(controller, previews);
        const QByteArray oldSha = sha(dir / "MYSTICK.zip");
        assert(!oldSha.isEmpty());
        // Something an update of the old one would take over.
        writeFile(stick / "Contents" / "later.mp3", std::string(15'000, 'l'));
        controller.setBackupName(QStringLiteral("NEW"));
        assert(controller.previewing());
        controller.backUp();
        assert(controller.busy());
        settle(controller, previews);
        assert(fs::exists(dir / "NEW.zip") && endsWith(controller.archivePath(), "NEW.zip"));
        assert(sha(dir / "MYSTICK.zip") == oldSha && "the old backup is byte for byte what it was");
        assert(controller.errorMessage().isEmpty());
        assert(controller.lastBackup().value("name").toString() == QStringLiteral("NEW"));
        assert(controller.sinceLastBackup().value("added").toLongLong() == 0 && "the new one holds the whole stick");

        // Another stick's backup has that name: it stays as it is.
        fs::copy_file(thirdKept, dir / "THIRD.zip");
        const QByteArray newSha = sha(dir / "NEW.zip");
        controller.setBackupName(QStringLiteral("THIRD"));
        controller.backUp();
        settle(controller, previews);
        assert(sha(dir / "THIRD.zip") == thirdSha && sha(dir / "NEW.zip") == newSha && sha(dir / "MYSTICK.zip") == oldSha);
        fs::remove(stick / "Contents" / "later.mp3");
        fs::remove_all(dir, ec);
        std::cout << "ok: a name typed right before Back Up Now is the one that counts\n";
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
        if (noLinks) {
            std::cout << "rename: a link, and a dead link in the way: NOT CHECKED here, this disk holds no links\n";
        } else {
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
        }
        // The new name is taken by a dead link, or by a journal.
        for (const bool refuseFileLink : {false, true}) {
            if (noLinks) {
                break;
            }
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
        // Or by a list of damaged files that a kept first backup under that name left (#299).
        writeFile(seabass::infrastructure::stick_backup::journal::damagedListPathFor(b), "Contents/x.mp3\n");
        stays();
        fs::remove(seabass::infrastructure::stick_backup::journal::damagedListPathFor(b));
        // A folder where the journal would be: Linux and Windows alike
        // count it as something there, so the name is not taken over it.
        fs::create_directory(BackupStick::journalPathFor(b));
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

        // The drive does not confirm the new name (#576): renamed all the
        // same, and said once. One that has no such flush: nothing said.
        for (const std::errc answer : {std::errc::io_error, std::errc::invalid_argument, std::errc::operation_not_supported,
                                       std::errc::permission_denied}) {
            fs::rename(b, a);
            int asked = 0;
            int warned = 0;
            seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
                if (folder != seabass::pathToUtf8(backups)) {
                    return std::error_code();
                }
                ++asked;
                return std::make_error_code(answer);
            });
            const auto listening = QObject::connect(&controller, &StickBackupController::actionFeedback,
                                                    [&](const QString &message, bool isError) {
                                                        warned += isError && message.startsWith(QStringLiteral("The backup is in place")) ? 1 : 0;
                                                    });
            open();
            QObject::disconnect(listening);
            seabass::infrastructure::setDirectorySyncFailureForTests({});
            assert(endsWith(controller.archivePath(), "B.zip") && !fs::exists(a) && sha(b) == storedBSha && "renamed all the same");
            assert(asked > 0);
            assert(warned == (answer == std::errc::io_error ? 1 : 0));
        }
        std::cout << "ok: opening the page renames no write-protected or linked backup\n";
    }

    // ---- a compacted backup whose new name the drive does not confirm (#576) ----
    {
        const fs::path dir = scratch / "Unconfirmed";
        const fs::path changing = stick / "Contents" / "changing.mp3";
        StickBackupController page;
        int count = 0;
        QObject::connect(&page, &StickBackupController::previewChanged, [&count] { ++count; });
        writeFile(changing, std::string(200'000, 'a'));
        page.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(dir));
        settle(page, count);
        page.backUp();
        settle(page, count);
        // Its first copy stays in the backup until that is compacted.
        writeFile(changing, std::string(210'000, 'b'));
        page.refresh();
        settle(page, count);
        page.backUp();
        settle(page, count);
        QString said;
        bool saidAsError = false;
        QObject::connect(&page, &StickBackupController::actionFeedback, [&](const QString &message, bool isError) {
            said = message;
            saidAsError = isError;
        });
        seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
            return folder == seabass::pathToUtf8(dir) ? std::make_error_code(std::errc::io_error) : std::error_code();
        });
        // Seabass's own folder beside the backup, wherever ctest put it: the
        // same disk then, one that nobody ejects.
        const fs::path ownFolder = seabass::gui::pathFromQString(qEnvironmentVariable("SEABASS_HOME"));
        seabass::testing::detail::setPathEnv("SEABASS_HOME", dir);
        page.compact();
        settle(page, count);
        seabass::testing::detail::setPathEnv("SEABASS_HOME", ownFolder);
        seabass::infrastructure::setDirectorySyncFailureForTests({});
        assert(said.startsWith(QStringLiteral("Compacted: ")) && "compacted all the same");
        assert(saidAsError && said.contains(QStringLiteral("The backup is in place")));
        assert(said.contains(QStringLiteral("Restart the computer")) && !said.contains(QStringLiteral("Eject")));
        fs::remove(changing);
        fs::remove_all(dir, ec);
        std::cout << "ok: a compacted backup the drive does not confirm is said\n";
    }

    // ---- only a backup that is certainly this stick's is updated or renamed (#243) ----
    {
        const std::string mine = hardware.stickIdentifier;
        const std::string legacy = hardware.legacyStickIdentifier;
        const fs::path dir = scratch / "Certain";
        const fs::path usual = dir / "MYSTICK.zip";
        const fs::path moved = dir / "moved.zip";
        const fs::path named = dir / "GIG.zip";
        // `other` is the spare stick here: another library, the same label.
        const auto make = [&](const fs::path &root, const fs::path &archive, const std::string &identifier,
                              const std::string &name) {
            BackupStickOptions options;
            options.stickRoot = root;
            options.archivePath = archive;
            options.stickIdentifier = identifier;
            options.stickLabel = "MYSTICK";
            options.userName = name;
            assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
        };
        const auto identifierOf = [](const fs::path &archive) {
            return fs::exists(archive) ? RestoreStickBackup::describe(archive).stickIdentifier : std::string("no such backup");
        };
        const auto archives = [&] { return ManageStickBackups::list(dir, {}).size(); };
        // Every case runs, so a failure says which ones.
        int failures = 0;
        const auto expect = [&failures](bool ok, const std::string &what) {
            std::cout << (ok ? "ok: " : "FAILED: ") << what << "\n";
            failures += ok ? 0 : 1;
        };
        // A page of its own for each visit, as in the app.
        struct Visit
        {
            StickBackupController page;
            int previews = 0;
        };
        const auto visit = [&](bool wait = true) {
            auto v = std::make_unique<Visit>();
            QObject::connect(&v->page, &StickBackupController::previewChanged, [count = &v->previews] { ++*count; });
            v->page.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(dir));
            if (wait) {
                settle(v->page, v->previews);
            }
            return v;
        };
        const auto backUp = [](Visit &v) {
            v.page.backUp();
            settle(v.page, v.previews);
        };
        QString cloneMessage;
        QString cloneArchive;  // as the clone page shows it before the run
        const auto clone = [&] {
            const fs::path target = scratch / "CERTAIN TARGET";
            fs::remove_all(target, ec);
            fs::create_directories(target);
            seabass::gui::CloneStickController controller;
            const auto wait = [&controller] {
                assert(seabass::tests::waitUntil([&] { return !controller.busy(); }) && "the clone page is done");
            };
            controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(),
                                 pathToQString(target), QStringLiteral("TARGET"), pathToQString(dir));
            wait();
            cloneArchive = controller.archivePath();
            controller.start(false);
            wait();
            cloneMessage = controller.result().value("message").toString();
            return fs::exists(target / "Contents" / "a.mp3");
        };

        // This stick's own is called after its name, and flushed then: it may
        // be on a FAT drive (#542).
        {
            make(stick, usual, mine, "GIG");
            bool flushed = false;
            seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
                flushed = flushed || (seabass::pathFromUtf8(folder) == dir && fs::exists(named) && !fs::exists(usual));
                return std::error_code();
            });
            const auto v = visit();
            seabass::infrastructure::setDirectorySyncFailureForTests({});
            expect(fs::exists(named) && !fs::exists(usual), "this stick's own, the usual file name: renamed");
            expect(flushed, "and its folder flushed after it");
        }
        fs::remove_all(dir, ec);

        const std::vector<std::pair<std::string, std::string>> weak{{"no identifier", ""}, {"the old identifier", legacy}};
        for (const auto &[what, identifier] : weak) {
            make(other, moved, identifier, "GIG");
            const QByteArray movedSha = sha(moved);
            {
                const auto v = visit();
                expect(sha(moved) == movedSha && !fs::exists(named), what + ", another file name: not renamed");
                expect(endsWith(v->page.archivePath(), "MYSTICK.zip") && !v->page.lastBackup().value("exists").toBool()
                           && v->page.lastBackup().value("keptArchiveName").toString() == QStringLiteral("moved.zip")
                           && v->page.lastBackup().value("keptMayBeAnotherSticks").toBool(),
                       what + ", another file name: the page names it and starts a new one");
                backUp(*v);
                expect(sha(moved) == movedSha, what + ", another file name: not updated");
                expect(identifierOf(usual) == mine, what + ", another file name: this stick has its own backup");
            }
            expect(endsWith(visit()->page.archivePath(), "MYSTICK.zip") && archives() == 2,
                   what + ", another file name: the next visit finds the new one");
            fs::remove_all(dir, ec);

            make(other, moved, identifier, "GIG");
            const QByteArray beforeClone = sha(moved);
            expect(clone() && sha(moved) == beforeClone && identifierOf(usual) == mine,
                   what + ", another file name: a clone leaves it alone");
            fs::remove_all(dir, ec);

            // An old backup under the usual file name, with no stored library
            // fingerprint: the identifiers cannot vouch for it and the
            // library cannot either, so it may be another stick's. It is not
            // updated and not renamed; this stick gets "MYSTICK (2).zip".
            // (That the same collection IS updated is
            // backup_same_collection_test; the library here is not readable.)
            make(stick, usual, identifier, "GIG");
            writeFile(stick / "Contents" / "new.mp3", std::string(5'000, 'n'));
            {
                const QByteArray usualSha = sha(usual);
                const auto v = visit();
                expect(fs::exists(usual) && !fs::exists(named) && endsWith(v->page.archivePath(), "MYSTICK (2).zip"),
                       what + ", the usual file name: not renamed, a second backup is offered");
                backUp(*v);
                expect(sha(usual) == usualSha && identifierOf(dir / "MYSTICK (2).zip") == mine && archives() == 2,
                       what + ", the usual file name: not updated, this stick has its own");
            }
            fs::remove(stick / "Contents" / "new.mp3");
            fs::remove_all(dir, ec);

            // This stick's certain one beside a <label>.zip that may be
            // another's: that one is updated.
            make(other, usual, identifier, "MYSTICK");
            make(stick, named, mine, "GIG");
            writeFile(stick / "Contents" / "new.mp3", std::string(5'000, 'n'));
            {
                const QByteArray usualSha = sha(usual);
                const auto v = visit();
                expect(endsWith(v->page.archivePath(), "GIG.zip"), what + ", the usual file name: the certain one goes first");
                backUp(*v);
                expect(sha(usual) == usualSha && archives() == 2, what + ", the usual file name: not touched beside it");
            }
            fs::remove(stick / "Contents" / "new.mp3");
            fs::remove_all(dir, ec);

            // From "(2)" on, the name says nothing about the stick.
            make(other, usual, "uuid-SPARE", "MYSTICK");
            make(other, dir / "MYSTICK (2).zip", identifier, "MYSTICK");
            {
                const QByteArray secondSha = sha(dir / "MYSTICK (2).zip");
                const auto v = visit();
                expect(endsWith(v->page.archivePath(), "MYSTICK (3).zip")
                           && v->page.lastBackup().value("keptArchiveName").toString() == QStringLiteral("MYSTICK (2).zip"),
                       what + ", MYSTICK (2).zip: named, and a new one started");
                backUp(*v);
                expect(sha(dir / "MYSTICK (2).zip") == secondSha && identifierOf(dir / "MYSTICK (3).zip") == mine,
                       what + ", MYSTICK (2).zip: not updated");
                expect(endsWith(visit()->page.archivePath(), "MYSTICK (3).zip"), what + ", MYSTICK (2).zip: found next visit");
            }
            fs::remove_all(dir, ec);

            make(stick, usual, identifier, "GIG");
            writeFile(stick / "Contents" / "new.mp3", std::string(5'000, 'n'));
            visit();
            const QByteArray beforeSecondClone = sha(usual);
            clone();
            expect(archives() == 1 && sha(usual) == beforeSecondClone,
                   what + ", the usual file name: a clone leaves it alone, library not readable");
            fs::remove(stick / "Contents" / "new.mp3");
            fs::remove_all(dir, ec);
        }

        // A clone takes this stick's certain backup first as well, whatever
        // <label>.zip is.
        struct Beside
        {
            std::string what;
            bool exists;
            std::string identifier;
        };
        for (const Beside &beside : {Beside{"no identifier", true, ""}, Beside{"the old identifier", true, legacy},
                                     Beside{"another stick's", true, "uuid-SPARE"}, Beside{"missing", false, ""}}) {
            if (beside.exists) {
                make(other, usual, beside.identifier, "MYSTICK");
            }
            make(stick, named, mine, "GIG");
            writeFile(stick / "Contents" / "new.mp3", std::string(5'000, 'n'));
            const QByteArray usualSha = beside.exists ? sha(usual) : QByteArray();
            const QByteArray namedSha = sha(named);
            const std::string what = "a clone, MYSTICK.zip " + beside.what + ": ";
            expect(clone(), what + "done");
            expect(beside.exists ? sha(usual) == usualSha : !fs::exists(usual), what + "that file is not touched");
            expect(sha(named) != namedSha && identifierOf(named) == mine, what + "the certain one is updated");
            expect(endsWith(cloneArchive, "GIG.zip"), what + "the certain one is on the page");
            fs::remove(stick / "Contents" / "new.mp3");
            fs::remove_all(dir, ec);
        }

        // With the certain one write-protected, a free <label>.zip becomes a
        // new backup, and one that may be another stick's is still left alone.
        make(stick, named, mine, "GIG");
        const QByteArray protectedSha = sha(named);
        protect(named, true);
        expect(clone() && identifierOf(usual) == mine && sha(named) == protectedSha,
               "a clone, the certain one write-protected: a new backup beside it");
        fs::remove(usual);
        make(other, usual, "", "MYSTICK");
        {
            const QByteArray usualSha = sha(usual);
            expect(!clone() && sha(usual) == usualSha && sha(named) == protectedSha,
                   "a clone, the certain one write-protected, MYSTICK.zip no identifier: neither is touched");
        }
        protect(named, false);
        fs::remove_all(dir, ec);

        // Back Up Now looks for it as well: the page may not have finished
        // looking, or that may have failed, or the backup came since.
        for (const bool looked : {false, true}) {
            for (const Beside &beside : {Beside{"no identifier", true, ""}, Beside{"the old identifier", true, legacy},
                                         Beside{"another stick's", true, "uuid-SPARE"}, Beside{"missing", false, ""}}) {
                if (beside.exists) {
                    make(other, usual, beside.identifier, "MYSTICK");
                }
                const QByteArray usualSha = beside.exists ? sha(usual) : QByteArray();
                const auto early = looked ? visit() : nullptr;
                make(stick, named, mine, "GIG");
                const QByteArray namedSha = sha(named);
                writeFile(stick / "Contents" / "new.mp3", std::string(5'000, 'n'));
                const auto late = looked ? nullptr : visit(false);
                Visit &v = looked ? *early : *late;
                const std::string what = std::string(looked ? "a certain one since the page looked" : "started at once")
                    + ", MYSTICK.zip " + beside.what + ": ";
                backUp(v);
                expect(beside.exists ? sha(usual) == usualSha : !fs::exists(usual), what + "that file is not touched");
                expect(sha(named) != namedSha && RestoreStickBackup::describe(named).userName == "GIG",
                       what + "the certain one is updated, and keeps its name");
                expect(endsWith(v.page.archivePath(), "GIG.zip") && archives() == (beside.exists ? 2 : 1),
                       what + "the certain one is on the page, and no other is made");
                fs::remove(stick / "Contents" / "new.mp3");
                fs::remove_all(dir, ec);
            }
        }

        // Another stick with this name, and this stick's own beside it.
        make(other, dir / "another.zip", "uuid-SPARE", "another");
        make(other, dir / "before.zip", "", "before");
        const QByteArray anotherSha = sha(dir / "another.zip");
        const QByteArray beforeSha = sha(dir / "before.zip");
        make(stick, named, mine, "GIG");
        writeFile(stick / "Contents" / "new.mp3", std::string(5'000, 'n'));
        {
            const auto v = visit();
            expect(endsWith(v->page.archivePath(), "GIG.zip"), "this stick's identifier: found under any file name");
            backUp(*v);
            expect(v->page.sinceLastBackup().value("added").toLongLong() == 0 && archives() == 3
                       && sha(dir / "another.zip") == anotherSha && sha(dir / "before.zip") == beforeSha,
                   "this stick's identifier: updated, the same-named sticks' backups untouched");

            // Another backup has the file by the time of the next run.
            make(other, moved, "", "GIG");
            fs::rename(moved, named);
            const QByteArray swapped = sha(named);
            backUp(*v);
            expect(sha(named) == swapped, "found by its identifier, exchanged since: not updated");
            expect(v->page.errorMessage()
                       == QStringLiteral("GIG.zip may be the backup of another stick, so it was not updated. "
                                         "Press Back Up Now again to make a new one."),
                   "found by its identifier, exchanged since: said on the page");
            expect(endsWith(v->page.archivePath(), "MYSTICK.zip") && v->page.nameCollidedWith().isEmpty(),
                   "found by its identifier, exchanged since: the next run has a name of its own");
        }
        fs::remove(stick / "Contents" / "new.mp3");
        fs::remove_all(dir, ec);

        // Back Up Now before the page has finished looking at the stick.
        {
            const auto v = visit(false);
            backUp(*v);
            expect(identifierOf(usual) == mine, "started at once: the backup has this stick's identifier");
        }
        fs::remove_all(dir, ec);
        make(stick, usual, legacy, "MYSTICK");
        writeFile(stick / "Contents" / "new.mp3", std::string(5'000, 'n'));
        {
            // No stored fingerprint and no readable library here (#243): the
            // legacy identifier alone does not make it this stick's.
            const QByteArray legacySha = sha(usual);
            const auto v = visit(false);
            backUp(*v);
            expect(sha(usual) == legacySha && identifierOf(usual) == legacy && archives() == 1
                       && !v->page.errorMessage().isEmpty(),
                   "started at once: an old backup that only the legacy identifier names is not updated");
        }
        fs::remove(stick / "Contents" / "new.mp3");
        fs::remove_all(dir, ec);
        make(other, usual, "uuid-SPARE", "MYSTICK");
        {
            const QByteArray spareSha = sha(usual);
            const auto v = visit(false);
            backUp(*v);
            expect(sha(usual) == spareSha, "started at once: another stick's backup is not updated");
            expect(v->page.errorMessage()
                       == QStringLiteral("MYSTICK.zip is the backup of another stick (MYSTICK), so it was not updated. "
                                         "Press Back Up Now again to make a new one."),
                   "started at once: said on the page");
            expect(endsWith(v->page.archivePath(), "MYSTICK (2).zip"), "started at once: the next run has a name of its own");
        }
        // The way out a clone offers for that: the file makes way.
        fs::remove_all(dir, ec);
        make(other, usual, "uuid-SPARE", "MYSTICK");
        expect(!clone() && cloneMessage
                   == QStringLiteral("MYSTICK.zip is the backup of another stick (MYSTICK), so it was not updated. Give that "
                                     "file another name in the backup folder, then clone again. The target was not touched."),
               "a clone onto another stick's backup: refused, with what helps");
        fs::rename(usual, dir / "SPARE.zip");
        expect(clone() && identifierOf(usual) == mine, "a clone after that: done");

        // A backup without an identifier is this stick's only under this
        // stick's label (#330). On a case-insensitive backup folder,
        // "MYSTICK.zip" opens the "Mystick.zip" of a stick labelled
        // "Mystick"; kept here under MYSTICK.zip to show that on any folder.
        const auto keptBy = [&](const std::string &label) {
            fs::remove_all(dir, ec);
            BackupStickOptions options;
            options.stickRoot = other;
            options.archivePath = usual;
            options.stickLabel = label;
            options.userName = label;
            assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
        };
        keptBy("Mystick");
        {
            const QByteArray before = sha(usual);
            const auto v = visit();
            expect(endsWith(v->page.archivePath(), "MYSTICK (2).zip")
                       && v->page.nameCollidedWith() == QStringLiteral("Mystick"),
                   "no identifier, another label: the next name is taken");
            backUp(*v);
            expect(sha(usual) == before && identifierOf(dir / "MYSTICK (2).zip") == mine,
                   "no identifier, another label: not updated, this stick has its own backup");
        }
        // The same label, a stick WITHOUT an identifier of its own: the label
        // adds no refusal. Where the batch's rule (#243) takes an archive
        // without an identifier as this stick's (a later name, step 4), it is
        // still taken and updated; on the plain name it is not, as before.
        {
            // This stick's own files, taken without an identifier.
            fs::remove_all(dir, ec);
            BackupStickOptions first;
            first.stickRoot = stick;
            first.archivePath = usual;
            first.stickLabel = "MYSTICK";
            first.userName = "MYSTICK";
            assert(BackupStick::execute(first).status == BackupOutcomeStatus::Complete);
            BackupStickOptions options;
            options.stickRoot = stick;
            options.archivePath = usual;
            options.stickLabel = "MYSTICK";
            options.userName = "MYSTICK";
            options.laterName = true;
            const auto result = BackupStick::execute(options);
            expect(result.status == BackupOutcomeStatus::NothingToDo && archives() == 1 && identifierOf(usual).empty(),
                   "no identifier, this label, a stick without one, a later name: still this stick's, taken and nothing to add");
        }
        // The same label, a stick WITH its own identifier: the batch's rule
        // (#243) decides, not the label: an archive without an identifier is
        // not taken as this stick's, whatever its label says.
        {
            keptBy("MYSTICK");
            const auto v = visit();
            expect(endsWith(v->page.archivePath(), "MYSTICK (2).zip") && v->page.nameCollidedWith() == QStringLiteral("MYSTICK"),
                   "no identifier, this label, a stick with one (#243): the next name is taken");
        }
        fs::remove_all(dir, ec);
        StickBackupController::setStickReaderForTesting({});
        seabass::gui::CloneStickController::setStickReaderForTesting({});
        assert(failures == 0);
    }

    fs::remove_all(scratch, ec);
    std::cout << "stick_backup_name_test passed\n";
    return 0;
}
