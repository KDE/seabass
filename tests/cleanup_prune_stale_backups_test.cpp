// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Free Up Space's old backups through CleanupController and the stick's
// real edit session (#388), against a stick built in scratch with records
// FilesystemBackupStore itself made: the staleBackups listing, a tick
// staging PruneStaleBackupsChange and Save writing it, a cancel between
// two records, a record the filesystem will not delete, the summary for
// each, and the stick's log.
//
// The live session is a real LibraryEditSession whose last save is two
// records: opened over an interrupted save's note naming them, which it
// adopts the way it does after a pull, and the note then cleared, as a
// save that finishes clears it.
//
// - case 1 (listing): every automatic record of an earlier save, oldest
//   first; not the user's own, not the live session's.
// - case 2 (removal): the ticked ones go at Save, one log line each,
//   none for the others; the save's own backup holds the list of files
//   waiting to be deleted, so the live session's two records are the
//   save before the last now, and listed.
// - case 3 (cancel): a cancel asked for as the first record goes stops
//   before the second: one gone, the rest whole and counted skipped.
// - case 4 (refusal): a record the filesystem will not delete is counted
//   skipped with a note, logged, and left listed; the record after it
//   still goes. On POSIX the record's directory is read-only; on Windows
//   its files are held open with no sharing.
// - case 5 (#79): the session is closed, as leaving its page does, and
//   its last save's records are still neither listed nor deleted.
// - case 6: an unreadable list of files waiting to be deleted is said.
// - case 7: a record stale when its tick staged and the session's last
//   save when Save is pressed survives the Save: what Undo needs is read
//   at Save.
// - case 8: a save note that cannot be read may name any record as one an
//   interrupted save needs: none is listed, and a staged one is not
//   deleted.

#include <QCoreApplication>
#include <QEvent>
#include <QFileSystemWatcher>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariantMap>

#include <algorithm>
#include <cassert>
#include <set>
#include <cerrno>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "application/ports/backup_store.hpp"
#include "gui/cleanup_controller.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/free_up_space_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/logging/file_operation_log.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::application::BackupOrigin;
using seabass::gui::CleanupController;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
using seabass::gui::PruneStaleBackupsChange;
using seabass::gui::pathFromQString;
using seabass::gui::pathToQString;
using seabass::infrastructure::backup::FilesystemBackupStore;
namespace fs = std::filesystem;

namespace
{

const std::string DeletedLine = "cleanup: deleted backup from an earlier save, no longer needed for undo -> ";
const std::string FailedLine = "cleanup: failed to delete backup from an earlier save -> ";

[[noreturn]] void fail(const std::string &why)
{
    std::cerr << "FAIL: " << why << "\n";
    std::exit(1);
}

std::string read(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The messages of the log lines in `text`, timestamp taken off.
std::vector<std::string> messages(const std::string &text)
{
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        // The log is written in text mode, so on Windows its lines end in
        // CRLF, and the file is read here as bytes: the '\r' would otherwise
        // stay on every message and no exact comparison could match.
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        // What the run did, not who did it: the line each run opens the log
        // with (writerLine()) is counted on its own, in case 2.
        const size_t gap = line.find("  ");
        if (gap != std::string::npos && line.substr(gap + 2) != seabass::infrastructure::logging::writerLine()) {
            out.push_back(line.substr(gap + 2));
        }
    }
    return out;
}

int countOf(const std::vector<std::string> &lines, const std::string &message)
{
    int n = 0;
    for (const auto &line : lines) {
        n += line == message ? 1 : 0;
    }
    return n;
}

// Any line at all that names this record.
bool mentions(const std::vector<std::string> &lines, const std::string &id)
{
    for (const auto &line : lines) {
        if (line.size() >= id.size() && line.compare(line.size() - id.size(), id.size(), id) == 0) {
            return true;
        }
    }
    return false;
}

bool whole(const fs::path &backups, const std::string &id)
{
    std::error_code ec;
    const fs::path dir = backups / seabass::pathFromUtf8(id);
    return fs::is_regular_file(dir / ".manifest", ec) && fs::is_regular_file(dir / "backup.zip", ec);
}

bool gone(const fs::path &backups, const std::string &id)
{
    std::error_code ec;
    return !fs::exists(backups / seabass::pathFromUtf8(id), ec);
}

std::vector<std::string> listedIds(const CleanupController &controller)
{
    std::vector<std::string> ids;
    for (const QVariant &entry : controller.staleBackups()) {
        ids.push_back(entry.toMap().value(QStringLiteral("id")).toString().toStdString());
    }
    return ids;
}

void waitForListing(CleanupController &controller, QSignalSpy &listed)
{
    for (int i = 0; i < 300 && controller.listingStaleBackups(); ++i) {
        listed.wait(100);
    }
    if (controller.listingStaleBackups()) {
        fail("the stale-backup listing never landed");
    }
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

std::string join(const std::vector<std::string> &ids)
{
    std::string out;
    for (const auto &id : ids) {
        out += (out.empty() ? "" : ", ") + id;
    }
    return "[" + out + "]";
}

void expectList(const CleanupController &controller, const std::vector<std::string> &expected, const char *what)
{
    const auto ids = listedIds(controller);
    if (ids != expected) {
        fail(std::string(what) + ": listed " + join(ids) + ", expected " + join(expected));
    }
    if (controller.staleBackupCount() != static_cast<int>(expected.size())) {
        fail(std::string(what) + ": staleBackupCount disagrees with the list");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "cleanup_prune_stale_backups_test";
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

    QTemporaryDir stickDir(pathToQString(scratch / "STICK-XXXXXX"));
    assert(stickDir.isValid());
    const fs::path stick = pathFromQString(stickDir.path());
    const fs::path pioneer = stick / "PIONEER";
    const fs::path engine = stick / "Engine Library";
    fs::create_directories(pioneer);
    fs::create_directories(engine / "Database2");
    const fs::path backups = stick / "Seabass" / "backups";
    const fs::path logPath = seabass::infrastructure::paths::stickOperationLog(stick);
    const fs::path covered = stick / "backup-fixture.dat";
    std::ofstream(covered, std::ios::binary) << std::string(4096, 'b');

    FilesystemBackupStore store(seabass::pathToUtf8(backups));
    // Labels rise with the order the records are made in, so two made in
    // the same second still sort oldest first.
    auto automatic = [&](const std::string &label) {
        return store.backup({seabass::pathToUtf8(covered)}, label).id;
    };

    // Case 1: the listing.
    // Arrange: three automatic records from earlier saves, the user's own
    // between them, and the live session's last save of two.
    const std::string a1 = automatic("earlier-a");
    const std::string a2 = automatic("earlier-b");
    const std::string mine =
        store.backup({seabass::pathToUtf8(covered)}, "earlier-mine", BackupOrigin::UserRequested).id;
    const std::string a3 = automatic("earlier-c");
    const std::string l1 = automatic("live-a");
    const std::string l2 = automatic("live-b");
    assert(read(backups / seabass::pathFromUtf8(mine) / ".manifest").find("ORIGIN\tuser\n") != std::string::npos);

    auto *registry = EditSessionRegistry::instance();
    const QString libraryId = registry->libraryIdForPath(pathToQString(engine));
    if (libraryId.isEmpty()) {
        fail("the scratch stick has no library id, so no session can hold its records");
    }
    if (!seabass::infrastructure::backup::noteSaveInProgress(seabass::pathToUtf8(backups), {l1, l2})) {
        fail("the save note could not be written");
    }
    auto *session = registry->openSession(libraryId, QStringLiteral("STICK"), pathToQString(pioneer),
                                          pathToQString(engine));
    seabass::infrastructure::backup::clearSaveInProgress(seabass::pathToUtf8(backups));
    if (session->lastSaveBackupIds() != QStringList{QString::fromStdString(l1), QString::fromStdString(l2)}) {
        fail("the live session does not hold its last save's two records");
    }
    if (!seabass::infrastructure::backup::interruptedSaveRecords(seabass::pathToUtf8(backups)).empty()) {
        fail("the note is still there, so it and not the session would keep the live records");
    }

    CleanupController controller;
    QSignalSpy listed(&controller, &CleanupController::staleBackupsChanged);

    // Act
    controller.loadPendingDeletionsOnly(QStringLiteral("engine"), pathToQString(engine));
    waitForListing(controller, listed);

    // Assert
    expectList(controller, {a1, a2, a3}, "case 1");
    assert(controller.staleBackups().at(0).toMap().value("label").toString() == "earlier-a");
    std::cout << "case 1 (staleBackups lists the earlier saves' automatic records, oldest first; "
                 "not the user's, not the live session's) OK\n";

    // Case 2: the removal, ticked and saved.
    // Arrange
    const std::string logBefore = read(logPath);
    QSignalSpy saved(session, &LibraryEditSession::saveFinished);

    // Act
    if (!controller.setAllStaleBackupsIncluded(true) || controller.staleBackupsIncludedCount() != 3) {
        fail("case 2: ticking every old backup did not stage them");
    }
    if (!session->hasChange(PruneStaleBackupsChange::changeId())) {
        fail("case 2: the ticks staged nothing");
    }
    session->save();
    const QVariantMap removed = waitForSave(saved);

    // Assert
    assert(removed.value("error").toString().isEmpty());
    assert(removed.value("written").toInt() == 3);
    assert(removed.value("total").toInt() == 3);
    assert(removed.value("skipped").toInt() == 0);
    assert(removed.value("owner").toString() == "free-up-space");
    assert(!removed.value("cancelled").toBool());
    if (!removed.value("notes").toString().contains("3 backups from earlier saves, ")
        || !removed.value("notes").toString().contains(" removed for good.")) {
        fail("case 2: the summary does not say what went for good: " + removed.value("notes").toString().toStdString());
    }
    for (const auto &id : {a1, a2, a3}) {
        if (!gone(backups, id)) {
            fail("case 2: " + id + " is still on the stick");
        }
    }
    for (const auto &id : {mine, l1, l2}) {
        if (!whole(backups, id)) {
            fail("case 2: " + id + " was touched");
        }
    }
    const std::string logAfter = read(logPath);
    assert(logAfter.compare(0, logBefore.size(), logBefore) == 0);
    const auto lines = messages(logAfter.substr(logBefore.size()));
    for (const auto &id : {a1, a2, a3}) {
        if (countOf(lines, DeletedLine + id) != 1) {
            fail("case 2: the log does not say once that " + id + " was deleted");
        }
    }
    for (const auto &id : {mine, l1, l2}) {
        if (mentions(lines, id)) {
            fail("case 2: the log names " + id + ", which was not deleted");
        }
    }
    const QStringList lastSave = session->lastSaveBackupIds();
    if (lastSave.isEmpty()) {
        fail("case 2: the save made no backup, so Undo Last Save has nothing");
    }
    // The ticks follow the session: nothing is staged any more.
    waitForListing(controller, listed);
    if (controller.staleBackupsIncludedCount() != 0) {
        fail("case 2: ticks are left after the save");
    }
    // The live session's last save is this one now: the two records of the
    // save before are of no use to Undo any more.
    expectList(controller, {l1, l2}, "case 2, afterwards");
    std::cout << "case 2 (ticked records go at Save, one log line each; the save before it is old now) OK\n";

    // Case 3: cancelled as the first record goes.
    // Arrange: three more; the change written by the save loop itself,
    // with a context whose status sink asks for the cancel.
    const std::string c1 = automatic("next-a");
    const std::string c2 = automatic("next-b");
    const std::string c3 = automatic("next-c");
    controller.refreshStaleBackups();
    waitForListing(controller, listed);
    expectList(controller, {l1, l2, c1, c2, c3}, "case 3, before");
    // The records this save loop makes itself, outside any session: old
    // as soon as it is done.
    std::vector<std::string> case3Records;
    std::set<std::string> keep;
    for (const QString &id : lastSave) {
        keep.insert(id.toStdString());
    }
    {
        auto change = std::make_shared<PruneStaleBackupsChange>(pathToQString(engine), std::vector<std::string>{c1, c2, c3},
                                                                0, keep);
        seabass::application::CancellationToken token;
        seabass::application::NullProgressReporter quiet;
        seabass::gui::SaveContext ctx(token, quiet,
                                      [&token](const QString &status) {
                                          if (status.startsWith(QStringLiteral("Deleting backup 1 of"))) {
                                              token.cancel();
                                          }
                                      },
                                      pathToQString(pioneer), pathToQString(engine));

        // Act
        auto result = seabass::gui::runSaveLoop({change}, ctx);
        for (const auto &backup : result.backups) {
            case3Records.push_back(backup.id.toStdString());
        }
        // As the save worker does once a save is done: the note naming
        // this save's records goes.
        seabass::infrastructure::backup::clearSaveInProgress(seabass::pathToUtf8(backups));

        // Assert
        assert(result.error.isEmpty());
        if (!gone(backups, c1)) {
            fail("case 3: the first record was not removed");
        }
        for (const auto &id : {c2, c3}) {
            if (!whole(backups, id)) {
                fail("case 3: " + id + " is not whole after the cancel");
            }
        }
        if (change->unitsSkipped() != 2) {
            fail("case 3: the two not reached are not counted skipped");
        }
        if (!result.notes.join(QLatin1Char(' ')).contains("Stopped at your request: 2 backups were not deleted.")) {
            fail("case 3: the note does not say the cancel left two: " + result.notes.join(QLatin1Char(' ')).toStdString());
        }
    }
    controller.refreshStaleBackups();
    waitForListing(controller, listed);
    {
        std::vector<std::string> expected3{l1, l2, c2, c3};
        expected3.insert(expected3.end(), case3Records.begin(), case3Records.end());
        std::sort(expected3.begin(), expected3.end());
        auto listedNow = listedIds(controller);
        std::sort(listedNow.begin(), listedNow.end());
        if (listedNow != expected3) {
            fail("case 3, afterwards: listed " + join(listedNow) + ", expected " + join(expected3));
        }
    }
    std::cout << "case 3 (cancelled after the first record: the rest whole, counted skipped) OK\n";

    // Case 4: a record that will not delete.
    // Arrange: nothing inside c2 can be unlinked, so remove_all() destroys
    // none of it. Both of its files must be refused: remove_all() takes
    // them in directory order, and one deletable file would leave a
    // half-emptied record behind the refusal.
    const fs::path lockedDir = backups / seabass::pathFromUtf8(c2);
#if defined(_WIN32)
    const fs::path heldFiles[2] = {lockedDir / ".manifest", lockedDir / "backup.zip"};
    HANDLE held[2] = {INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    for (int i = 0; i < 2; ++i) {
        held[i] = CreateFileW(heldFiles[i].c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
        if (held[i] == INVALID_HANDLE_VALUE) {
            fail("case 4: could not hold " + seabass::pathToUtf8(heldFiles[i].filename()) + " open");
        }
    }
    auto releaseHold = [&]() {
        for (HANDLE handle : held) {
            CloseHandle(handle);
        }
    };
#else
    // Root ignores the bits, and a run that cannot refuse proves nothing:
    // a failure, not a skip.
    if (::geteuid() == 0) {
        fail("case 4: running as root, a read-only record cannot refuse a delete");
    }
    const fs::perms originalPerms = fs::status(lockedDir).permissions();
    fs::permissions(lockedDir, fs::perms::owner_read | fs::perms::owner_exec);
    auto releaseHold = [&]() { fs::permissions(lockedDir, originalPerms); };
#endif
    const std::string logBeforeRefusal = read(logPath);

    // Act: c2 and c3 ticked, saved.
    {
        const auto rows = listedIds(controller);
        for (int row = 0; row < static_cast<int>(rows.size()); ++row) {
            if ((rows[row] == c2 || rows[row] == c3) && !controller.setStaleBackupIncluded(row, true)) {
                fail("case 4: the ticks were not staged");
            }
        }
    }
    session->save();
    const QVariantMap refused = waitForSave(saved);
    waitForListing(controller, listed);
    releaseHold();

    // Assert
    assert(refused.value("error").toString().isEmpty());
    assert(!refused.value("cancelled").toBool());
    assert(refused.value("written").toInt() == 1);
    assert(refused.value("total").toInt() == 2);
    assert(refused.value("skipped").toInt() == 1);
    if (!refused.value("notes").toString().contains("1 backup could not be deleted and is still on the stick.")) {
        fail("case 4: the summary does not say which one failed: " + refused.value("notes").toString().toStdString());
    }
    if (!whole(backups, c2)) {
        fail("case 4: the refused record is not whole");
    }
    if (!gone(backups, c3)) {
        fail("case 4: the record after the refused one was not deleted");
    }
    const auto refusalLines = messages(read(logPath).substr(logBeforeRefusal.size()));
    assert(countOf(refusalLines, FailedLine + c2) == 1);
    assert(countOf(refusalLines, DeletedLine + c3) == 1);
    const QStringList case4Save = session->lastSaveBackupIds();
    // The save before this one (case 2's) is old now, beside the refused c2.
    std::vector<std::string> expected4{l1, l2};
    for (const QString &id : lastSave) {
        expected4.push_back(id.toStdString());
    }
    expected4.push_back(c2);
    expected4.insert(expected4.end(), case3Records.begin(), case3Records.end());
    std::sort(expected4.begin(), expected4.end());
    auto listedNow = listedIds(controller);
    std::sort(listedNow.begin(), listedNow.end());
    if (listedNow != expected4) {
        fail("case 4, afterwards: listed " + join(listedNow) + ", expected " + join(expected4));
    }
    std::cout << "case 4 (a record the filesystem refuses is counted skipped, logged, and stays listed) OK\n";

    // Case 5 (#79): the session goes, as it does when the page that saved
    // is left, and its last save's records are still not old.
    // Arrange
    registry->closeSession(libraryId);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    if (registry->hasSession(libraryId)) {
        fail("case 5: the session outlived its close, so this case proves nothing");
    }

    // Act
    controller.refreshStaleBackups();
    waitForListing(controller, listed);
    for (const QString &id : case4Save) {
        for (const auto &shown : listedIds(controller)) {
            if (shown == id.toStdString()) {
                fail("case 5: " + shown + ", the last save's, is listed once its session went");
            }
        }
    }
    if (!controller.setAllStaleBackupsIncluded(true)) {
        fail("case 5: the ticks were not staged");
    }
    LibraryEditSession *again = registry->sessionFor(libraryId);
    QSignalSpy savedAgain(again, &LibraryEditSession::saveFinished);
    again->save();
    const QVariantMap afterLeaving = waitForSave(savedAgain);

    // Assert
    assert(afterLeaving.value("error").toString().isEmpty());
    if (!gone(backups, c2)) {
        fail("case 5: the earlier record was not deleted");
    }
    for (const QString &id : case4Save) {
        if (!whole(backups, id.toStdString())) {
            fail("case 5: " + id.toStdString() + ", the last save's, was deleted once its session went");
        }
    }
    std::cout << "case 5 (the last save's records are kept once its session has gone) OK\n";

    // Case 7: what Undo needs is read at Save, not when the tick staged.
    // The records of the last save (case 5's, the session's now), staged
    // for pruning as if they were stale when the tick staged them (keep
    // empty), survive the Save, counted skipped, with a note.
    {
        // Arrange
        const QStringList needed = again->lastSaveBackupIds();
        if (needed.isEmpty()) {
            fail("case 7: the session has no last save, so this case proves nothing");
        }
        std::vector<std::string> ids;
        for (const QString &id : needed) {
            ids.push_back(id.toStdString());
        }
        QSignalSpy savedNeeded(again, &LibraryEditSession::saveFinished);
        if (!again->stage(std::make_unique<PruneStaleBackupsChange>(pathToQString(engine), ids, 0,
                                                                     std::set<std::string>{}))) {
            fail("case 7: not staged");
        }

        // Act
        again->save();
        const QVariantMap kept = waitForSave(savedNeeded);

        // Assert
        for (const std::string &id : ids) {
            if (!whole(backups, id)) {
                fail("case 7: a record Undo Last Save needs at Save was deleted");
            }
        }
        if (kept.value("written").toInt() != 0 || kept.value("skipped").toInt() != static_cast<int>(ids.size())) {
            fail("case 7: not counted skipped");
        }
        if (!kept.value("notes").toString().contains("kept, because Undo Last Save may need")) {
            fail("case 7: the note does not say why: " + kept.value("notes").toString().toStdString());
        }
        std::cout << "case 7 (records Undo needs at Save, though stale when staged, survive the Save) OK\n";
    }

    // Case 8: a save note that is there and cannot be read is not "no save is unfinished".
    {
        // Arrange: an old record, listed while there is no note; then a note of zeros.
        const std::string old = automatic("earlier-note");
        automatic("after-note-a");
        automatic("after-note-b");
        controller.refreshStaleBackups();
        waitForListing(controller, listed);
        bool wasListed = false;
        for (const auto &shown : listedIds(controller)) {
            wasListed = wasListed || shown == old;
        }
        if (!wasListed) {
            fail("case 8: the old record is not listed without a note, so this case proves nothing");
        }
        const fs::path note = seabass::infrastructure::backup::interruptedSaveNote(seabass::pathToUtf8(backups));
        std::ofstream(note, std::ios::binary) << std::string(32, '\0');

        // Act
        controller.refreshStaleBackups();
        waitForListing(controller, listed);

        // Assert
        if (!listedIds(controller).empty()) {
            fail("case 8: records listed for deletion while the save note cannot be read: " + join(listedIds(controller)));
        }

        // Act: staged while it looked stale, saved with the note unreadable.
        LibraryEditSession *session8 = registry->sessionFor(libraryId);
        QSignalSpy saved8(session8, &LibraryEditSession::saveFinished);
        if (!session8->stage(std::make_unique<PruneStaleBackupsChange>(pathToQString(engine),
                                                                       std::vector<std::string>{old}, 0,
                                                                       std::set<std::string>{}))) {
            fail("case 8: not staged");
        }
        session8->save();
        const QVariantMap unread = waitForSave(saved8);

        // Assert
        if (!whole(backups, old)) {
            fail("case 8: a record was deleted while the save note could not be read");
        }
        if (!unread.value("notes").toString().contains("No backup was deleted")) {
            fail("case 8: the save does not say nothing was deleted: " + unread.value("notes").toString().toStdString());
        }
        fs::remove(note);
        std::cout << "case 8 (an unreadable save note: nothing listed, nothing deleted) OK\n";
    }

    // Case 6: a list of files waiting to be deleted that is there and cannot be read is not an empty list.
    // Arrange: the manifest's place holds a folder, which no read of a file can get through.
    {
        const fs::path manifest = seabass::infrastructure::paths::stickPendingDeletions(pathFromQString(pathToQString(engine)).parent_path());
        fs::remove_all(manifest);
        fs::create_directories(manifest);

        // Act
        controller.refreshPendingDeletions();

        // Assert: said, not shown as "nothing waits".
        if (controller.errorMessage().isEmpty()) {
            fail("case 6: an unreadable list of files waiting to be deleted came out as an empty one, with no word");
        }
        assert(controller.errorMessage().contains("waiting to be deleted"));
        fs::remove_all(manifest);
        std::cout << "case 6 (an unreadable list of pending deletions is said, not shown as empty) OK\n";
    }

    std::cout << "cleanup_prune_stale_backups_test: all passed\n";
    return 0;
}
