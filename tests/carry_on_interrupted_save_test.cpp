// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A save cut off by a pulled stick, then Save pressed again (#232 S5).
//
// The pull stops the save in the middle of its writes, and the rollback
// cannot run either: the stick is gone. What was written stays written,
// the changes stay staged, and the save's backups and its note stay on the
// stick. Saving the staged changes on top of that half-write would apply
// them twice where they had already landed, and the three formats would
// disagree. So once the stick is back, Save first puts back what the
// interrupted save wrote, from its backups, checks the stick, and only
// then saves the changes again.
//
// Driven through the real session over a scratch stick. One change writes
// a line to three stand-ins, one per format; the pull is a write error
// (EIO) from the second stand-in on, for the change and for its rollback.
//
// - case 1: pulled, back, plain Save: each stand-in carries the line once.
// - case 2: back, but the restore fails too: nothing more is written, the
//   change stays staged and the interrupted save is still offered.
// - case 3: back, the restore runs, the check finds a damaged m.db: the
//   change is not saved again and stays staged; the stand-ins are as they
//   were before the first save.
// - case 4: a second Save while the first is running is not a second save.
// - case 5: a save nobody asked about (no Carry On pressed, a background
//   save) is refused and writes nothing.
// - case 6: the stick changed since: a file the cut-off save wrote is
//   different. Refused, the file named, nothing written; Discard then
//   leaves nothing to carry on with.
// - case 7: the note now names other records: refused, nothing written.
// - case 8: the note is gone (undone elsewhere): nothing put back, saved.
// - case 9: a save in two halves cut off in its second: only the second
//   half is put back, the first stays saved.
// - case 10: byte for byte: every file the cut-off save touched, in each
//   format's folder, is as before it, and the files it made are gone.
// - case 11: Cancel during the check ends at once.
// - case 12: a check that does not answer in time ends the save.
// - case 13: Save All from the quit dialog: refused unless asked, carried
//   on when the dialog said so.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QString>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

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

const std::string Before = "before\n";
const std::string Line = "the change\n";

// While set, every durable write fails as on a stick that is gone.
std::atomic<bool> pulled{false};

// Appends a line to each stand-in in turn; the pull comes after the
// first has landed. Files it creates come first, and are gone again
// after a restore.
class LineChange : public PendingChange
{
public:
    LineChange(std::vector<std::string> files, bool pullAfterFirst, std::string line = Line,
               QString id = QStringLiteral("test:line"), bool reshapesTree = false,
               std::vector<std::string> creates = {})
        : m_files(std::move(files)), m_pullAfterFirst(pullAfterFirst), m_line(std::move(line)), m_id(std::move(id)),
          m_reshapesTree(reshapesTree), m_creates(std::move(creates))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("write the line"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    bool reshapesPlaylistTree() const override { return m_reshapesTree; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const auto &file : m_creates) {
            targets.push_back({file, "carry-on-test", true});
        }
        for (const auto &file : m_files) {
            targets.push_back({file, "carry-on-test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override
    {
        for (const auto &file : m_creates) {
            if (!infrastructure::writeFileDurablyAtomic(file, "made by the save\n")) {
                return ChangeOutcome::failure(QStringLiteral("could not make ") + QString::fromStdString(file));
            }
        }
        bool first = true;
        for (const auto &file : m_files) {
            if (!first && m_pullAfterFirst) {
                // Once: saved again, the same change runs on a stick that is there.
                pulled = true;
                m_pullAfterFirst = false;
            }
            first = false;
            if (!infrastructure::writeFileDurablyAtomic(file, read(pathFromUtf8(file)) + m_line)) {
                return ChangeOutcome::failure(QStringLiteral("could not write ") + QString::fromStdString(file));
            }
        }
        return ChangeOutcome::success();
    }

private:
    std::vector<std::string> m_files;
    bool m_pullAfterFirst;
    std::string m_line;
    QString m_id;
    bool m_reshapesTree;
    std::vector<std::string> m_creates;
};

struct Stick
{
    fs::path root;
    fs::path pioneer;
    fs::path engine;
    std::vector<fs::path> standIns;

    explicit Stick(const fs::path &where) : root(where), pioneer(where / "PIONEER"), engine(where / "Engine Library")
    {
        fs::remove_all(root);
        standIns = {pioneer / "rekordbox" / "stand-in-pdb", pioneer / "rekordbox" / "stand-in-onelibrary",
                    engine / "Database2" / "stand-in-engine"};
        for (const auto &file : standIns) {
            write(file, Before);
        }
    }
    std::vector<std::string> files() const
    {
        std::vector<std::string> out;
        for (const auto &file : standIns) {
            out.push_back(pathToUtf8(file));
        }
        return out;
    }
    // How many times each stand-in carries the line.
    std::vector<int> lines(const std::string &line = Line) const
    {
        std::vector<int> out;
        for (const auto &file : standIns) {
            const std::string text = read(file);
            int count = 0;
            for (std::size_t at = text.find(line); at != std::string::npos; at = text.find(line, at + 1)) {
                ++count;
            }
            out.push_back(count);
        }
        return out;
    }
    bool asBefore() const
    {
        for (const auto &file : standIns) {
            if (read(file) != Before) {
                return false;
            }
        }
        return true;
    }
};

std::string said(const std::vector<int> &counts)
{
    std::string out;
    for (int count : counts) {
        out += std::to_string(count) + " ";
    }
    return out;
}

QVariantMap finishOne(QSignalSpy &finished)
{
    if (finished.isEmpty() && !finished.wait(60000)) {
        return {{QStringLiteral("error"), QStringLiteral("(not finished)")}};
    }
    return finished.takeFirst().at(0).toMap();
}

// The save pulled after its first write: it ends with an error, the
// rollback could not run, and the session holds the interrupted save.
bool pullMidSave(LibraryEditSession *session, const Stick &stick)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    pulled = false;
    if (!session->stage(std::make_unique<LineChange>(stick.files(), true))) {
        return false;
    }
    session->save();
    const QVariantMap summary = finishOne(finished);
    session->setStickPresent(false, QStringLiteral("hardware"));
    return !summary.value("error").toString().isEmpty() && session->interruptedSave() && session->pendingCount() == 1
           && stick.lines() == std::vector<int>{1, 0, 0};
}

// Save pressed on the page: the question answered with Carry On.
QVariantMap carryOn(LibraryEditSession *session)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->confirmCarryOn();
    session->save();
    return finishOne(finished);
}

QVariantMap undo(LibraryEditSession *session)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->undoLastSave();
    return finishOne(finished);
}

// A check of the stick that waits until the test lets it go.
std::atomic<bool> checkEntered{false};
std::atomic<bool> checkReleased{false};
std::vector<std::string> slowCheck(const std::string &, const std::string &)
{
    checkEntered = true;
    for (int i = 0; i < 1000 && !checkReleased; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return {};
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "carry_on_interrupted_save_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("uuid-S5"), true}; });
    infrastructure::setDurableStepFailureForTests(
        [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
    EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(scratch / "locks"));
    const auto open = [&](const QString &id, const Stick &stick) {
        return registry.openSession(id, QStringLiteral("S5"), pathToQString(stick.pioneer), pathToQString(stick.engine));
    };

    // ---- 1. pulled, back, plain Save: the three agree ------------------------------------------------------
    {
        Stick stick(scratch / "one");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-one"), stick);
        check(pullMidSave(session, stick), "case 1: the pull leaves an interrupted save (lines " + said(stick.lines()) + ")");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        const QVariantMap summary = finishOne(finished);
        check(summary.value("error").toString().isEmpty(),
              "case 1: the save after the return ends well: " + summary.value("error").toString().toStdString());
        check(stick.lines() == std::vector<int>{1, 1, 1},
              "case 1: each stand-in carries the line once, not twice (lines " + said(stick.lines()) + ")");
        check(!session->interruptedSave() && session->pendingCount() == 0, "case 1: nothing interrupted, nothing staged");
        check(session->canUndo(), "case 1: and the save can be undone");
        // Undo Last Save after the carried-on save: back to before both.
        const QVariantMap undone = undo(session);
        check(undone.value("error").toString().isEmpty(),
              "case 1: Undo Last Save ends well: " + undone.value("error").toString().toStdString());
        check(stick.asBefore(), "case 1: and Undo takes the stick back to before the cut-off save (lines "
                                    + said(stick.lines()) + ")");
        std::cout << "case 1 (pulled mid-save, back, plain Save: the three formats agree) done\n";
    }

    // ---- 2. the restore fails too: nothing more is written ---------------------------------------------
    {
        Stick stick(scratch / "two");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-two"), stick);
        check(pullMidSave(session, stick), "case 2: the pull leaves an interrupted save");
        session->setStickPresent(true, QStringLiteral("hardware"));
        pulled = true;  // still nothing can be written
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        const QVariantMap summary = finishOne(finished);
        pulled = false;
        check(!summary.value("error").toString().isEmpty(), "case 2: the save says it could not finish");
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 2: nothing more is written (lines " + said(stick.lines()) + ")");
        check(session->pendingCount() == 1, "case 2: the change stays staged");
        check(session->interruptedSave() && session->canUndo(), "case 2: and the interrupted save is still offered");
        std::cout << "case 2 (the restore fails: nothing more is written, the change stays staged) done\n";
    }

    // ---- 3. the check finds a damaged m.db: the change is not saved again ------------------------------
    {
        Stick stick(scratch / "three");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-three"), stick);
        check(pullMidSave(session, stick), "case 3: the pull leaves an interrupted save");
        pulled = false;
        // What a player, or the pull itself, could have left behind.
        write(stick.engine / "Database2" / "m.db", "not a database at all, only some bytes standing where it was");
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        const QVariantMap summary = finishOne(finished);
        const std::string error = summary.value("error").toString().toStdString();
        check(error.find("m.db") != std::string::npos, "case 3: the save says what it found: " + error);
        check(stick.asBefore(), "case 3: what the interrupted save wrote is put back, nothing new (lines "
                                    + said(stick.lines()) + ")");
        check(session->pendingCount() == 1, "case 3: the change stays staged");
        std::cout << "case 3 (the check finds a problem: the change is not saved again) done\n";
    }

    // ---- 4. a second Save while the first runs is not a second save ------------------------------------
    {
        Stick stick(scratch / "four");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-four"), stick);
        check(pullMidSave(session, stick), "case 4: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        session->save();
        const QVariantMap summary = finishOne(finished);
        check(summary.value("error").toString().isEmpty(), "case 4: the save ends well");
        check(!finished.wait(2000), "case 4: one save, one summary");
        check(stick.lines() == std::vector<int>{1, 1, 1}, "case 4: the line once in each (lines " + said(stick.lines()) + ")");
        std::cout << "case 4 (a second Save while the first runs) done\n";
    }

    // ---- 5. a save nobody asked about is refused -------------------------------------------------------
    {
        Stick stick(scratch / "five");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-five"), stick);
        check(pullMidSave(session, stick), "case 5: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        check(session->saveFinishesInterruptedFirst(), "case 5: the next save carries on first");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        const std::string plain = finishOne(finished).value("error").toString().toStdString();
        check(plain.find("did not finish") != std::string::npos, "case 5: a plain save is refused: " + plain);
        session->saveInBackground();
        const std::string background = finishOne(finished).value("error").toString().toStdString();
        check(background.find("did not finish") != std::string::npos,
              "case 5: a background save is refused: " + background);
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 5: nothing is written (lines " + said(stick.lines()) + ")");
        check(session->pendingCount() == 1 && session->saveFinishesInterruptedFirst(),
              "case 5: the change stays staged, Carry On still offered");
        std::cout << "case 5 (a save nobody asked about is refused) done\n";
    }

    // ---- 6. a file the cut-off save wrote changed since: refused, named --------------------------------
    {
        Stick stick(scratch / "six");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-six"), stick);
        check(pullMidSave(session, stick), "case 6: the pull leaves an interrupted save");
        pulled = false;
        // What a player writing to the stick in between could leave.
        const std::string changed = read(stick.standIns[0]) + "a player wrote this\n";
        write(stick.standIns[0], changed);
        session->setStickPresent(true, QStringLiteral("hardware"));
        const std::string error = carryOn(session).value("error").toString().toStdString();
        check(error.find("stand-in-pdb") != std::string::npos && error.find("stand-in-engine") == std::string::npos,
              "case 6: the save names the changed file, only that one: " + error);
        check(read(stick.standIns[0]) == changed && read(stick.standIns[1]) == Before && read(stick.standIns[2]) == Before,
              "case 6: nothing is written");
        check(session->pendingCount() == 1 && session->saveFinishesInterruptedFirst(),
              "case 6: the change stays staged, the cut-off save still stands");
        session->discard();
        check(session->pendingCount() == 0 && !session->saveFinishesInterruptedFirst(),
              "case 6: Discard leaves nothing to carry on with");
        std::cout << "case 6 (a file changed since: refused, named, nothing written) done\n";
    }

    // ---- 7. the note names other records: refused ------------------------------------------------------
    {
        Stick stick(scratch / "seven");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-seven"), stick);
        check(pullMidSave(session, stick), "case 7: the pull leaves an interrupted save");
        pulled = false;
        const fs::path note = infrastructure::backup::interruptedSaveNote(session->stickBackupDir());
        check(fs::exists(note), "case 7: the note is on the stick");
        write(note, read(note) + "a-record-of-another-save\n");
        session->setStickPresent(true, QStringLiteral("hardware"));
        const std::string error = carryOn(session).value("error").toString().toStdString();
        check(error.find("no longer on the stick as Seabass left it") != std::string::npos,
              "case 7: the save says the backup changed: " + error);
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 7: nothing is written (lines " + said(stick.lines()) + ")");
        check(session->pendingCount() == 1 && !session->saveFinishesInterruptedFirst(),
              "case 7: the change stays staged, nothing left to put back");
        std::cout << "case 7 (the note names other records: refused) done\n";
    }

    // ---- 8. the note is gone, undone elsewhere: nothing put back, saved ---------------------------------
    {
        Stick stick(scratch / "eight");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-eight"), stick);
        check(pullMidSave(session, stick), "case 8: the pull leaves an interrupted save");
        pulled = false;
        // Another computer undid the cut-off save and cleared its note.
        for (const auto &file : stick.standIns) {
            write(file, Before);
        }
        fs::remove(infrastructure::backup::interruptedSaveNote(session->stickBackupDir()));
        session->setStickPresent(true, QStringLiteral("hardware"));
        const QVariantMap summary = carryOn(session);
        check(summary.value("error").toString().isEmpty(),
              "case 8: the save ends well: " + summary.value("error").toString().toStdString());
        check(summary.value("notes").toString().contains(QStringLiteral("dealt with elsewhere")),
              "case 8: and says nothing was put back: " + summary.value("notes").toString().toStdString());
        check(stick.lines() == std::vector<int>{1, 1, 1}, "case 8: the line once in each (lines " + said(stick.lines()) + ")");
        std::cout << "case 8 (the note is gone: nothing put back, saved) done\n";
    }

    // ---- 9. two halves, cut off in the second: the first stays saved -----------------------------------
    {
        Stick stick(scratch / "nine");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-nine"), stick);
        const std::string TreeLine = "the tree edit\n";
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        check(session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:first"))),
              "case 9: the first edit stages");
        check(session->stage(std::make_unique<LineChange>(stick.files(), true, TreeLine, QStringLiteral("test:tree"), true)),
              "case 9: the tree edit stages");
        session->save();
        const QVariantMap cut = finishOne(finished);
        session->setStickPresent(false, QStringLiteral("hardware"));
        check(!cut.value("error").toString().isEmpty() && session->pendingCount() == 1
                  && stick.lines() == std::vector<int>{1, 1, 1} && stick.lines(TreeLine) == std::vector<int>{1, 0, 0},
              "case 9: the first half is in, the second cut off (lines " + said(stick.lines()) + "/ "
                  + said(stick.lines(TreeLine)) + ")");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        const QVariantMap summary = carryOn(session);
        check(summary.value("error").toString().isEmpty(),
              "case 9: the save ends well: " + summary.value("error").toString().toStdString());
        check(stick.lines() == std::vector<int>{1, 1, 1} && stick.lines(TreeLine) == std::vector<int>{1, 1, 1},
              "case 9: the first half stays saved, the second is in once (lines " + said(stick.lines()) + "/ "
                  + said(stick.lines(TreeLine)) + ")");
        check(session->pendingCount() == 0, "case 9: nothing staged");
        const QVariantMap undone = undo(session);
        check(undone.value("error").toString().isEmpty() && stick.asBefore(),
              "case 9: Undo Last Save takes the stick back to before both halves (lines " + said(stick.lines()) + "/ "
                  + said(stick.lines(TreeLine)) + ") " + undone.value("error").toString().toStdString());
        std::cout << "case 9 (two halves, cut off in the second: the first stays saved) done\n";
    }

    // ---- 10. byte for byte, in every format's folder; made files gone ----------------------------------
    {
        Stick stick(scratch / "ten");
        std::vector<std::string> before;
        for (std::size_t i = 0; i < stick.standIns.size(); ++i) {
            std::string bytes = "format " + std::to_string(i) + std::string("\0\x01\xff\r\n", 5) + Before;
            write(stick.standIns[i], bytes);
            before.push_back(bytes);
        }
        const std::vector<fs::path> made{stick.pioneer / "rekordbox" / "made-pdb",
                                         stick.pioneer / "rekordbox" / "made-onelibrary",
                                         stick.engine / "Database2" / "made-engine"};
        std::vector<std::string> madeUtf8;
        for (const auto &file : made) {
            madeUtf8.push_back(pathToUtf8(file));
        }
        LibraryEditSession *session = open(QStringLiteral("lib-s5-ten"), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        // One change makes the files, the next is cut off: what the first
        // made stays, as the rollback of a whole save cannot run either.
        check(session->stage(std::make_unique<LineChange>(std::vector<std::string>{}, false, Line,
                                                          QStringLiteral("test:make"), false, madeUtf8))
                  && session->stage(std::make_unique<LineChange>(stick.files(), true)),
              "case 10: the changes stage");
        session->save();
        const QVariantMap cut = finishOne(finished);
        session->setStickPresent(false, QStringLiteral("hardware"));
        // The test's pull refuses writes, not removals: the rollback of
        // the cut-off save removes what it made, as it would with the
        // stick still in. The restore below must go over them all the same.
        check(!cut.value("error").toString().isEmpty() && read(stick.standIns[0]) != before[0],
              "case 10: the cut-off save wrote the first stand-in (lines " + said(stick.lines()) + ") "
                  + cut.value("error").toString().toStdString());
        pulled = false;
        // Stops after the restore, so the stick shows what the restore left.
        LibraryEditSession::setCarryOnCheckForTesting(
            [](const std::string &, const std::string &) { return std::vector<std::string>{"stopped by the test"}; });
        std::vector<std::string> looked;
        infrastructure::backup::FilesystemBackupStore::setBeforeRemovalForTesting(
            [&looked](const std::string &target) { looked.push_back(target); });
        session->setStickPresent(true, QStringLiteral("hardware"));
        const std::string error = carryOn(session).value("error").toString().toStdString();
        infrastructure::backup::FilesystemBackupStore::setBeforeRemovalForTesting(nullptr);
        LibraryEditSession::setCarryOnCheckForTesting(nullptr);
        check(error.find("stopped by the test") != std::string::npos, "case 10: the restore ran, then the check: " + error);
        for (std::size_t i = 0; i < stick.standIns.size(); ++i) {
            check(read(stick.standIns[i]) == before[i],
                  "case 10: " + pathToUtf8(stick.standIns[i].filename()) + " is byte for byte as before the save");
        }
        for (const auto &file : made) {
            check(!fs::exists(file), "case 10: " + pathToUtf8(file.filename()) + ", made by the save, is gone");
            check(std::find(looked.begin(), looked.end(), pathToUtf8(file)) != looked.end(),
                  "case 10: the restore went over " + pathToUtf8(file.filename()) + " to remove it");
        }
        check(session->pendingCount() == 2, "case 10: the changes stay staged");
        std::cout << "case 10 (byte for byte in every format, made files gone) done\n";
    }

    // ---- 11. Cancel during the check ends at once ------------------------------------------------------
    {
        Stick stick(scratch / "eleven");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-eleven"), stick);
        check(pullMidSave(session, stick), "case 11: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        checkEntered = false;
        checkReleased = false;
        LibraryEditSession::setCarryOnCheckForTesting(slowCheck);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        QElapsedTimer waited;
        waited.start();
        while (!checkEntered && finished.isEmpty() && waited.elapsed() < 30000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        }
        check(checkEntered, "case 11: the check started");
        QElapsedTimer stopping;
        stopping.start();
        session->cancelWrite();
        const QVariantMap summary = finishOne(finished);
        const qint64 took = stopping.elapsed();
        checkReleased = true;
        LibraryEditSession::setCarryOnCheckForTesting(nullptr);
        check(summary.value("cancelled").toBool(), "case 11: the save says it was cancelled");
        check(took < 2000, "case 11: and ends at once, not when the check returns (" + std::to_string(took) + " ms)");
        check(stick.asBefore() && session->pendingCount() == 1 && !session->writing(),
              "case 11: put back, the change staged, not writing (lines " + said(stick.lines()) + ")");
        std::cout << "case 11 (Cancel during the check ends at once) done\n";
    }

    // ---- 12. a check that does not answer in time ends the save ----------------------------------------
    {
        Stick stick(scratch / "twelve");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-twelve"), stick);
        check(pullMidSave(session, stick), "case 12: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        checkEntered = false;
        checkReleased = false;
        LibraryEditSession::setCarryOnCheckForTesting(slowCheck);
        LibraryEditSession::setCarryOnCheckLimitForTesting(1500);
        QElapsedTimer waited;
        waited.start();
        const std::string error = carryOn(session).value("error").toString().toStdString();
        const qint64 took = waited.elapsed();
        checkReleased = true;
        LibraryEditSession::setCarryOnCheckForTesting(nullptr);
        LibraryEditSession::setCarryOnCheckLimitForTesting(60000);
        check(error.find("in time") != std::string::npos, "case 12: the save says the stick did not answer: " + error);
        check(took < 8000, "case 12: within the limit, not when the check returns (" + std::to_string(took) + " ms)");
        check(stick.asBefore() && session->pendingCount() == 1,
              "case 12: put back, the change staged (lines " + said(stick.lines()) + ")");
        std::cout << "case 12 (no answer in time ends the save) done\n";
    }

    // ---- 13. Save All from the quit dialog --------------------------------------------------------------
    {
        registry.discardAll();
        Stick stick(scratch / "thirteen");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-thirteen"), stick);
        check(pullMidSave(session, stick), "case 13: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        check(registry.carryOnBeforeSave(), "case 13: the quit dialog is told a save carries on first");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        registry.saveAll(false);
        const std::string error = finishOne(finished).value("error").toString().toStdString();
        check(error.find("did not finish") != std::string::npos, "case 13: Save All not asked is refused: " + error);
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 13: and writes nothing (lines " + said(stick.lines()) + ")");
        registry.saveAll(true);
        const QVariantMap summary = finishOne(finished);
        check(summary.value("error").toString().isEmpty(),
              "case 13: Save All asked carries on: " + summary.value("error").toString().toStdString());
        check(stick.lines() == std::vector<int>{1, 1, 1}, "case 13: the line once in each (lines " + said(stick.lines()) + ")");
        check(!registry.carryOnBeforeSave(), "case 13: and nothing left to carry on with");
        std::cout << "case 13 (Save All from the quit dialog) done\n";
    }

    infrastructure::setDurableStepFailureForTests(nullptr);
    if (failures > 0) {
        std::cerr << "carry_on_interrupted_save_test: " << failures << " FAILED\n";
        return 1;
    }
    std::cout << "carry_on_interrupted_save_test: all passed\n";
    return 0;
}
