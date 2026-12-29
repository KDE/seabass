// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The replug finds the save that was interrupted (#48, #308): LibraryEditSession::adoptInterruptedSave().
//
// A save that never finished leaves the note of its backup records in the stick's backups folder. A session
// opened on the stick later (the replug) adopts the records that can still be restored from, offers Undo, and
// the undo puts every file back. Driven through the real session over a scratch stick:
//
// - case 1: two records and a note, then the files changed as the save did: opening the session offers Undo,
//   says it is an interrupted save, holds both records, each with the stick's root; undoLastSave() puts the
//   files back and takes the offer away.
// - case 2: a record the save was still writing when the stick went (named in the note, not restorable) is
//   not adopted; the one whole record is.
// - case 3: no note, no offer.
// - case 4: something was written on the stick while the offer stands here (#600), before the question or
//   between it and the yes. The note names another save: the press refuses, and the offer goes. No note: it
//   asks, and says first that the note is gone; the newer work stays until a yes, and so does the offer.
// - case 5: the files as the cut-off save left them, and the note gone, emptied, garbage, or an older version
//   that names one of the two records: the undo goes through after the question. A note that gives a read
//   error: refused, still offered.
// - case 6: the stick was out (#600): a session kept open and one opened again offer that undo no more when
//   the note names another save, but that one; whatever else became of the note, the offer stays.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTemporaryDir>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/qt_path.hpp"
#include "gui/unfinished_save_check.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using seabass::infrastructure::backup::FilesystemBackupStore;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{
std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

struct Stick
{
    fs::path root;
    fs::path pioneer;
    fs::path backups;
    fs::path pdb;
    fs::path anlz;
    std::string first;
    std::string second;

    explicit Stick(const fs::path &where) : root(where), pioneer(where / "PIONEER"), backups(where / "Seabass" / "backups")
    {
        fs::remove_all(root);
        pdb = pioneer / "rekordbox" / "export.pdb";
        anlz = pioneer / "USBANLZ" / "P001" / "ANLZ0000.EXT";
        write(pdb, "pdb before the save");
        write(anlz, "anlz before the save");
        FilesystemBackupStore store(pathToUtf8(backups), pathToUtf8(root));
        first = store.backup({pathToUtf8(pdb)}, "library-write").id;
        second = store.backup({pathToUtf8(anlz)}, "analysis-write").id;
        write(pdb, "pdb as the interrupted save left it");
        write(anlz, "anlz as the interrupted save left it");
    }
};

// What the registry does when the stick is plugged in again: a session over its libraries.
LibraryEditSession *openOn(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    const QString libraryId = registry->libraryIdForPath(pathToQString(stick.pioneer));
    assert(!libraryId.isEmpty() && "the scratch stick has a library id");
    return registry->openSession(libraryId, QStringLiteral("STICK"), pathToQString(stick.pioneer), QString());
}

void closeOn(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    registry->closeSession(registry->libraryIdForPath(pathToQString(stick.pioneer)));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

// Presses Undo Last Save, or says yes to its question, and waits for what it says.
QVariantMap press(LibraryEditSession *session, bool yes = false)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    if (yes) {
        session->undoLastSaveOverAsked();
    } else {
        session->undoLastSave();
    }
    if (finished.isEmpty()) {
        assert(session->writing() && "the press starts the undo, or answers at once");
        const bool ended = finished.wait(seabass::tests::HangLimitMs);
        assert(ended && "the undo finishes");
    }
    return finished.takeFirst().at(0).toMap();
}

void note(const Stick &stick, const std::vector<std::string> &ids)
{
    const bool written = seabass::infrastructure::backup::noteSaveInProgress(pathToUtf8(stick.backups), ids);
    assert(written && "the note is written");
}
}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "adopt_interrupted_save_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    // SEABASS_ADOPT_CASES ("5 6", say) runs only those cases, for a red check
    // of one: the first that fails ends the test.
    const QStringList only = qEnvironmentVariable("SEABASS_ADOPT_CASES").split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const QString &name : only) {
        assert(QStringList({"0", "1", "2", "3", "4", "5", "6"}).contains(name) && "SEABASS_ADOPT_CASES names a case");
    }
    const auto runs = [&only](const char *name) { return only.isEmpty() || only.contains(QString::fromLatin1(name)); };

    // ---- 0. the look at the note alone, for the start page (#553): no session, nothing written ---------
    if (runs("0")) {
        Stick stick(scratch / "STICK-look");
        const std::string root = pathToUtf8(stick.root);
        const fs::path note = seabass::infrastructure::backup::interruptedSaveNote(pathToUtf8(stick.backups));
        const auto state = [&] { return UnfinishedSaveCheck::findingOf(root).state; };
        const auto noted = [&](const std::vector<std::string> &ids) {
            assert(seabass::infrastructure::backup::noteSaveInProgress(pathToUtf8(stick.backups), ids));
        };
        assert(state().isEmpty() && "no note");
        noted({"gone"});
        assert(state().isEmpty() && "nothing left to put back");
        noted({"gone", stick.first});
        assert(state() == "unfinished");
        UnfinishedSaveCheck check;
        const auto lookedAt = [&](UnfinishedSaveCheck &by, const char *stickId) {
            QSignalSpy answer(&by, &UnfinishedSaveCheck::looked);
            by.look(pathToQString(stick.root), QString::fromLatin1(stickId));
            assert(answer.wait(seabass::tests::HangLimitMs));
            return answer.takeFirst().at(1).toString();
        };
        assert(lookedAt(check, "id") == "unfinished");
        assert(fs::exists(note) && "only looked at");

        // While a save runs, here or on the command line, which take the
        // stick's write lock both, the note is no finding.
        const fs::path lockPath = pathFromUtf8(seabass::infrastructure::backup::writeLockPathForBackupDir(pathToUtf8(stick.backups)));
        fs::remove(lockPath);
        assert(state() == "unfinished");
        assert(!fs::exists(lockPath) && "no lock file is made by looking");
        {
            seabass::infrastructure::backup::StickWriteLock writing(lockPath);
            assert(state() == "busy");
        }
        assert(state() == "unfinished");

        // What did not finish and can be put back is told until it is.
        check.putAway(pathToQString(stick.root));
        assert(lookedAt(check, "id") == "unfinished");

        // The backup it names is there and does not read: not "nothing".
        const fs::path manifest = stick.backups / pathFromUtf8(stick.first) / ".manifest";
        assert(fs::exists(manifest));
        write(manifest, "damaged");
        assert(state() == "unknown");
        fs::remove(manifest);
        assert(state() == "unknown" && "what is left of it is not gone");
        fs::remove_all(manifest.parent_path());
        assert(state().isEmpty());

        // One that cannot be read can be put away: for that stick, over a
        // restart, until it is another note.
        write(note, "no end of line");
        assert(lookedAt(check, "id") == "unknown" && "a note that cannot be read is not none");
        check.putAway(pathToQString(stick.root));
        assert(lookedAt(check, "id").isEmpty());
        {
            UnfinishedSaveCheck next;
            assert(lookedAt(next, "id").isEmpty() && "kept over a restart");
            assert(lookedAt(next, "another stick") == "unknown");
        }
        write(note, "no end of it");
        assert(lookedAt(check, "id") == "unknown" && "another note");

        const std::string gone = pathToUtf8(scratch / "no-such-stick");
        assert(UnfinishedSaveCheck::findingOf(gone).state.isEmpty());
        assert(!fs::exists(scratch / "no-such-stick"));
    }

    // ---- 1. two records and a note: Undo is offered, and puts the files back -------------------------
    if (runs("1")) {
        Stick stick(scratch / "STICK-one");
        assert(seabass::infrastructure::backup::noteSaveInProgress(pathToUtf8(stick.backups), {stick.first, stick.second}));
        LibraryEditSession *session = openOn(stick);
        assert(session->canUndo() && "an interrupted save offers Undo on the replug");
        assert(session->interruptedSave() && "and says it is one that did not finish");
        const auto &records = session->lastSaveBackups();
        assert(records.size() == 2);
        for (const UndoableBackup &record : records) {
            assert(pathFromQString(record.backupDir) == stick.backups);
            assert(pathFromQString(record.stickRoot) == stick.root && "each record carries the root of its stick");
        }
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->undoLastSave();
        assert(finished.wait(seabass::tests::HangLimitMs) && "the undo finishes");
        QVariantMap summary = finished.takeFirst().at(0).toMap();
        // Found on the stick, nothing proves the files are Seabass's own
        // except those already as the undo ends on them: one question,
        // then the undo (#413).
        if (!summary.value("undoQuestion").toString().isEmpty()) {
            assert(summary.value("undoQuestion").toString().contains("Seabass can't tell whether"));
            session->undoLastSaveOverAsked();
            assert(finished.wait(seabass::tests::HangLimitMs) && "the undo after the yes finishes");
            summary = finished.takeFirst().at(0).toMap();
        }
        assert(summary.value("error").toString().isEmpty());
        assert(read(stick.pdb) == "pdb before the save" && read(stick.anlz) == "anlz before the save");
        assert(!session->canUndo() && "the offer is gone once it is undone");
        closeOn(stick);
        std::cout << "case 1 (the replug offers Undo of the interrupted save, and the undo puts the files back) OK\n";
    }

    // ---- 2. a record named in the note and gone: Undo refuses, nothing restored -----------------------
    // The note names a record only once its manifest is written
    // (SaveContext::noteSaveInProgress() runs after the record is made), so
    // one it names and that is not there went since. Taking back the rest
    // would undo half the save and call it done.
    if (runs("2")) {
        Stick stick(scratch / "STICK-two");
        assert(seabass::infrastructure::backup::noteSaveInProgress(pathToUtf8(stick.backups),
                                                                    {stick.first, "20990101T000000-gone-since", stick.second}));
        LibraryEditSession *session = openOn(stick);
        assert(session->canUndo());
        assert(session->lastSaveBackups().size() == 3 && "every record the note names is taken up");
        const std::string pdbBefore = read(stick.pdb);
        const std::string anlzBefore = read(stick.anlz);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->undoLastSave();
        assert(finished.wait(seabass::tests::HangLimitMs) && "the undo finishes");
        const QString error = finished.takeFirst().at(0).toMap().value("error").toString();
        std::cout << "  case 2 said: " << error.toStdString() << "\n";
        assert(error.contains(QStringLiteral("20990101T000000-gone-since")) && "it names the record gone");
        assert(read(stick.pdb) == pdbBefore && read(stick.anlz) == anlzBefore && "and restores nothing");
        closeOn(stick);
        std::cout << "case 2 (a record named in the note that is not on the stick: Undo refuses) OK\n";
    }

    // ---- 3. no note, no offer ---------------------------------------------------------------------------------
    if (runs("3")) {
        Stick stick(scratch / "STICK-three");
        LibraryEditSession *session = openOn(stick);
        assert(!session->canUndo() && !session->interruptedSave() && "a stick with no note offers no Undo");
        closeOn(stick);
        std::cout << "case 3 (no note, no offer) OK\n";
    }

    // ---- 4. written on since: another save's note refuses, a missing one asks (#600) ------------------
    int round = 0;
    for (const bool savedOver : {false, true}) {
        if (!runs("4")) {
            break;
        }
        for (const bool afterTheQuestion : {false, true}) {
            Stick stick(scratch / ("STICK-four-" + std::to_string(++round)));
            note(stick, {stick.first, stick.second});
            LibraryEditSession *session = openOn(stick);
            assert(session->canUndo() && session->interruptedSave());
            if (afterTheQuestion) {
                const QString asked = press(session).value("undoQuestion").toString();
                assert(!asked.isEmpty() && !asked.contains(QStringLiteral("note")) && "it asks first");
                assert(session->canUndo());
            }
            // There: that save undone and another one finished, or another
            // one made over it and cut off in turn.
            write(stick.pdb, "pdb of newer work");
            write(stick.anlz, "anlz of newer work");
            if (savedOver) {
                FilesystemBackupStore store(pathToUtf8(stick.backups), pathToUtf8(stick.root));
                note(stick, {store.backup({pathToUtf8(stick.pdb)}, "another-save").id});
            } else {
                seabass::infrastructure::backup::clearSaveInProgress(pathToUtf8(stick.backups));
            }
            const QVariantMap said = press(session, afterTheQuestion);
            const QString error = said.value("error").toString();
            const QString question = said.value("undoQuestion").toString();
            std::cout << "  case 4 said: " << error.toStdString() << question.toStdString() << "\n";
            assert(read(stick.pdb) == "pdb of newer work" && read(stick.anlz) == "anlz of newer work");
            if (savedOver) {
                assert(question.isEmpty() && "no question a yes could answer");
                assert(error.contains(QStringLiteral("did not restore anything"))
                       && error.contains(QStringLiteral("something else was saved on"))
                       && error.contains(QStringLiteral("open the stick again")) && "what, why and what next");
                assert(!session->canUndo() && !session->interruptedSave() && "and it is not offered any more");
            } else {
                assert(question.startsWith(QStringLiteral("Seabass's note of the save to be undone is no longer on the stick."))
                       && question.contains(QStringLiteral("choose Leave as it is")));
                session->declineUndoQuestion();
                assert(read(stick.pdb) == "pdb of newer work" && read(stick.anlz) == "anlz of newer work");
                assert(session->canUndo() && session->interruptedSave() && "still offered");
            }
            closeOn(stick);
        }
    }
    std::cout << (runs("4") ? "" : "not run: ") << "case 4 (another save's note refuses, a missing one asks, newer work stays) OK\n";

    // ---- 5. the note lost or damaged, the files as the cut-off save left them: undone --------------------
    enum class Note { Same, WithTheCopyOfAnUndo, Older, Gone, Empty, Zeros, Text, Other };
    const auto becomes = [](const Stick &stick, Note then) {
        const fs::path file = seabass::infrastructure::backup::interruptedSaveNote(pathToUtf8(stick.backups));
        const std::string was = read(file);
        std::string other;
        switch (then) {
        case Note::Same:
            break;
        case Note::WithTheCopyOfAnUndo:
            write(file, was + "20990101T000000-copy-of-an-undo\n");
            break;
        case Note::Older:
            note(stick, {stick.first});
            break;
        case Note::Gone:
            fs::remove(file);
            break;
        case Note::Empty:
            write(file, "");
            break;
        case Note::Zeros:
            write(file, std::string(was.size(), '\0'));
            break;
        case Note::Text:
            write(file, "what was in that place before\n");
            break;
        case Note::Other: {
            FilesystemBackupStore store(pathToUtf8(stick.backups), pathToUtf8(stick.root));
            other = store.backup({pathToUtf8(stick.pdb)}, "another-save").id;
            note(stick, {other});
            break;
        }
        }
        return other;
    };
    round = 0;
    for (const Note then : {Note::WithTheCopyOfAnUndo, Note::Older, Note::Gone, Note::Empty, Note::Zeros, Note::Text}) {
        if (!runs("5")) {
            break;
        }
        Stick stick(scratch / ("STICK-five-" + std::to_string(++round)));
        note(stick, {stick.first, stick.second});
        LibraryEditSession *session = openOn(stick);
        becomes(stick, then);
        QVariantMap said = press(session);
        const QString question = said.value("undoQuestion").toString();
        std::cout << "  case 5." << round << " said: " << question.toStdString() << said.value("error").toString().toStdString() << "\n";
        // After a restart nothing proves the files are Seabass's own (#413).
        assert(!question.isEmpty() && session->canUndo());
        assert(question.contains(QStringLiteral("no longer on the stick")) == (then == Note::Gone));
        assert(question.contains(QStringLiteral("can't be read any more"))
               == (then == Note::Empty || then == Note::Zeros || then == Note::Text));
        said = press(session, true);
        assert(said.value("undoQuestion").toString().isEmpty() && said.value("error").toString().isEmpty());
        assert(read(stick.pdb) == "pdb before the save" && read(stick.anlz) == "anlz before the save");
        assert(!session->canUndo());
        closeOn(stick);
    }
    if (runs("5")) {
        Stick stick(scratch / "STICK-five-error");
        note(stick, {stick.first, stick.second});
        LibraryEditSession *session = openOn(stick);
        const std::string file = pathToUtf8(seabass::infrastructure::backup::interruptedSaveNote(pathToUtf8(stick.backups)));
        seabass::infrastructure::fileIsUnreadableForTesting() = [file](const std::string &path) { return path == file; };
        const QVariantMap said = press(session);
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        const QString error = said.value("error").toString();
        std::cout << "  case 5 said: " << error.toStdString() << "\n";
        assert(said.value("undoQuestion").toString().isEmpty());
        assert(error.contains(QStringLiteral("could not read its note")) && error.contains(QStringLiteral("plug it in again")));
        assert(read(stick.pdb) == "pdb as the interrupted save left it");
        assert(session->canUndo() && session->interruptedSave() && "still offered");
        closeOn(stick);
    }
    std::cout << (runs("5") ? "" : "not run: ") << "case 5 (a note lost, damaged or older takes no undo away; a read error waits) OK\n";

    // ---- 6. the stick was out: only another save's note takes the offer away (#600) ---------------------
    round = 0;
    for (const bool closed : {false, true}) {
        if (!runs("6")) {
            break;
        }
        for (const Note then : {Note::Same, Note::Older, Note::Gone, Note::Empty, Note::Text, Note::Other}) {
            Stick stick(scratch / ("STICK-six-" + std::to_string(++round)));
            note(stick, {stick.first, stick.second});
            LibraryEditSession *session = openOn(stick);
            assert(session->canUndo() && session->interruptedSave());
            if (closed) {
                closeOn(stick);
            } else {
                session->setStickPresent(false, QString());
                assert(session->canUndo() && "a stick that is out takes no offer away");
            }
            const std::string other = becomes(stick, then);
            if (closed) {
                session = openOn(stick);
            } else {
                session->setStickPresent(true, QStringLiteral("hardware"));
            }
            const auto &records = session->lastSaveBackups();
            assert(session->canUndo() && session->interruptedSave());
            if (then == Note::Other) {
                assert(records.size() == 1 && records.front().id.toStdString() == other && "the save noted now is offered");
            } else {
                assert(records.size() == 2 && records.front().id.toStdString() == stick.first && "that save still is");
            }
            closeOn(stick);
        }
    }
    std::cout << (runs("6") ? "" : "not run: ") << "case 6 (the stick was out: only another save's note takes the offer away) OK\n";

    std::cout << "adopt_interrupted_save_test: all passed\n";
    return 0;
}
