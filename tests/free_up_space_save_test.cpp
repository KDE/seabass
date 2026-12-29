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
// - case 2 (undo): Undo Last Save puts the list back without the entries
//   whose files are gone, and says how many it left out.
// - case 3 (cancel): a cancel asked for after the first file stops before
//   the second: one deleted, the other still on the stick and listed, and
//   the summary's note says so.
// - case 4 (#383): another stick put in at the same place before Save:
//   the save is refused and nothing is deleted.
// - case 5: another stick at the same place with no strong identity (the
//   swap check lets it through), a file at the staged path, and a list of
//   its own not naming it: nothing is deleted, the note says why.
// - case 6 (undo filter): the undo of a save whose backup holds the list,
//   kept analyses' records and another file: the other file comes back
//   byte for byte; the list without the entry whose file is gone; the
//   record whose kept analysis is gone left out, the other record back.
//   An entry on a sibling mount ("<root>1", a second stick of the same
//   name) and one the filesystem cannot answer for stay listed.
// - case 7 (the save before): a Free Up Space save with the save before's
//   record ticked for pruning leaves it whole and restorable; Undo Last
//   Save then undoes the Free Up Space save. What the session allows: Undo
//   Last Save reaches only the latest save, after a Free Up Space save as
//   after any other, and after an undo none; the record of the save
//   before stays on the stick for a restore by hand.
// - cases 8 to 11 (#232, the stick pulled during the save; the stick's
//   folder moved aside stands in for the pull, and the context is told
//   the stick went, as the session's save is by the device monitor):
//   - 8: pulled after the first of three orphaned files: the other two are
//     not counted done (a file not there under a stick that went would
//     read as already deleted), are still on the stick and listed once it
//     is back, and the note says the stick could not be reached;
//   - 9: pulled before the save began to delete: nothing deleted, all
//     counted skipped, the same note;
//   - 10: kept analyses, pulled before the second of three: the two left
//     are not counted removed (removing a name that is not there reads as
//     done) and are on the stick once it is back;
//   - 11: backups, pulled before the second of three: the two left are
//     counted skipped with the pull's note, not failed;
//   - 12: kept analyses, pulled right after the first was removed: that
//     one counts as removed (it was there), the two left as skipped.
// - case 14: a library's database gone before the page opened, its folder
//   still there with a file in it: nothing is deleted, and the note names
//   the folder. With no such folder, only empty folders in it, or one of
//   rekordbox's two databases, the file goes.
// - case 18 (#501): a name listed with its accent stored another way than on
//   the stick: the file stays, the entry goes, said.
// - case 19 (#501): a kept analysis of such a track stays, and the stick's
//   folders are listed once for all of them.

#include <QCoreApplication>
#include <cctype>
#include <QSignalSpy>
#include <QVariantMap>

#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "infrastructure/fs_remove.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"
#include "infrastructure/paths/track_path_hook.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/cleanup/stray_file_scan.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

using seabass::gui::DeletePendingFilesChange;
using seabass::gui::PruneStaleBackupsChange;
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
    if (!seabass::tests::waitUntil([&] { return finished.count() > 0; }) || finished.count() != 1) {
        fail("the save never finished");
    }
    return finished.takeFirst().at(0).toMap();
}

// The stick pulled (#232): its folder moved aside, and back again once the
// save is over. What the save leaves at the old place meanwhile (its log,
// say) is a stick that is not there and goes.
struct Pull
{
    fs::path root;
    bool pulled = false;
    void now()
    {
        if (!pulled) {
            fs::rename(root, fs::path(seabass::pathToUtf8(root) + "-pulled"));
            pulled = true;
        }
    }
    void putBack()
    {
        if (pulled) {
            fs::remove_all(root);
            fs::rename(fs::path(seabass::pathToUtf8(root) + "-pulled"), root);
            pulled = false;
        }
    }
};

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

        // Case 2: Undo Last Save puts the list back, leaving out the two
        // entries whose files the save removed for good: no list naming a
        // file at 0 B, "removed for good" a second time. Said in the summary.
        session->undoLastSave();
        const QVariantMap undone = waitForSave(finished);
        check(undone.value("error").toString().isEmpty(),
              "2: the undo ran: " + undone.value("error").toString().toStdString());
        check(listed(stick) == std::set<std::string>{used}, "2: the list is back without the files already removed");
        check(undone.value("notes").toString().contains(QStringLiteral("2 entries for files already removed were left out.")),
              "2: the undo says how many it left out: " + undone.value("notes").toString().toStdString());
        bool listMatchesDisk = true;
        for (const std::string &file : listed(stick)) {
            listMatchesDisk = listMatchesDisk && fs::exists(seabass::pathFromUtf8(file));
        }
        check(listMatchesDisk, "2: every file the list names is on the disk, after Undo too");
        check(!fs::exists(seabass::pathFromUtf8(a)) && !fs::exists(seabass::pathFromUtf8(b)),
              "2: the deleted files stay deleted");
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

    // Case 5: another stick at the same place whose identity is too weak
    // to tell it apart, so the session's swap check lets the save through.
    // It has a file at the staged path, and its own list, which does not
    // name that file: nothing is deleted, and the note says why.
    {
        const Stick stick = freshStick(scratch, "STICK5");
        const std::string loose = plantFile(stick.root / "Contents" / "loose audio.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(loose));
        // No strong identity, before and after.
        EditSessionRegistry::setStickIdentityProbeForTesting(
            [](const QString &) { return EditSessionRegistry::ProbedIdentity{}; });
        const QString pioneer = pathToQString(stick.pioneer);
        const QString libraryId = registry->libraryIdForPath(pioneer);
        LibraryEditSession *session = registry->openSession(libraryId, QStringLiteral("STICK5"), pioneer, QString());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        check(session->stage(std::make_unique<DeletePendingFilesChange>(pioneer, std::vector<PendingDeletion>{entryFor(loose)})),
              "5: staged");
        // The other stick: the same file at the same path, and a list of its own naming another file.
        fs::remove(stick.manifest);
        const std::string theirs = plantFile(stick.root / "Contents" / "their orphan.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(theirs));
        session->save();
        const QVariantMap result = waitForSave(finished);
        EditSessionRegistry::setStickIdentityProbeForTesting({});
        check(result.value("error").toString().isEmpty(), "5: no error: " + result.value("error").toString().toStdString());
        check(fs::exists(seabass::pathFromUtf8(loose)), "5: the file the stick's list does not name is not deleted");
        check(fs::exists(seabass::pathFromUtf8(theirs)), "5: nor is anything the stick's list names but nobody ticked");
        check(result.value("written").toInt() == 0 && result.value("skipped").toInt() == 1,
              "5: counted skipped, not done");
        check(result.value("notes").toString().contains(QStringLiteral("not on this stick's list of files waiting to be deleted any more")),
              "5: the note says why: " + result.value("notes").toString().toStdString());
        check(listed(stick) == std::set<std::string>{theirs}, "5: the stick's list is as it was");
        registry->closeSession(libraryId);
    }

    // A session whose last save is `ids`: opened over an interrupted save's
    // note naming them, which it adopts, and the note cleared, as a save
    // that finishes clears it.
    const auto sessionWithLastSave = [&](const Stick &stick, const QString &label, const std::vector<std::string> &ids) {
        const std::string backupDir = seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick.root));
        if (!seabass::infrastructure::backup::noteSaveInProgress(backupDir, ids)) {
            fail("the save note could not be written");
        }
        const QString pioneer = pathToQString(stick.pioneer);
        LibraryEditSession *session = registry->openSession(registry->libraryIdForPath(pioneer), label, pioneer, QString());
        seabass::infrastructure::backup::clearSaveInProgress(backupDir);
        return session;
    };
    const auto readText = [](const fs::path &file) {
        std::ifstream in(file, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    };
    const auto writeText = [](const fs::path &file, const std::string &text) {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
    };

    // Case 6: the undo's filter, on a backup holding the list, two kept
    // analyses' records and a file of another kind.
    {
        const Stick stick = freshStick(scratch, "STICK6");
        const fs::path other = stick.root / "other.dat";
        writeText(other, "the other file, as backed up");
        const fs::path keptDir = seabass::infrastructure::paths::stickKeptRekordboxAnalysisDir(stick.root);
        const fs::path goneRecord = keptDir / "aa.seabass.tsv";
        const fs::path goneEntry = keptDir / "aa.tsv.gz";
        const fs::path stayRecord = keptDir / "bb.seabass.tsv";
        const fs::path stayEntry = keptDir / "bb.tsv.gz";
        writeText(goneRecord, "record aa");
        writeText(goneEntry, "entry aa");
        writeText(stayRecord, "record bb, as backed up");
        writeText(stayEntry, "entry bb");
        const std::string goneFile = plantFile(stick.root / "Contents" / "gone.mp3");
        const std::string hereFile = plantFile(stick.root / "Contents" / "here.mp3");
        PendingDeletionManifest manifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root));
        manifest.append(entryFor(goneFile));
        manifest.append(entryFor(hereFile));
        // Not this stick's to judge: a second stick of the same name, which
        // udisks mounts at "<root>1"; its file is not on this stick.
        const std::string siblingFile =
            seabass::pathToUtf8(fs::path(seabass::pathToUtf8(stick.root) + "1") / "Contents" / "theirs.mp3");
        manifest.append(entryFor(siblingFile));
        // One the filesystem cannot answer for (a name longer than any
        // filesystem takes): unsure, so it stays listed.
        const std::string unsureFile = seabass::pathToUtf8(stick.root / "Contents" / std::string(300, 'u'));
        manifest.append(entryFor(unsureFile));
        // Stored while the stick's label had another case: the folder
        // under that spelling is not there on Linux, but that does not
        // make the file certainly gone, so it stays listed.
        std::string otherCase;
        {
            std::string name = seabass::pathToUtf8(stick.root.filename());
            for (char &c : name) {
                c = static_cast<char>(std::islower(static_cast<unsigned char>(c)) ? std::toupper(static_cast<unsigned char>(c))
                                                                                  : std::tolower(static_cast<unsigned char>(c)));
            }
            otherCase = seabass::pathToUtf8(stick.root.parent_path() / seabass::pathFromUtf8(name) / "Contents" / "here.mp3");
        }
#ifndef _WIN32
        manifest.append(entryFor(otherCase));
#endif
        seabass::infrastructure::backup::FilesystemBackupStore store(
            seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick.root)));
        const std::string earlier = store.backup({seabass::pathToUtf8(other), seabass::pathToUtf8(stick.manifest),
                                                  seabass::pathToUtf8(goneRecord), seabass::pathToUtf8(stayRecord)},
                                                 "earlier-save").id;
        // Since: the other file and one record changed, a listed file and
        // a kept analysis (entry and record) removed.
        writeText(other, "the other file, changed since");
        writeText(stayRecord, "record bb, changed since");
        fs::remove(seabass::pathFromUtf8(goneFile));
        fs::remove(goneEntry);
        fs::remove(goneRecord);
        LibraryEditSession *session = sessionWithLastSave(stick, QStringLiteral("STICK6"), {earlier});
        check(session->canUndo(), "6: the earlier save can be undone");
        // With its note, as a save that was cut off has it (#600).
        check(seabass::infrastructure::backup::noteSaveInProgress(
                  seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick.root)), {earlier}),
              "6: the note is back");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->undoLastSave();
        QVariantMap undone = waitForSave(finished);
        // Found after a restart, nothing proves the files are Seabass's
        // own: one question, answered yes (#413).
        if (!undone.value("undoQuestion").toString().isEmpty()) {
            session->undoLastSaveOverAsked();
            undone = waitForSave(finished);
        }
        check(undone.value("error").toString().isEmpty(), "6: the undo ran: " + undone.value("error").toString().toStdString());
        check(readText(other) == "the other file, as backed up", "6: the other file comes back byte for byte");
        check(readText(stayRecord) == "record bb, as backed up" && fs::exists(stayEntry),
              "6: the record whose kept analysis is there comes back as backed up");
        check(!fs::exists(goneRecord) && !fs::exists(goneEntry),
              "6: the record whose kept analysis is gone is left out");
        check(listed(stick).count(hereFile) == 1 && listed(stick).count(goneFile) == 0,
              "6: the list comes back without the file already removed");
        check(listed(stick).count(siblingFile) == 1,
              "6: an entry on a sibling mount (<root>1) is not this stick's, and stays listed");
#ifndef _WIN32
        check(listed(stick).count(unsureFile) == 1, "6: an entry the filesystem cannot answer for stays listed");
#else
        // Windows does not answer "unsure" for a name longer than any folder
        // takes: it says the file is not there, which is an answer, so the
        // entry is left out like the file already removed.
        check(listed(stick).count(unsureFile) == 0, "6: an over-long name reads as absent on Windows, and is left out");
#endif
#ifndef _WIN32
        check(listed(stick).count(otherCase) == 1, "6: an entry stored under the label in another case stays listed");
        check(listed(stick).size() == 4, "6: nothing else left out");
#else
        // The other-case spelling is the same file here, and the list never
        // held it as a second entry: here and the sibling's are what is left.
        check(listed(stick).size() == 2, "6: nothing else left out");
#endif
#ifndef _WIN32
        const char *leftOutSaid = "2 entries for files already removed were left out.";
#else
        const char *leftOutSaid = "3 entries for files already removed were left out.";
#endif
        check(undone.value("notes").toString().contains(QString::fromLatin1(leftOutSaid)),
              "6: the undo says how many: " + undone.value("notes").toString().toStdString());
        registry->closeSession(registry->libraryIdForPath(pathToQString(stick.pioneer)));
    }

    // Case 7: the save before a Free Up Space save.
    {
        const Stick stick = freshStick(scratch, "STICK7");
        const fs::path other = stick.root / "other.dat";
        writeText(other, "before the earlier save");
        seabass::infrastructure::backup::FilesystemBackupStore store(
            seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick.root)));
        const std::string earlier = store.backup({seabass::pathToUtf8(other)}, "earlier-save").id;
        writeText(other, "after the earlier save");
        const std::string orphan = plantFile(stick.root / "Contents" / "orphan.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(orphan));
        LibraryEditSession *session = sessionWithLastSave(stick, QStringLiteral("STICK7"), {earlier});
        const QString pioneer = pathToQString(stick.pioneer);
        check(session->lastSaveBackupIds() == QStringList{QString::fromStdString(earlier)},
              "7: Undo Last Save is the earlier save's");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        // Its record ticked for pruning as well (staged when it was not
        // yet known to Undo): what Undo needs is read at Save.
        check(session->stage(std::make_unique<DeletePendingFilesChange>(pioneer, std::vector<PendingDeletion>{entryFor(orphan)}))
                  && session->stage(std::make_unique<PruneStaleBackupsChange>(pioneer, std::vector<std::string>{earlier}, 0,
                                                                              std::set<std::string>{})),
              "7: staged");
        session->save();
        const QVariantMap saved = waitForSave(finished);
        check(saved.value("error").toString().isEmpty(), "7: saved: " + saved.value("error").toString().toStdString());
        check(!fs::exists(seabass::pathFromUtf8(orphan)), "7: the orphan is deleted");
        check(store.isRestorable(earlier), "7: the save before's record is whole and restorable after the save");
        check(session->canUndo() && !session->lastSaveBackupIds().contains(QString::fromStdString(earlier)),
              "7: Undo Last Save is now the Free Up Space save's");
        session->undoLastSave();
        const QVariantMap undone = waitForSave(finished);
        check(undone.value("error").toString().isEmpty(), "7: undone: " + undone.value("error").toString().toStdString());
        check(listed(stick).empty(), "7: the list comes back without the orphan already removed");
        check(readText(other) == "after the earlier save", "7: the undo did not reach into the save before");
        check(!session->canUndo(), "7: after an undo the session offers none, as after any undo");
        check(store.isRestorable(earlier), "7: the save before's record is still whole and restorable");
        registry->closeSession(registry->libraryIdForPath(pioneer));
    }

    // Case 8 (#232): the stick pulled after the first of three files.
    {
        const Stick stick = freshStick(scratch, "STICK8");
        const std::string a = plantFile(stick.root / "Contents" / "one.mp3");
        const std::string b = plantFile(stick.root / "Contents" / "two.mp3");
        const std::string c = plantFile(stick.root / "Contents" / "three.mp3");
        PendingDeletionManifest manifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root));
        manifest.append(entryFor(a));
        manifest.append(entryFor(b));
        manifest.append(entryFor(c));
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<DeletePendingFilesChange>(
            pioneer, std::vector<PendingDeletion>{entryFor(a), entryFor(b), entryFor(c)});
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        Pull pull{stick.root};
        seabass::gui::SaveContext ctx(token, quiet,
                                      [&pull](const QString &status) {
                                          if (status.startsWith(QStringLiteral("Deleted 1 of"))) {
                                              pull.now();
                                          }
                                      },
                                      pioneer, QString());
        ctx.setStickWentAway([&pull] { return pull.pulled; });
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        pull.putBack();
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(result.error.isEmpty(), "8: no error: " + result.error.toStdString());
        check(!fs::exists(seabass::pathFromUtf8(a)) && fs::exists(seabass::pathFromUtf8(b))
                  && fs::exists(seabass::pathFromUtf8(c)),
              "8: the first file is deleted, the other two are on the stick once it is back");
        // With the stick gone the list cannot be rewritten: a may stay listed too.
        check(listed(stick).count(b) == 1 && listed(stick).count(c) == 1, "8: the two left are still listed");
        check(change->unitsSkipped() == 2, "8: the two left are counted skipped, not done: "
                                               + std::to_string(change->unitsSkipped()));
        check(notes.contains(QStringLiteral("The stick could not be reached during the save: 2 files were not deleted")),
              "8: the note says the stick could not be reached: " + notes.toStdString());
        check(!notes.contains(QStringLiteral("Stopped at your request")), "8: not said as a cancel");
    }

    // Case 9 (#232): the stick gone before the save began to delete.
    {
        const Stick stick = freshStick(scratch, "STICK9");
        const std::string a = plantFile(stick.root / "Contents" / "one.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(a));
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<DeletePendingFilesChange>(pioneer, std::vector<PendingDeletion>{entryFor(a)});
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        seabass::gui::SaveContext ctx(token, quiet, [](const QString &) {}, pioneer, QString());
        ctx.setStickWentAway([] { return true; });
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(result.error.isEmpty(), "9: no error: " + result.error.toStdString());
        check(fs::exists(seabass::pathFromUtf8(a)) && listed(stick) == std::set<std::string>{a},
              "9: nothing deleted, still listed");
        check(change->unitsSkipped() == 1, "9: counted skipped");
        check(notes.contains(QStringLiteral("The stick could not be reached during the save: 1 file was not deleted")),
              "9: the note says the stick could not be reached: " + notes.toStdString());
    }

    // Case 10 (#232): kept analyses, the stick pulled before the second.
    {
        const Stick stick = freshStick(scratch, "STICK10");
        const fs::path keptDir = seabass::infrastructure::paths::stickKeptRekordboxAnalysisDir(stick.root);
        std::vector<seabass::gui::KeptAnalysisToRemove> entries;
        std::vector<fs::path> files;
        for (const char *name : {"k1", "k2", "k3"}) {
            const fs::path entry = keptDir / (std::string(name) + ".tsv.gz");
            const fs::path record = keptDir / (std::string(name) + ".seabass.tsv");
            writeText(entry, std::string("entry ") + name);
            writeText(record, std::string("record ") + name);
            seabass::gui::KeptAnalysisToRemove remove;
            remove.kind = QStringLiteral("rekordbox");
            remove.info.file = seabass::pathToUtf8(entry);
            remove.info.record = seabass::pathToUtf8(record);
            remove.info.bytes = 100;
            entries.push_back(remove);
            files.push_back(entry);
            files.push_back(record);
        }
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<seabass::gui::RemoveKeptAnalysisChange>(pioneer, QString(), entries);
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        Pull pull{stick.root};
        seabass::gui::SaveContext ctx(token, quiet,
                                      [&pull](const QString &status) {
                                          if (status.startsWith(QStringLiteral("Removing kept analysis 2 of"))) {
                                              pull.now();
                                          }
                                      },
                                      pioneer, QString());
        ctx.setStickWentAway([&pull] { return pull.pulled; });
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        pull.putBack();
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(result.error.isEmpty(), "10: no error: " + result.error.toStdString());
        check(!fs::exists(files[0]) && !fs::exists(files[1]), "10: the first kept analysis is removed");
        check(fs::exists(files[2]) && fs::exists(files[3]) && fs::exists(files[4]) && fs::exists(files[5]),
              "10: the other two are on the stick once it is back");
        check(change->unitsSkipped() == 2, "10: the two left are counted skipped, not removed: "
                                                + std::to_string(change->unitsSkipped()));
        check(notes.contains(QStringLiteral("The stick could not be reached during the save: 2 kept original "
                                            "analyses were not removed")),
              "10: the note says the stick could not be reached: " + notes.toStdString());
    }

    // Case 12 (#232): kept analyses, the stick pulled right after the first
    // was removed: that one counts as removed, the other two as skipped.
    {
        const Stick stick = freshStick(scratch, "STICK12");
        const fs::path keptDir = seabass::infrastructure::paths::stickKeptRekordboxAnalysisDir(stick.root);
        std::vector<seabass::gui::KeptAnalysisToRemove> entries;
        std::vector<fs::path> files;
        for (const char *name : {"k1", "k2", "k3"}) {
            const fs::path entry = keptDir / (std::string(name) + ".tsv.gz");
            const fs::path record = keptDir / (std::string(name) + ".seabass.tsv");
            writeText(entry, std::string("entry ") + name);
            writeText(record, std::string("record ") + name);
            seabass::gui::KeptAnalysisToRemove remove;
            remove.kind = QStringLiteral("rekordbox");
            remove.info.file = seabass::pathToUtf8(entry);
            remove.info.record = seabass::pathToUtf8(record);
            remove.info.bytes = 100;
            entries.push_back(remove);
            files.push_back(entry);
            files.push_back(record);
        }
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<seabass::gui::RemoveKeptAnalysisChange>(pioneer, QString(), entries);
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        Pull pull{stick.root};
        seabass::gui::SaveContext ctx(token, quiet, [](const QString &) {}, pioneer, QString());
        // Asked before the first removal, then after it: pulled then.
        int asked = 0;
        ctx.setStickWentAway([&pull, &asked] {
            if (++asked == 2) {
                pull.now();
            }
            return pull.pulled;
        });
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        pull.putBack();
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(result.error.isEmpty(), "12: no error: " + result.error.toStdString());
        check(!fs::exists(files[0]) && !fs::exists(files[1]), "12: the first kept analysis is removed");
        check(fs::exists(files[2]) && fs::exists(files[3]) && fs::exists(files[4]) && fs::exists(files[5]),
              "12: the other two are on the stick once it is back");
        check(change->unitsSkipped() == 2, "12: the two left are counted skipped, the first not: "
                                                + std::to_string(change->unitsSkipped()));
        check(notes.contains(QStringLiteral("1 kept original analysis")), "12: the first is said removed: "
                                                                             + notes.toStdString());
        check(notes.contains(QStringLiteral("The stick could not be reached during the save: 2 kept original "
                                            "analyses were not removed")),
              "12: the note says the stick could not be reached: " + notes.toStdString());
    }

    // Case 11 (#232): backups, the stick pulled before the second.
    {
        const Stick stick = freshStick(scratch, "STICK11");
        const fs::path covered = stick.root / "covered.dat";
        writeText(covered, "covered");
        seabass::infrastructure::backup::FilesystemBackupStore store(
            seabass::infrastructure::backup::backupDirForStickRoot(seabass::pathToUtf8(stick.root)));
        const std::vector<std::string> ids{store.backup({seabass::pathToUtf8(covered)}, "earlier-a").id,
                                           store.backup({seabass::pathToUtf8(covered)}, "earlier-b").id,
                                           store.backup({seabass::pathToUtf8(covered)}, "earlier-c").id};
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<PruneStaleBackupsChange>(pioneer, ids, 0, std::set<std::string>{});
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        Pull pull{stick.root};
        seabass::gui::SaveContext ctx(token, quiet,
                                      [&pull](const QString &status) {
                                          if (status.startsWith(QStringLiteral("Deleting backup 2 of"))) {
                                              pull.now();
                                          }
                                      },
                                      pioneer, QString());
        ctx.setStickWentAway([&pull] { return pull.pulled; });
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        pull.putBack();
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(result.error.isEmpty(), "11: no error: " + result.error.toStdString());
        check(!store.isRestorable(ids[0]) && store.isRestorable(ids[1]) && store.isRestorable(ids[2]),
              "11: the first backup is deleted, the other two are whole once the stick is back");
        check(change->unitsSkipped() == 2, "11: the two left are counted skipped: "
                                                + std::to_string(change->unitsSkipped()));
        check(notes.contains(QStringLiteral("The stick could not be reached during the save: 2 backups were not deleted")),
              "11: the note says the stick could not be reached: " + notes.toStdString());
        check(!notes.contains(QStringLiteral("could not be deleted")), "11: not counted as failed: " + notes.toStdString());
    }

    // The file that could not be deleted is named (#478): the reason may ask
    // for that very file to be renamed.
    {
        const Stick stick = freshStick(scratch, "STICKNAMED");
        // A folder with something in it, where the list names a file.
        const fs::path held = stick.root / "Contents" / "held.mp3";
        plantFile(held / "inside.dat");
        const PendingDeletion entry = entryFor(seabass::pathToUtf8(held));
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entry);
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<DeletePendingFilesChange>(pioneer, std::vector<PendingDeletion>{entry});
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        seabass::gui::SaveContext ctx(token, quiet, [](const QString &) {}, pioneer, QString());
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(fs::exists(held / "inside.dat") && notes.contains(QStringLiteral("could not be deleted")),
              "named: it is not deleted and that is said: " + notes.toStdString());
        check(notes.contains(QString::fromStdString(entry.filePath)), "named: the file is named: " + notes.toStdString());
        check(notes.contains(QStringLiteral("Check the stick, then try again.")), "named: and what helps: " + notes.toStdString());
    }

    // One that another program keeps open: the page says what it waits for,
    // and the summary to close it. Nothing is wrong with the stick, unless
    // another file could not be deleted for a reason of its own.
    for (const bool andAnother : {false, true}) {
        const Stick stick = freshStick(scratch, andAnother ? "STICKOPEN2" : "STICKOPEN");
        const std::string open = plantFile(stick.root / "Contents" / "open.mp3");
        std::vector<PendingDeletion> entries{entryFor(open)};
        if (andAnother) {
            plantFile(stick.root / "Contents" / "folder.mp3" / "inside.dat");
            entries.push_back(entryFor(seabass::pathToUtf8(stick.root / "Contents" / "folder.mp3")));
        }
        for (const PendingDeletion &entry : entries) {
            PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entry);
        }
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<DeletePendingFilesChange>(pioneer, entries);
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        QStringList said;
        seabass::gui::SaveContext ctx(token, quiet, [&said](const QString &status) { said << status; }, pioneer, QString());
        seabass::infrastructure::fileIsOpenForTesting() = [&](const std::string &path) { return path == open; };
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(fs::exists(seabass::pathFromUtf8(open)) && notes.contains(QStringLiteral("another program has it open")),
              "open: it stays and the reason is said: " + notes.toStdString());
        check(said.contains(QStringLiteral("Waiting for open.mp3, which another program has open")),
              "open: the wait is said: " + said.join(QLatin1Char('|')).toStdString());
        check(notes.contains(andAnother ? QStringLiteral("Close what is open and check the stick, then open Free Up Space again.")
                                        : QStringLiteral("Close it there, then open Free Up Space again."))
                  && notes.contains(QStringLiteral("heck the stick")) == andAnother,
              "open: and what helps: " + notes.toStdString());
    }

    // Case 13: a library that cannot be looked at may still need the files.
    const std::pair<const char *, fs::path> unseen[] = {
        {"m.db", fs::path("Engine Library") / "Database2" / "m.db"},
        {"exportLibrary.db", fs::path("PIONEER") / "rekordbox" / "exportLibrary.db"},
        {"export.pdb", fs::path("PIONEER") / "rekordbox" / "export.pdb"},
    };
    for (const auto &[name, database] : unseen) {
        const std::string what = std::string("13 ") + name + ": ";
        const Stick stick = freshStick(scratch, std::string("STICK13-") + name);
        // A second library that reads, so that one is seen.
        if (std::string(name) == "export.pdb") {
            fs::copy(seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "one_stick_two_catalogs" / "engine",
                     stick.root / "Engine Library", fs::copy_options::recursive);
        }
        setStick((std::string("thirteen-") + name).c_str());
        const std::string a = plantFile(stick.root / "Contents" / "orphan a.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(a));
        const QString pioneer = pathToQString(stick.pioneer);
        const QString libraryId = registry->libraryIdForPath(pioneer);
        LibraryEditSession *session =
            registry->openSession(libraryId, QStringLiteral("STICK13"), pioneer, QString());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        check(session->stage(std::make_unique<DeletePendingFilesChange>(pioneer, std::vector<PendingDeletion>{entryFor(a)})),
              what + "staged");
        fs::create_directories((stick.root / database).parent_path());
        if (seabass::testing::makeUnlookable(stick.root / database)) {
            session->save();
            const QVariantMap summary = waitForSave(finished);
            const QString said = summary.value("error").toString() + summary.value("notes").toString();
            check(fs::exists(seabass::pathFromUtf8(a)), what + "no file is deleted");
            check(listed(stick) == std::set<std::string>{a}, what + "the list keeps it");
            check(said.contains(QStringLiteral("No file was deleted")) && said.contains(QString::fromLatin1(name)),
                  what + "the summary names what could not be read: " + said.toStdString());
            const char *library = std::string(name) == "m.db" ? "Engine DJ"
                : std::string(name) == "exportLibrary.db"     ? "OneLibrary"
                                                              : "rekordbox";
            check(said.contains(QStringLiteral("the %1 library").arg(QString::fromLatin1(library))),
                  what + "by the name people know: " + said.toStdString());
        }
        registry->closeSession(libraryId);
    }

    // Case 14: a library read only in part may name the file in the part not
    // read. A path that is merely empty is not that.
    struct Partly
    {
        const char *format;
        const char *named;
        bool unread;
    };
    for (const Partly &partly : {Partly{"engine", "Engine DJ", true}, Partly{"onelibrary", "OneLibrary", true},
                                 Partly{"engine", "Engine DJ", false}}) {
        const std::string what = std::string("14 ") + partly.format + (partly.unread ? " unread" : " empty") + ": ";
        const Stick stick = freshStick(scratch, std::string("STICK14-") + partly.format + (partly.unread ? "u" : "e"));
        fs::copy(seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "one_stick_two_catalogs" / "engine",
                 stick.root / "Engine Library", fs::copy_options::recursive);
        setStick((std::string("fourteen-") + partly.format + (partly.unread ? "u" : "e")).c_str());
        const std::string a = plantFile(stick.root / "Contents" / "orphan a.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(a));
        if (!partly.unread) {
            sqlite3 *db = nullptr;
            const fs::path mdb = stick.root / "Engine Library" / "Database2" / "m.db";
            check(sqlite3_open(seabass::pathToUtf8(mdb).c_str(), &db) == SQLITE_OK
                      && sqlite3_exec(db, "UPDATE Track SET path = '' WHERE id = (SELECT min(id) FROM Track)", nullptr,
                                      nullptr, nullptr)
                          == SQLITE_OK
                      && sqlite3_changes(db) == 1,
                  what + "one row's path emptied");
            sqlite3_close(db);
        }
        const QString pioneer = pathToQString(stick.pioneer);
        const QString libraryId = registry->libraryIdForPath(pioneer);
        LibraryEditSession *session = registry->openSession(libraryId, QStringLiteral("STICK14"), pioneer, QString());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        check(session->stage(std::make_unique<DeletePendingFilesChange>(pioneer, std::vector<PendingDeletion>{entryFor(a)})),
              what + "staged");
        std::map<std::string, std::string> titles;
        {
            seabass::application::NullProgressReporter quiet;
            const auto read = seabass::gui::readAllStickCatalogs(pioneer.toStdString(), quiet,
                                                                  seabass::application::CancellationToken::none());
            seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(seabass::pathToUtf8(stick.root));
            const auto &rows = std::string(partly.format) == "engine" ? read.catalogs.engine : read.catalogs.oneLibrary;
            check(rows.has_value(), what + "the library is on the stick");
            for (const auto &row : rows.value_or(std::vector<seabass::domain::Track>{})) {
                titles[row.sourceId] = row.title;
            }
        }
        int asked = 0;
        std::string unreadId;
        if (partly.unread) {
            seabass::infrastructure::pathUnreadableForTesting = [&asked, &unreadId, &partly](std::string_view format,
                                                                                             std::string_view id) {
                if (format != partly.format) {
                    return false;
                }
                // The same row at every read: Engine's reader may look for
                // covers in OneLibrary before OneLibrary itself is read.
                if (asked++ == 0) {
                    unreadId = id;
                }
                return id == unreadId;
            };
        }
        session->save();
        const QVariantMap summary = waitForSave(finished);
        seabass::infrastructure::pathUnreadableForTesting = nullptr;
        const QString said = summary.value("error").toString() + summary.value("notes").toString();
        if (partly.unread) {
            check(asked > 0, what + "the reader was asked");
            check(fs::exists(seabass::pathFromUtf8(a)), what + "no file is deleted");
            check(listed(stick) == std::set<std::string>{a}, what + "the list keeps it");
            check(said.contains(QStringLiteral("No file was deleted"))
                      && said.contains(QString::fromLatin1(partly.named)),
                  what + "the summary names the library: " + said.toStdString());
            check(!titles[unreadId].empty()
                      && said.contains(QStringLiteral("\"%1\"").arg(QString::fromStdString(titles[unreadId]))),
                  what + "and the track: " + said.toStdString());
            check(said.contains(QStringLiteral("add it again in")), what + "and what helps: " + said.toStdString());
        } else {
            check(!fs::exists(seabass::pathFromUtf8(a)), what + "the file is deleted: " + said.toStdString());
        }
        registry->closeSession(libraryId);
    }

    // Case 15: a library that was there when the page loaded and is gone at
    // Save.
    {
        const Stick stick = freshStick(scratch, "STICK15");
        setStick("fifteen");
        const std::string a = plantFile(stick.root / "Contents" / "orphan a.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(a));
        const QString pioneer = pathToQString(stick.pioneer);
        const QString libraryId = registry->libraryIdForPath(pioneer);
        LibraryEditSession *session = registry->openSession(libraryId, QStringLiteral("STICK15"), pioneer, QString());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        check(session->stage(std::make_unique<DeletePendingFilesChange>(
                  pioneer, std::vector<PendingDeletion>{entryFor(a)},
                  std::vector<std::string>{"rekordbox", "engine", "onelibrary"})),
              "15: staged");
        session->save();
        const QVariantMap summary = waitForSave(finished);
        const QString said = summary.value("error").toString() + summary.value("notes").toString();
        check(fs::exists(seabass::pathFromUtf8(a)), "15: no file is deleted");
        check(said.contains(QStringLiteral("No file was deleted")) && said.contains(QStringLiteral("Engine DJ")),
              "15: the summary names the library that went: " + said.toStdString());
        registry->closeSession(libraryId);
    }

    // Case 16: a kept analysis listed as "track not on the stick", when the
    // track cannot be looked at, or the kept file could not be read: the
    // only copy stays.
    for (const bool readable : {true, false}) {
        const std::string what = std::string("16 ") + (readable ? "track" : "kept file") + ": ";
        const Stick stick = freshStick(scratch, readable ? "STICK16t" : "STICK16k");
        const fs::path keptDir = seabass::infrastructure::paths::stickKeptRekordboxAnalysisDir(stick.root);
        const fs::path entry = keptDir / "k1.tsv.gz";
        const fs::path record = keptDir / "k1.seabass.tsv";
        writeText(entry, "entry k1");
        writeText(record, "record k1");
        seabass::gui::KeptAnalysisToRemove remove;
        remove.kind = QStringLiteral("rekordbox");
        remove.gone = true;
        remove.info.file = seabass::pathToUtf8(entry);
        remove.info.record = seabass::pathToUtf8(record);
        remove.info.bytes = 100;
        remove.info.readable = readable;
        remove.info.trackFile = readable ? "/Contents/looped.mp3" : "";
        if (readable && !seabass::testing::makeUnlookable(stick.root / "Contents" / "looped.mp3")) {
            continue;
        }
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<seabass::gui::RemoveKeptAnalysisChange>(
            pioneer, QString(), std::vector<seabass::gui::KeptAnalysisToRemove>{remove});
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        seabass::gui::SaveContext ctx(token, quiet, [](const QString &) {}, pioneer, QString());
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(result.error.isEmpty(), what + "no error: " + result.error.toStdString());
        check(fs::exists(entry) && fs::exists(record), what + "the kept analysis stays: " + notes.toStdString());
        check(change->unitsSkipped() == 1, what + "counted skipped");
        check(notes.contains(QStringLiteral("1 kept original analysis was left alone"))
                  && notes.contains(readable ? QStringLiteral("looped.mp3") : QStringLiteral("k1.tsv.gz")),
              what + "the summary names the file: " + notes.toStdString());
    }

    // Case 17b (#477): the kept original analysis of a track whose file this
    // Mac lists and cannot open: the track is not gone, so the only copy stays.
    {
        const Stick stick = freshStick(scratch, "STICK17B");
        const fs::path keptDir = seabass::infrastructure::paths::stickKeptRekordboxAnalysisDir(stick.root);
        std::vector<seabass::gui::KeptAnalysisToRemove> entries;
        for (const std::string name : {"closed", "gone"}) {
            writeText(keptDir / (name + ".tsv.gz"), "entry");
            writeText(keptDir / (name + ".seabass.tsv"), "record");
            seabass::gui::KeptAnalysisToRemove remove;
            remove.kind = QStringLiteral("rekordbox");
            remove.gone = true;
            remove.info.file = seabass::pathToUtf8(keptDir / (name + ".tsv.gz"));
            remove.info.record = seabass::pathToUtf8(keptDir / (name + ".seabass.tsv"));
            remove.info.bytes = 100;
            remove.info.readable = true;
            remove.info.trackFile = "/Contents/" + name + ".mp3";
            entries.push_back(remove);
        }
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<seabass::gui::RemoveKeptAnalysisChange>(pioneer, QString(), entries);
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        seabass::gui::SaveContext ctx(token, quiet, [](const QString &) {}, pioneer, QString());
        seabass::infrastructure::doubtAboutNameForTesting = [](const fs::path &path) {
            return path.filename() == "closed.mp3"
                ? seabass::infrastructure::nameTroubleCode(seabass::infrastructure::NameTrouble::Unopenable)
                : std::error_code();
        };
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        seabass::infrastructure::doubtAboutNameForTesting = nullptr;
        check(result.error.isEmpty(), "17b: no error: " + result.error.toStdString());
        check(fs::exists(keptDir / "closed.tsv.gz") && fs::exists(keptDir / "closed.seabass.tsv"),
              "17b: the kept analysis of a track this Mac cannot open stays");
        check(!fs::exists(keptDir / "gone.tsv.gz"), "17b: that of a track that is gone goes");
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(notes.contains(QStringLiteral("closed.mp3: this Mac cannot open it")), "17b: the summary says why: " + notes.toStdString());
    }

#if !defined(__APPLE__)
    // Case 18 (#501): a list written on a Mac names the file with its accent
    // stored as the Mac lists it; the stick has it as one letter. The file may
    // be another song: it stays. Nothing has the name on the list, so the
    // entry goes, which had hidden the file from Clean Up Duplicates, and Undo
    // brings it back. Also where it is all the save has to do.
    for (const bool alone : {false, true}) {
        const std::string label = alone ? "18, alone: " : "18: ";
        const Stick stick = freshStick(scratch, alone ? "STICK18B" : "STICK18");
        const std::string other = plantFile(stick.root / "Contents" / seabass::pathFromUtf8("Caf\xc3\xa9.mp3"));
        const std::string onList = seabass::pathToUtf8(stick.root) + "/Contents/Cafe\xcc\x81.mp3";
        const std::string plain = plantFile(stick.root / "Contents" / "plain.mp3");
        std::vector<PendingDeletion> entries{entryFor(onList)};
        if (!alone) {
            entries.push_back(entryFor(plain));
        }
        PendingDeletionManifest manifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root));
        for (const PendingDeletion &entry : entries) {
            manifest.append(entry);
        }
        // What Clean Up Duplicates finds that no library uses, with a library
        // that names the file as the list does when `used`.
        const auto unused = [&](bool used) {
            seabass::application::NullProgressReporter quiet;
            auto read = seabass::gui::readAllStickCatalogs(seabass::pathToUtf8(stick.pioneer), quiet,
                                                          seabass::application::CancellationToken::none());
            if (used && read.catalogs.rekordbox) {
                seabass::domain::Track track;
                track.format = "rekordbox";
                track.filePath = onList;
                read.catalogs.rekordbox->push_back(track);
            }
            const auto scan = seabass::infrastructure::cleanup::scanStrayFiles(
                seabass::pathToUtf8(stick.root), read.catalogs, read.failed, seabass::application::CancellationToken::none());
            check(scan.usable, label + "the files no library uses can be told: " + scan.refusal);
            return scan;
        };
        const auto before = unused(false);
        check(before.alreadyListedForDeletion == entries.size(), label + "on the list, it is hidden from Clean Up Duplicates");

        const QString pioneer = pathToQString(stick.pioneer);
        const QString libraryId = registry->libraryIdForPath(pioneer);
        LibraryEditSession *session = registry->openSession(libraryId, QStringLiteral("STICK18"), pioneer, QString());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        check(session->stage(std::make_unique<DeletePendingFilesChange>(pioneer, entries)), label + "staged");
        session->save();
        const QVariantMap summary = waitForSave(finished);
        const QString notes = summary.value("notes").toString();
        check(summary.value("error").toString().isEmpty(), label + "no error: " + summary.value("error").toString().toStdString());
        check(fs::exists(seabass::pathFromUtf8(other)) && fs::exists(seabass::pathFromUtf8(plain)) == alone,
              label + "the file stays, and only the plain one is deleted");
        check(listed(stick).empty(), label + "its entry goes from the list");
        const int written = summary.value("written").toInt();
        const int skipped = summary.value("skipped").toInt();
        check(written == (alone ? 0 : 1) && skipped == 1,
              label + "it is counted as left alone: " + std::to_string(written) + " and " + std::to_string(skipped));
        check(session->lastSkippedIds().isEmpty(), label + "the change is not one that wrote nothing: the list changed");
        check(notes.contains(QStringLiteral("spells an accented letter differently"))
                  && notes.contains(QString::fromUtf8("Cafe\xcc\x81.mp3:")) && notes.contains(QStringLiteral("so it stays")),
              label + "the summary says why and names it: " + notes.toStdString());
        check(!notes.contains(QStringLiteral("--")) && !notes.contains(QChar(0x2014)), label + "no dashes in the notes");

        const auto after = unused(false);
        check(after.alreadyListedForDeletion == 0 && after.filesFound == before.filesFound + 1,
              label + "Clean Up Duplicates finds it: " + std::to_string(before.filesFound) + " before, "
                  + std::to_string(after.filesFound) + " after");
        check(unused(true).filesFound == before.filesFound, label + "and not where a library uses it");

        session->undoLastSave();
        const QVariantMap undone = waitForSave(finished);
        check(undone.value("error").toString().isEmpty(),
              label + "the undo ran: " + undone.value("error").toString().toStdString());
        check(listed(stick) == std::set<std::string>{onList}, label + "Undo brings the entry back, and not the deleted file's");
        registry->closeSession(libraryId);
    }
    // The other file is on the list too and was not ticked: Clean Up
    // Duplicates hides it, and Free Up Space is where it is found.
    {
        const Stick stick = freshStick(scratch, "STICK18C");
        const std::string other = plantFile(stick.root / "Contents" / seabass::pathFromUtf8("Caf\xc3\xa9.mp3"));
        const PendingDeletion ticked = entryFor(seabass::pathToUtf8(stick.root) + "/Contents/Cafe\xcc\x81.mp3");
        PendingDeletionManifest manifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root));
        manifest.append(ticked);
        manifest.append(entryFor(other));
        const QString pioneer = pathToQString(stick.pioneer);
        const QString libraryId = registry->libraryIdForPath(pioneer);
        LibraryEditSession *session = registry->openSession(libraryId, QStringLiteral("STICK18C"), pioneer, QString());
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        check(session->stage(std::make_unique<DeletePendingFilesChange>(pioneer, std::vector<PendingDeletion>{ticked})),
              "18, both listed: staged");
        session->save();
        const QString notes = waitForSave(finished).value("notes").toString();
        check(fs::exists(seabass::pathFromUtf8(other)) && listed(stick) == std::set<std::string>{other},
              "18, both listed: the file stays, and stays listed");
        check(notes.contains(QStringLiteral("Free Up Space still lists it.")) && !notes.contains(QStringLiteral("Clean Up")),
              "18, both listed: the summary names the page that shows it: " + notes.toStdString());
        registry->closeSession(libraryId);
    }

    // Case 19 (#501): the same of a kept original analysis, listed as one of
    // a track that is gone: its track is there, so the only copy stays.
    {
        const Stick stick = freshStick(scratch, "STICK19");
        plantFile(stick.root / "Contents" / seabass::pathFromUtf8("Caf\xc3\xa9.mp3"));
        const fs::path keptDir = seabass::infrastructure::paths::stickKeptRekordboxAnalysisDir(stick.root);
        for (const char *name : {"k1", "k2", "k3"}) {
            writeText(keptDir / (std::string(name) + ".tsv.gz"), "entry");
            writeText(keptDir / (std::string(name) + ".seabass.tsv"), "record");
        }
        std::vector<seabass::gui::KeptAnalysisToRemove> entries;
        for (const auto &[name, track] : {std::pair<std::string, std::string>{"k1", "/Contents/Cafe\xcc\x81.mp3"},
                                          std::pair<std::string, std::string>{"k2", "/Contents/The\xcc\x81.mp3"},
                                          // Only a capital: Linux may open neither for the other.
                                          std::pair<std::string, std::string>{"k3", "/Contents/CAF\xc3\x89.mp3"}}) {
            seabass::gui::KeptAnalysisToRemove remove;
            remove.kind = QStringLiteral("rekordbox");
            remove.gone = true;
            remove.info.file = seabass::pathToUtf8(keptDir / (name + ".tsv.gz"));
            remove.info.record = seabass::pathToUtf8(keptDir / (name + ".seabass.tsv"));
            remove.info.bytes = 100;
            remove.info.readable = true;
            remove.info.trackFile = track;
            entries.push_back(remove);
        }
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<seabass::gui::RemoveKeptAnalysisChange>(pioneer, QString(), entries);
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        seabass::gui::SaveContext ctx(token, quiet, [](const QString &) {}, pioneer, QString());
        int listings = 0;
        seabass::infrastructure::paths::setFolderListingRuleForTesting([&](const fs::path &folder, std::set<std::string> &) {
            listings += folder.filename() == "Contents" ? 1 : 0;
        });
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        seabass::infrastructure::paths::setFolderListingRuleForTesting({});
        check(listings == 1, "19: the folder is listed once for all of them: " + std::to_string(listings));
        check(result.error.isEmpty(), "19: no error: " + result.error.toStdString());
        check(fs::exists(keptDir / "k1.tsv.gz") && fs::exists(keptDir / "k1.seabass.tsv"),
              "19: the kept analysis of a track that is there stays");
        check(!fs::exists(keptDir / "k2.tsv.gz"), "19: that of a track that is gone goes");
        check(fs::exists(keptDir / "k3.tsv.gz") && fs::exists(keptDir / "k3.seabass.tsv"),
              "19: nor does that of one whose accented letter is a capital");
        check(change->unitsSkipped() == 2, "19: two counted skipped");
    }
#endif

    // R2 of the Round 2 review: a kept file listed as damaged is read again
    // right before it is removed, which cannot be undone.
    for (const char *now : {"damaged", "readable", "unreadable"}) {
        const std::string what = std::string("17 ") + now + ": ";
        const Stick stick = freshStick(scratch, std::string("STICK17") + now);
        const fs::path entry = seabass::infrastructure::paths::stickKeptEngineAnalysisDir(stick.root) / "k1.tsv";
        writeText(entry, "no entry at all");
        seabass::gui::KeptAnalysisToRemove remove;
        remove.kind = QStringLiteral("engine");
        remove.info.file = seabass::pathToUtf8(entry);
        remove.info.bytes = 100;
        remove.info.damaged = true;
        if (std::string(now) == "readable") {
            seabass::application::KeptEngineAnalysis good;
            good.pathKey = "/contents/looped.mp3";
            good.trackFile = "/Contents/looped.mp3";
            const std::string text = seabass::infrastructure::local::serializeKeptEngineAnalysis(good);
            check(seabass::infrastructure::local::parseKeptEngineAnalysis(text).status
                      == seabass::application::KeptEngineAnalysisLookup::Status::Found,
                  what + "the entry written is a good one");
            writeText(entry, text);
        } else if (std::string(now) == "unreadable" && !seabass::testing::makeUnlookable(entry)) {
            continue;
        }
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<seabass::gui::RemoveKeptAnalysisChange>(
            pioneer, QString(), std::vector<seabass::gui::KeptAnalysisToRemove>{remove});
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        seabass::gui::SaveContext ctx(token, quiet, [](const QString &) {}, pioneer, QString());
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        const QString notes = result.notes.join(QLatin1Char('\n'));
        const bool stays = fs::exists(fs::symlink_status(entry));
        check(result.error.isEmpty(), what + "no error: " + result.error.toStdString());
        if (std::string(now) == "damaged") {
            check(!stays && change->unitsSkipped() == 0, what + "still damaged, so removed: " + notes.toStdString());
            continue;
        }
        check(stays, what + "the kept file stays: " + notes.toStdString());
        check(change->unitsSkipped() == 1, what + "counted skipped");
        check(notes.contains(QStringLiteral("1 kept original analysis was left alone"))
                  && notes.contains(QStringLiteral("k1.tsv")),
              what + "the summary names the file: " + notes.toStdString());
    }

    // Case 14: a library's folder without its database, beside a library
    // that can be read: with none at all nothing is ever deleted.
    for (const std::string bare : {"Engine Library", "PIONEER/rekordbox", "Engine Library, empty", "PIONEER/rekordbox, empty",
                                   "one database"}) {
        const std::string what = "14, " + bare + ": ";
        const Stick stick = freshStick(scratch, "STICK14");
        const std::string orphan = plantFile(stick.root / "Contents" / "orphan.mp3");
        PendingDeletionManifest(seabass::pathToUtf8(stick.manifest), seabass::pathToUtf8(stick.root)).append(entryFor(orphan));
        const bool leftover = bare == "Engine Library" || bare == "PIONEER/rekordbox";
        if (bare == "one database") {
            fs::remove(stick.pioneer / "rekordbox" / "exportLibrary.db");
        } else {
            const fs::path folder = bare.starts_with("Engine") ? stick.root / "Engine Library" : stick.pioneer / "rekordbox";
            fs::remove_all(folder);
            fs::create_directories(folder / "Database2");
            if (bare.starts_with("PIONEER")) {
                fs::copy(seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "one_stick_two_catalogs"
                             / "engine",
                         stick.root / "Engine Library", fs::copy_options::recursive);
            }
            if (leftover) {
                plantFile(folder / "Database2" / "left.txt");
            }
        }
        const QString pioneer = pathToQString(stick.pioneer);
        auto change = std::make_shared<DeletePendingFilesChange>(
            pioneer, std::vector<PendingDeletion>{entryFor(orphan)},
            seabass::gui::stickLibrariesPresent(pioneer.toStdString()));
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        seabass::gui::SaveContext ctx(token, quiet, [](const QString &) {}, pioneer, QString());
        const auto result = seabass::gui::runSaveLoop({change}, ctx);
        const QString notes = result.notes.join(QLatin1Char('\n'));
        check(result.error.isEmpty(), what + "no error: " + result.error.toStdString());
        if (!leftover) {
            check(!fs::exists(seabass::pathFromUtf8(orphan)), what + "the file is deleted: " + notes.toStdString());
            continue;
        }
        check(fs::exists(seabass::pathFromUtf8(orphan)) && listed(stick) == std::set<std::string>{orphan},
              what + "the file stays, on the stick and in the list");
        check(notes.contains(QStringLiteral("No file was deleted")) && notes.contains(QString::fromStdString(bare)),
              what + "the note says so and names the folder: " + notes.toStdString());
        check(notes.contains(QStringLiteral("remove the folder"))
                  && notes.contains(QStringLiteral("Engine Library/Music")) == (bare == "Engine Library"),
              what + "and the way out: " + notes.toStdString());
    }

    fs::remove_all(scratch);
    std::cout << "free_up_space_save_test: "
              << (failures > 0 ? std::to_string(failures) + " FAILED" : std::string("all passed")) << "\n";
    return failures > 0 ? 1 : 0;
}
