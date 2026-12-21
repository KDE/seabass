// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Free Up Space's orphaned files saved as every other saving page saves
// (#388): DeletePendingFilesChange staged in the stick's real edit session
// and written by its Save, on a stick in scratch whose PIONEER folder is a
// copy of tests/fixtures/one_stick_two_catalogs.
//
// - case 1 (save): two orphaned files are deleted and the list of files
//   waiting to be deleted loses them; a third entry names a file a track
//   of the stick's rekordbox library uses again, which is left alone, on
//   the disk and in the list, counted skipped and named in a note, never
//   counted as done. The summary says what went for good. Only the list
//   was backed up, never an audio file.
// - case 2 (undo): Undo Last Save puts the list back as it was before the
//   save; the deleted files stay deleted.
// - case 3 (cancel): a cancel asked for after the first file stops before
//   the second: one deleted, the other still on the stick and listed, and
//   the summary's note says so.
// - case 4 (#383): another stick put in at the same place before Save:
//   the save is refused and nothing is deleted.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QVariantMap>

#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::DeletePendingFilesChange;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::pathToQString;
using seabass::infrastructure::cleanup::PendingDeletion;
using seabass::infrastructure::cleanup::PendingDeletionManifest;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << "\n";
    failures += ok ? 0 : 1;
}

[[noreturn]] void fail(const std::string &why)
{
    std::cerr << "FAIL: " << why << "\n";
    std::exit(1);
}

struct Stick
{
    fs::path root;
    fs::path pioneer;
    fs::path manifest;
};

Stick freshStick(const fs::path &scratch, const std::string &name)
{
    Stick stick;
    stick.root = scratch / name;
    stick.pioneer = stick.root / "PIONEER";
    fs::remove_all(stick.root);
    fs::create_directories(stick.root / "Contents");
    const fs::path source =
        seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "one_stick_two_catalogs" / "rekordbox";
    fs::copy(source, stick.pioneer, fs::copy_options::recursive);
    stick.manifest = seabass::infrastructure::paths::stickPendingDeletions(stick.root);
    return stick;
}

std::string plantFile(const fs::path &file)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << std::string(4096, 'a');
    return seabass::pathToUtf8(file);
}

PendingDeletion entryFor(const std::string &file)
{
    PendingDeletion entry;
    entry.format = "rekordbox";
    entry.filePath = file;
    entry.title = "Left Behind";
    entry.artist = "Nobody";
    entry.backupId = "20260101T000000-cleanup";
    entry.fileSizeBytes = 4096;
    return entry;
}

std::set<std::string> listed(const Stick &stick)
{
    std::set<std::string> paths;
    std::vector<PendingDeletion> entries;
    PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).readAll(entries);
    for (const auto &entry : entries) {
        paths.insert(entry.filePath);
    }
    return paths;
}

// A file a track of the stick's rekordbox library names.
std::string referencedFile(const Stick &stick)
{
    seabass::application::NullProgressReporter quiet;
    const auto read = seabass::gui::readAllStickCatalogs(seabass::pathToUtf8(stick.pioneer), quiet,
                                                        seabass::application::CancellationToken::none());
    if (!read.failed.empty() || !read.catalogs.rekordbox) {
        fail("the fixture's rekordbox library could not be read");
    }
    for (const auto &track : *read.catalogs.rekordbox) {
        if (!track.filePath.empty()) {
            return track.filePath;
        }
    }
    fail("no track of the fixture names a file");
}

QVariantMap waitForSave(QSignalSpy &finished)
{
    for (int i = 0; i < 600 && finished.count() == 0; ++i) {
        finished.wait(100);
    }
    if (finished.count() != 1) {
        fail("the save never finished");
    }
    return finished.takeFirst().at(0).toMap();
}

void setStick(const char *id)
{
    const QString strongId = QString::fromLatin1(id);
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [strongId](const QString &) { return EditSessionRegistry::ProbedIdentity{strongId, true}; });
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "free_up_space_save_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    // A stick with room, whatever this computer's disk has: a save on a
    // nearly full disk releases automatic backups, which these cases count.
    {
        seabass::infrastructure::backup::StickSpace roomy;
        roomy.capacityBytes = std::uint64_t{32} << 30;
        roomy.freeBytes = std::uint64_t{30} << 30;
        roomy.worstCaseBackupBytes = std::uint64_t{64} << 20;
        LibraryEditSession::setStickSpaceMeasureForTesting([roomy](const fs::path &) { return roomy; });
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(roomy);
    }
    auto *registry = EditSessionRegistry::instance();

    // Cases 1 and 2: a real save, then Undo Last Save.
    {
        const Stick stick = freshStick(scratch, "STICK1");
        const std::string a = plantFile(stick.root / "Contents" / "orphan a.mp3");
        const std::string b = plantFile(stick.root / "Contents" / "orphan b.mp3");
        const std::string used = referencedFile(stick);
        const bool usedPlanted = !fs::exists(seabass::pathFromUtf8(used));
        if (usedPlanted) {
            plantFile(seabass::pathFromUtf8(used));
        }
        PendingDeletionManifest manifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root));
        for (const std::string &file : {a, b, used}) {
            manifest.append(entryFor(file));
        }
        const std::set<std::string> before = listed(stick);
        check(before == std::set<std::string>{a, b, used}, "1: the list names the three files");

        const QString pioneer = pathToQString(stick.pioneer);
        const QString libraryId = registry->libraryIdForPath(pioneer);
        if (libraryId.isEmpty()) {
            fail("the scratch stick has no library id");
        }
        LibraryEditSession *session = registry->openSession(libraryId, QStringLiteral("STICK1"), pioneer, QString());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        std::vector<PendingDeletion> files{entryFor(a), entryFor(b), entryFor(used)};
        check(session->stage(std::make_unique<DeletePendingFilesChange>(pioneer, files)), "1: staged");
        check(session->pendingUnits() == 3, "1: three files staged");
        session->save();
        const QVariantMap summary = waitForSave(finished);

        check(summary.value("error").toString().isEmpty(), "1: no error: " + summary.value("error").toString().toStdString());
        check(!fs::exists(seabass::pathFromUtf8(a)) && !fs::exists(seabass::pathFromUtf8(b)),
              "1: the two orphaned files are deleted");
        check(fs::exists(seabass::pathFromUtf8(used)), "1: the file a track uses again is left on the disk");
        check(listed(stick) == std::set<std::string>{used}, "1: the list loses exactly the files that went");
        check(summary.value("written").toInt() == 2 && summary.value("skipped").toInt() == 1
                  && summary.value("total").toInt() == 3,
              "1: 2 of 3 counted done, the one left alone skipped, not done");
        check(summary.value("owner").toString() == QStringLiteral("free-up-space"), "1: the save is Free Up Space's");
        const QString notes = summary.value("notes").toString();
        // The size's decimal point is the locale's.
        check(notes.contains(QStringLiteral("2 files, 8")) && notes.contains(QStringLiteral(" KB, removed for good.")),
              "1: the summary says what went for good: " + notes.toStdString());
        check(notes.contains(QStringLiteral("in use again by a track on the stick")),
              "1: the file left alone is named in a note: " + notes.toStdString());
        check(!notes.contains(QStringLiteral("--")) && !notes.contains(QChar(0x2014)), "1: no dashes in the notes");

        // What the backup holds: the list, never an audio file.
        check(session->canUndo(), "1: Undo Last Save is offered");
        bool onlyTheList = !session->lastSaveBackups().empty();
        for (const auto &backup : session->lastSaveBackups()) {
            seabass::infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
            for (const auto &record : store.list()) {
                if (record.id != backup.id.toStdString()) {
                    continue;
                }
                for (const std::string &file : record.filePaths) {
                    onlyTheList = onlyTheList && fs::path(seabass::pathFromUtf8(file)).filename() == stick.manifest.filename();
                }
            }
        }
        check(onlyTheList, "1: the backup holds the list of files waiting to be deleted and nothing else");

        // Case 2: Undo Last Save.
        session->undoLastSave();
        const QVariantMap undone = waitForSave(finished);
        check(undone.value("error").toString().isEmpty(), "2: the undo ran: " + undone.value("error").toString().toStdString());
        check(listed(stick) == before, "2: Undo Last Save puts the list back as it was");
        check(!fs::exists(seabass::pathFromUtf8(a)) && !fs::exists(seabass::pathFromUtf8(b)),
              "2: the deleted files stay deleted (no backup held them)");
        registry->closeSession(libraryId);
    }

    // Case 3: cancel between two files, asked for once the first is gone.
    {
        const Stick stick = freshStick(scratch, "STICK3");
        const std::string a = plantFile(stick.root / "Contents" / "first.mp3");
        const std::string b = plantFile(stick.root / "Contents" / "second.mp3");
        PendingDeletionManifest manifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root));
        manifest.append(entryFor(a));
        manifest.append(entryFor(b));
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<DeletePendingFilesChange>(
            pioneer, std::vector<PendingDeletion>{entryFor(a), entryFor(b)});
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        // Said after each file (DeletePendingFilesChange::apply): the first
        // one is gone when this is said, and the second not yet tried.
        seabass::gui::SaveContext ctx(token, quiet,
                                      [&token](const QString &status) {
                                          if (status.startsWith(QStringLiteral("Deleted 1 of"))) {
                                              token.cancel();
                                          }
                                      },
                                      pioneer, QString());
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        check(result.error.isEmpty(), "3: no error: " + result.error.toStdString());
        check(!fs::exists(seabass::pathFromUtf8(a)) && fs::exists(seabass::pathFromUtf8(b)),
              "3: the first file is deleted, the second is still there");
        check(listed(stick) == std::set<std::string>{b}, "3: the second is still listed");
        check(change->unitsSkipped() == 1, "3: the one not reached is counted skipped, not done");
        check(result.notes.join(QLatin1Char('\n')).contains(QStringLiteral("Stopped at your request: 1 file was not deleted")),
              "3: the note says the cancel left one: " + result.notes.join(QLatin1Char(' ')).toStdString());
    }

    // Case 4 (#383): another stick at the same place before Save.
    {
        const Stick stick = freshStick(scratch, "STICK4");
        const std::string a = plantFile(stick.root / "Contents" / "kept safe.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(a));
        setStick("one");
        const QString pioneer = pathToQString(stick.pioneer);
        const QString libraryId = registry->libraryIdForPath(pioneer);
        LibraryEditSession *session = registry->openSession(libraryId, QStringLiteral("STICK4"), pioneer, QString());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        check(session->stage(std::make_unique<DeletePendingFilesChange>(pioneer, std::vector<PendingDeletion>{entryFor(a)})),
              "4: staged on stick one");
        setStick("two");
        session->save();
        const QVariantMap refused = waitForSave(finished);
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        check(!refused.value("error").toString().isEmpty() && refused.value("written").toInt() == 0,
              "4: the save is refused: " + refused.value("error").toString().toStdString());
        check(fs::exists(seabass::pathFromUtf8(a)) && listed(stick) == std::set<std::string>{a},
              "4: nothing was deleted and the list is as it was");
        session->discard();
        registry->closeSession(libraryId);
    }

    fs::remove_all(scratch);
    std::cout << "free_up_space_save_test: "
              << (failures > 0 ? std::to_string(failures) + " FAILED" : std::string("all passed")) << "\n";
    return failures > 0 ? 1 : 0;
}
