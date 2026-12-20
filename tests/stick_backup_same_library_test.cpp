// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #243 through the Full Stick Backup and Clone pages, with a stick whose
// library can be read and the identifiers as the app passes them: without a
// volume's own it is label and size, never nothing.

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/manage_stick_backups.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "domain/library_fingerprint.hpp"
#include "gui/clone_stick_controller.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/library_fingerprint_reader.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_backup_controller.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::application;
using seabass::gui::CloneStickController;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::pathToQString;
using seabass::gui::StickBackupController;
namespace fs = std::filesystem;

namespace
{

const std::string Fallback = "MYSTICK-1000";
const std::string Uuid = "ABCD-1234";

void writeFile(const fs::path &path, const std::string &content)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << content;
}

QByteArray sha(const fs::path &path)
{
    QFile file(pathToQString(path));
    return file.open(QIODevice::ReadOnly) ? QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256) : QByteArray();
}

template<typename Done>
void waitFor(Done done)
{
    for (int i = 0; i < 6000; ++i) {
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        if (done()) {
            return;
        }
        QThread::msleep(10);
    }
    assert(false && "the controller never settled");
}

// The page, as one visit to it.
struct Visit
{
    StickBackupController page;
    int previews = 0;

    Visit(const fs::path &stick, const fs::path &dir)
    {
        QObject::connect(&page, &StickBackupController::previewChanged, [this] { ++previews; });
        page.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(dir));
        settle(0);
    }
    void settle(int before)
    {
        waitFor([&] { return previews > before && !page.previewing() && !page.busy(); });
    }
    void backUp()
    {
        const int before = previews;
        page.backUp();
        settle(before);
    }
    QString file() const { return page.archivePath().section(QLatin1Char('/'), -1); }
};

// What the pages read off the stick.
void identifiers(const std::string &identifier, const std::string &legacy)
{
    seabass::infrastructure::system::StickHardwareInfo info;
    info.stickIdentifier = identifier;
    info.legacyStickIdentifier = legacy;
    StickBackupController::setStickReaderForTesting([info](const QString &) { return info; });
    CloneStickController::setStickReaderForTesting([info](const QString &) { return info; });
}

std::string anotherCollection()
{
    std::vector<seabass::domain::Track> tracks;
    for (int i = 0; i < 60; ++i) {
        seabass::domain::Track track;
        track.title = "Another " + std::to_string(i);
        track.artist = "Artist";
        track.durationSeconds = 200.0 + i;
        tracks.push_back(track);
    }
    return seabass::domain::fingerprintLibrary(tracks).serialize();
}

// A DJ software scan that cancels the armed run's token: the run's own
// refusal check is the first scan it makes, before it looks for the
// backup under another name. File scope because the hook must be a plain
// function pointer.
StickBackupController *pageToCancelOnScan = nullptr;
CloneStickController *cloneToCancelOnScan = nullptr;
bool cancelOnScanArmed = false;
bool cancellingScan(const std::string &)
{
    if (cancelOnScanArmed) {
        if (pageToCancelOnScan) {
            pageToCancelOnScan->cancel();
        }
        if (cloneToCancelOnScan) {
            cloneToCancelOnScan->cancel();
        }
    }
    return false;
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::testing::everyScratchFolderIsAStick();  // the fake sticks are bare scratch folders
    assert(argc == 2);
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "stick_backup_same_library_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path stick = scratch / "MYSTICK";
    writeFile(stick / "Contents" / "a.mp3", std::string(20'000, 'a'));
    fs::copy(seabass::pathFromUtf8(argv[1]) / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    const fs::path other = scratch / "OTHER";
    writeFile(other / "Contents" / "z.mp3", std::string(10'000, 'z'));

    const auto read = seabass::gui::readLibraryFingerprint(pathToQString(stick / "PIONEER"), QString(),
                                                           seabass::gui::FingerprintPass::Cues);
    assert(read && read->trackCount >= 5 && "the stick's library is readable, or nothing here is tested");
    const std::string mine = read->serialize();

    const fs::path dir = scratch / "Backups";
    const fs::path usual = dir / "MYSTICK.zip";
    const fs::path named = dir / "GIG.zip";
    const fs::path second = dir / "MYSTICK (2).zip";
    const auto make = [](const fs::path &root, const fs::path &archive, const std::string &identifier,
                         const std::string &fingerprint, const std::string &name) {
        BackupStickOptions options;
        options.stickRoot = root;
        options.archivePath = archive;
        options.stickIdentifier = identifier;
        options.stickLabel = "MYSTICK";
        options.userName = name;
        options.readLibraryFingerprint = [fingerprint] { return fingerprint; };
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
    };
    const auto identifierOf = [](const fs::path &archive) {
        return fs::exists(archive) ? RestoreStickBackup::describe(archive).stickIdentifier : std::string("no such backup");
    };
    const auto archives = [&] { return ManageStickBackups::list(dir, {}).size(); };
    const auto fresh = [&] { fs::remove_all(dir); };
    int failures = 0;
    const auto expect = [&failures](bool ok, const std::string &what) {
        std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
        failures += ok ? 0 : 1;
    };
    struct Clone
    {
        QString archive;
        QString previewError;
        QString message;
        bool copied = false;
    };
    const auto clone = [&] {
        const fs::path target = scratch / "TARGET";
        fs::remove_all(target, ec);
        fs::create_directories(target);
        CloneStickController controller;
        const auto wait = [&] { waitFor([&] { return !controller.busy(); }); };
        controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(target),
                             QStringLiteral("TARGET"), pathToQString(dir));
        wait();
        Clone result;
        result.archive = controller.archivePath().section(QLatin1Char('/'), -1);
        result.previewError = controller.errorMessage() + controller.preview().value("error").toString();
        controller.start(false);
        wait();
        result.message = controller.result().value("message").toString();
        result.copied = fs::exists(target / "Contents" / "a.mp3");
        return result;
    };

    struct Stick
    {
        std::string what;
        std::string live;
        std::string legacy;
        std::string stored;
        std::string after;  // what the updated backup records
    };
    const std::vector<Stick> sticks{
        {"no identifier stored", Uuid, Fallback, "", Uuid},
        {"the old identifier stored", Uuid, Fallback, Fallback, Uuid},
        {"label and size both times", Fallback, "", Fallback, Fallback},
        {"label and size over a stored UUID", Fallback, "", Uuid, Uuid},
    };
    for (const Stick &s : sticks) {
        identifiers(s.live, s.legacy);
        // The same collection under the usual file name and under its own.
        for (const fs::path &archive : {usual, named}) {
            const std::string where = s.what + ", " + seabass::pathToUtf8(archive.filename()) + ", same collection: ";
            fresh();
            make(stick, archive, s.stored, mine, "GIG");
            writeFile(stick / "Contents" / "new.mp3", std::string(5'000, 'n'));
            {
                Visit v(stick, dir);
                v.backUp();
                expect(v.page.errorMessage().isEmpty() && archives() == 1
                           && v.page.sinceLastBackup().value("added").toLongLong() == 0,
                       where + "updated, no second one " + v.page.errorMessage().toStdString());
                expect(fs::exists(named) && v.file() == QStringLiteral("GIG.zip"), where + "it has the file name of its name");
                expect(identifierOf(named) == s.after, where + "records " + s.after);
            }
            fresh();
            make(stick, archive, s.stored, mine, "GIG");
            writeFile(stick / "Contents" / "newer.mp3", std::string(6'000, 'm'));
            const QByteArray before = sha(archive);
            const Clone c = clone();
            expect(c.copied && c.previewError.isEmpty() && archives() == 1 && fs::exists(archive) && sha(archive) != before
                       && identifierOf(archive) == s.after,
                   where + "a clone updates it " + c.previewError.toStdString() + c.message.toStdString());
            expect(c.archive == pathToQString(archive.filename()), where + "the clone page names it");
            fs::remove(stick / "Contents" / "new.mp3");
            fs::remove(stick / "Contents" / "newer.mp3");
        }

        // Another collection: untouched, a "(2)", and that one from then on.
        const std::string where = s.what + ", another collection: ";
        fresh();
        make(other, usual, s.stored, anotherCollection(), "MYSTICK");
        const QByteArray before = sha(usual);
        const Clone c = clone();
        expect(!c.copied && sha(usual) == before && archives() == 1, where + "a clone leaves it alone");
        expect(c.previewError.contains(QStringLiteral("MYSTICK.zip may be the backup of another stick"))
                   && c.previewError.contains(QStringLiteral("Give that file another name")),
               where + "the clone page says so before the run: " + c.previewError.toStdString());
        for (int run = 1; run <= 2; ++run) {
            Visit v(stick, dir);
            expect(v.file() == QStringLiteral("MYSTICK (2).zip"), where + "the page offers MYSTICK (2).zip");
            v.backUp();
            expect(sha(usual) == before && identifierOf(second) == s.live && archives() == 2,
                   where + "run " + std::to_string(run) + " goes there");
        }

        // A "(2)" of a third stick is not taken either.
        fresh();
        make(other, usual, s.stored, anotherCollection(), "MYSTICK");
        make(other, second, s.stored, anotherCollection(), "MYSTICK");
        const QByteArray secondBefore = sha(second);
        {
            Visit v(stick, dir);
            v.backUp();
            expect(sha(second) == secondBefore && archives() == 3, where + "MYSTICK (2).zip is not touched either");
        }
    }

    // "Replace it" does what it says: label and size are no proof that the
    // backup is this stick's own.
    identifiers(Fallback, "");
    fresh();
    make(other, usual, Fallback, anotherCollection(), "MYSTICK");
    {
        Visit v(stick, dir);
        expect(v.page.nameCollidedWith() == QStringLiteral("MYSTICK"),
               "Replace it: offered, " + v.page.nameCollidedWith().toStdString());
        const int previews = v.previews;
        v.page.replaceCollidingBackup();
        v.settle(previews);
        expect(v.page.errorMessage().isEmpty(), "Replace it: no refusal " + v.page.errorMessage().toStdString());
        if (!fs::exists(usual)) {
            v.backUp();
        }
        expect(archives() == 1 && v.file() == QStringLiteral("MYSTICK.zip")
                   && RestoreStickBackup::describe(usual).libraryFingerprint == mine,
               "Replace it: this stick's backup has the place");
    }

    // #243: a run cancelled while it reads the library to tell which of the
    // backups is this stick's (here: the one under its own name, with no
    // identifier stored) must stop before it goes on to start a new
    // "<label>.zip". The cache below cancels the run's own token inside its
    // library read, which is the read takeCertainArchive makes.
    const auto folderEntries = [&] {
        std::vector<std::string> names;
        for (const fs::directory_entry &entry : fs::directory_iterator(dir)) {
            names.push_back(seabass::pathToUtf8(entry.path().filename()));
        }
        std::sort(names.begin(), names.end());
        return names;
    };
    const auto cancellingCache = [&](std::atomic_bool &armed) {
        const auto realStage = LibraryCatalogCache::realStageForTesting();
        auto *cache = new LibraryCatalogCache(
            [&armed, realStage](LibraryCatalogCache::Detail stage, const std::string &format, const std::string &path,
                                std::vector<seabass::domain::Track> &tracks, LibraryCatalogCache::StageNotes &notes,
                                seabass::application::ProgressReporter &progress, seabass::application::CancellationToken cancel) {
                if (armed.load()) {
                    cancel.cancel();
                }
                realStage(stage, format, path, tracks, notes, progress, cancel);
            },
            LibraryCatalogCache::realMtimeForTesting());
        LibraryCatalogCache::setInstanceForTesting(cache);
        return cache;
    };
    const auto folderNames = [&] {
        std::string all;
        for (const std::string &n : folderEntries()) {
            all += n + " ";
        }
        return all;
    };
    identifiers(Uuid, Fallback);
    fresh();
    make(stick, named, "", mine, "GIG");
    // A folder where the named backup was copied in has no journal or lock
    // beside it; a run that goes on to write the archive creates them.
    fs::remove(BackupStick::journalPathFor(named), ec);
    fs::remove(fs::path(named).concat(".lock"), ec);
    {
        std::atomic_bool armed{false};
        LibraryCatalogCache *cache = cancellingCache(armed);
        StickBackupController page;
        // Back Up Now before the page has finished looking at the stick:
        // the preview's library read is stopped too, so the page has not
        // adopted the named backup and the run starts from "<label>.zip".
        armed = true;
        page.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(dir));
        const std::vector<std::string> before = folderEntries();
        page.backUp();
        // A finished run starts a preview, and that one reads through the
        // cache too: wait for both before the cache goes away.
        waitFor([&] { return !page.busy() && !page.previewing(); });
        armed = false;
        LibraryCatalogCache::setInstanceForTesting(nullptr);
        delete cache;
        const std::string where = "cancelled during the library read: ";
        expect(page.statusMessage() == QStringLiteral("Cancelled. The backup was not changed."),
               where + "the run ends as Cancelled, got: " + page.statusMessage().toStdString());
        expect(folderEntries() == before,
               where + "no new file in the backup folder, got: " + [&] {
                   std::string all;
                   for (const std::string &n : folderEntries()) {
                       all += n + " ";
                   }
                   return all;
               }());
    }

    // The clone page stops the same way.
    fresh();
    make(stick, named, "", mine, "GIG");
    fs::remove(BackupStick::journalPathFor(named), ec);
    fs::remove(fs::path(named).concat(".lock"), ec);
    {
        std::atomic_bool armed{false};
        LibraryCatalogCache *cache = cancellingCache(armed);
        const fs::path target = scratch / "TARGET";
        fs::remove_all(target, ec);
        fs::create_directories(target);
        CloneStickController controller;
        const auto wait = [&] { waitFor([&] { return !controller.busy(); }); };
        controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(target),
                             QStringLiteral("TARGET"), pathToQString(dir));
        wait();
        const std::vector<std::string> before = folderEntries();
        armed = true;
        controller.start(false);
        wait();
        armed = false;
        LibraryCatalogCache::setInstanceForTesting(nullptr);
        delete cache;
        const QVariantMap result = controller.result();
        const std::string where = "clone cancelled during the library read: ";
        expect(result.value("status").toString() == QStringLiteral("cancelled")
                   && result.value("backupStatus").toString() == QStringLiteral("cancelled")
                   && result.value("message").toString()
                          == QStringLiteral("Stopped during the backup step. The backup and the target were not changed."),
               where + "the run ends as Cancelled, got: " + result.value("status").toString().toStdString() + " "
                   + result.value("backupStatus").toString().toStdString() + " "
                   + result.value("message").toString().toStdString());
        expect(folderEntries() == before && !fs::exists(target / "Contents"),
               where + "no new file in the backup folder and the target is untouched");
    }

    // Cancelled during the DJ software scan, before the run looks for the
    // backup: it must stop the same way, not go on to start a new
    // "<label>.zip" beside the named backup.
    fresh();
    make(stick, named, "", mine, "GIG");
    fs::remove(BackupStick::journalPathFor(named), ec);
    fs::remove(fs::path(named).concat(".lock"), ec);
    {
        std::atomic_bool armed{false};
        LibraryCatalogCache *cache = cancellingCache(armed);
        StickBackupController page;
        armed = true;
        page.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(dir));
        cancelOnScanArmed = true;
        pageToCancelOnScan = &page;
        seabass::infrastructure::system::setProcessScanForTesting(cancellingScan);
        const std::vector<std::string> before = folderEntries();
        page.backUp();
        waitFor([&] { return !page.busy() && !page.previewing(); });
        cancelOnScanArmed = false;
        pageToCancelOnScan = nullptr;
        seabass::tests::assumeNothingElseRunning();
        armed = false;
        LibraryCatalogCache::setInstanceForTesting(nullptr);
        delete cache;
        const std::string where = "cancelled during the scan: ";
        expect(page.statusMessage() == QStringLiteral("Cancelled. The backup was not changed."),
               where + "the run ends as Cancelled, got: " + page.statusMessage().toStdString());
        expect(folderEntries() == before, where + "no new file in the backup folder, got: " + folderNames());
    }

    // The clone page stops the same way when cancelled during the scan.
    fresh();
    make(stick, named, "", mine, "GIG");
    fs::remove(BackupStick::journalPathFor(named), ec);
    fs::remove(fs::path(named).concat(".lock"), ec);
    {
        std::atomic_bool armed{false};
        LibraryCatalogCache *cache = cancellingCache(armed);
        const fs::path target = scratch / "TARGET";
        fs::remove_all(target, ec);
        fs::create_directories(target);
        CloneStickController controller;
        const auto wait = [&] { waitFor([&] { return !controller.busy(); }); };
        armed = true;
        controller.configure(QStringLiteral("MYSTICK"), pathToQString(stick / "PIONEER"), QString(), pathToQString(target),
                             QStringLiteral("TARGET"), pathToQString(dir));
        wait();
        cancelOnScanArmed = true;
        cloneToCancelOnScan = &controller;
        seabass::infrastructure::system::setProcessScanForTesting(cancellingScan);
        const std::vector<std::string> before = folderEntries();
        controller.start(false);
        wait();
        cancelOnScanArmed = false;
        cloneToCancelOnScan = nullptr;
        seabass::tests::assumeNothingElseRunning();
        armed = false;
        LibraryCatalogCache::setInstanceForTesting(nullptr);
        delete cache;
        const QVariantMap result = controller.result();
        const std::string where = "clone cancelled during the scan: ";
        expect(result.value("status").toString() == QStringLiteral("cancelled")
                   && result.value("backupStatus").toString() == QStringLiteral("cancelled")
                   && result.value("message").toString()
                          == QStringLiteral("Stopped during the backup step. The backup and the target were not changed."),
               where + "the run ends as Cancelled, got: " + result.value("status").toString().toStdString() + " "
                   + result.value("backupStatus").toString().toStdString() + " "
                   + result.value("message").toString().toStdString());
        expect(folderEntries() == before && !fs::exists(target / "Contents"),
               where + "no new file in the backup folder and the target is untouched, got: " + folderNames());
    }

    StickBackupController::setStickReaderForTesting({});
    CloneStickController::setStickReaderForTesting({});
    assert(failures == 0);
    fs::remove_all(scratch, ec);
    std::cout << "stick_backup_same_library_test passed\n";
    return 0;
}
