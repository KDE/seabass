// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A save that finds a library file open in another program waits for it
// and carries on by itself (#271): before its first write, halfway, and
// while it goes back. Cancel, a pulled stick and quitting end the wait.
//
// On Windows the file is really open. Elsewhere, where an open file can be
// replaced, the refusal comes from fileIsOpenForTesting(). On both that hook
// counts the tries: how soon a wait ends is told in tries, not in time,
// which a loaded machine stretches.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "application/prefetch_registry.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_activity.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using namespace std::chrono_literals;
using application::PrefetchRegistry;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "FAIL  ") << what << std::endl;
    failures += ok ? 0 : 1;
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

// The other program. Opened and closed from any thread.
class OtherProgram
{
public:
    explicit OtherProgram(fs::path file) : m_file(std::move(file))
    {
        infrastructure::fileIsOpenForTesting() = [this](const std::string &path) {
            // As a path, not by spelling: a save may write it with either
            // slash on Windows.
            const bool refused = m_open && pathFromUtf8(path) == m_file;
            m_asked += refused ? 1 : 0;
#if defined(_WIN32)
            return false;  // the open file refuses by itself
#else
            return refused;
#endif
        };
    }
    ~OtherProgram() { infrastructure::fileIsOpenForTesting() = nullptr; }
    void open()
    {
#if defined(_WIN32)
        m_in = std::make_unique<std::ifstream>(m_file, std::ios::binary);
#endif
        m_asked = 0;
        m_open = true;
    }
    // How often the file was asked for since it was opened: a try that
    // fails asks twice, before it and after.
    int asked() const { return m_asked; }
    bool isOpen() const { return m_open; }
    void close()
    {
        m_in.reset();
        m_open = false;
    }

private:
    fs::path m_file;
    std::atomic<bool> m_open{false};
    std::atomic<int> m_asked{0};
    std::unique_ptr<std::ifstream> m_in;
};

class ScriptedChange : public PendingChange
{
public:
    ScriptedChange(QString id, std::string file, std::function<ChangeOutcome()> run)
        : m_id(std::move(id)), m_file(std::move(file)), m_run(std::move(run))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return m_id; }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_file, "open-file-wait"}}; }
    ChangeOutcome apply(SaveContext &) override { return m_run(); }

private:
    QString m_id;
    std::string m_file;
    std::function<ChangeOutcome()> m_run;
};

// A playlist tree edit: beside another edit it is the second half of the save.
class TreeChange : public ScriptedChange
{
public:
    using ScriptedChange::ScriptedChange;
    bool reshapesPlaylistTree() const override { return true; }
};

// Written to a local copy of m.db, which the save puts on the stick at its end.
class ScratchChange : public ScriptedChange
{
public:
    ScratchChange(std::string file, std::string engine, std::function<ChangeOutcome()> then)
        : ScriptedChange("test:scratch", std::move(file), std::move(then)), m_engine(std::move(engine))
    {
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        FormatWriteSession &copy = sharedFormatWriteSession(ctx, "engine", m_engine, 1000, "open-file-wait");
        if (!copy.usesScratch()) {
            return ChangeOutcome::failure("precondition: m.db is not written through a copy");
        }
        write(pathFromUtf8(copy.writeRoot()) / "Database2" / "m.db", "after");
        copy.noteItemApplied();
        return ScriptedChange::apply(ctx);
    }

private:
    std::string m_engine;
};

// The limit only ends a test that hangs: nothing is measured by it.
bool waitUntil(const std::function<bool()> &there, std::chrono::milliseconds limit = seabass::tests::HangLimit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!there()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_open_file_wait_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path stick = scratch / "stick";
    const fs::path pioneer = stick / "PIONEER";
    const fs::path engine = stick / "Engine Library";
    const fs::path db = engine / "Database2" / "m.db";
    const std::string dbName = pathToUtf8(db);
    write(pioneer / "rekordbox" / "export.pdb", "pdb");
    std::atomic<bool> anotherStick{false};
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [&anotherStick](const QString &) {
            return EditSessionRegistry::ProbedIdentity{anotherStick ? QStringLiteral("uuid-X") : QStringLiteral("uuid-E"),
                                                       true};
        });

    OtherProgram other(db);
    EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(scratch / "locks"));
    LibraryEditSession *session =
        registry.openSession(QStringLiteral("lib-271"), QStringLiteral("E"), pathToQString(pioneer), pathToQString(engine));
    check(session != nullptr, "the session opens");
    if (session == nullptr) {
        return 1;
    }
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    const auto done = [&] { return finished.count() == 1; };
    const auto error = [&] {
        return finished.isEmpty() ? std::string("(not finished)")
                                  : finished.first().at(0).toMap().value("error").toString().toStdString();
    };
    const auto noticeSays = [&](const QString &part) {
        return waitUntil([&] { return session->writeNotice().contains(part) && session->writeNotice().contains("m.db"); });
    };
    const auto ended = [&](const std::function<bool()> &asItShould, const std::string &what) {
        const bool over = waitUntil(done);
        check(over && asItShould(), what + ": " + error());
    };
    // Past the 5 s every replace has, and still waiting.
    const auto stillWaits = [&] {
        return !waitUntil(done, infrastructure::ReplaceRetryFor + 2s) && session->writing();
    };
    // The open file is tried twice more, and the save has not ended.
    const auto triedOn = [&] {
        const int enough = other.asked() + 4;
        return waitUntil([&] { return other.asked() >= enough || done(); }) && !done();
    };
    const auto start = [&](std::unique_ptr<PendingChange> change, std::unique_ptr<PendingChange> second = nullptr) {
        finished.clear();
        session->discard();
        check(session->stage(std::move(change)) && (!second || session->stage(std::move(second))), "staged");
        session->save();
    };
    const auto replace = [&] {
        return std::make_unique<ScriptedChange>("test:replace", dbName, [&] {
            return infrastructure::writeFileDurablyAtomic(dbName, "after")
                       ? ChangeOutcome::success()
                       : ChangeOutcome::failure("m.db not written" + QString::fromStdString(infrastructure::lastReplaceNote()));
        });
    };
    const auto openThenReplace = [&] {
        return std::make_unique<ScriptedChange>("test:open", dbName, [&] {
            other.open();
            return infrastructure::writeFileDurablyAtomic(dbName, "after") ? ChangeOutcome::success()
                                                                           : ChangeOutcome::failure("m.db not written");
        });
    };
    const auto writeThenFail = [&] {
        start(std::make_unique<ScriptedChange>("test:write", dbName,
                                               [&] {
                                                   write(db, "after");
                                                   return ChangeOutcome::success();
                                               }),
              std::make_unique<ScriptedChange>("test:fail", dbName, [&] {
                  other.open();
                  return ChangeOutcome::failure("refused on purpose");
              }));
    };

    // Before the first write.
    write(db, "before");
    other.open();
    start(replace());
    check(noticeSays("Nothing has been written yet") && read(db) == "before", "open before the save: it says so");
    check(stillWaits(), "and waits");
    check(!registry.onlyWaitingToPutBack(), "the window stays open meanwhile");
    other.close();
    ended([&] { return error().empty() && read(db) == "after"; }, "let go, the save carries on");

    write(db, "before");
    other.open();
    start(replace());
    check(noticeSays("Nothing has been written yet"), "open again");
    session->cancelWrite();
    ended([&] { return error().empty() && session->dirty() && read(db) == "before"; }, "Cancel keeps the changes");
    other.close();

    // Windows names the program that has m.db open (#520): the wait says it,
    // and says it only while that program has it.
    const auto namedAs = [&](const std::string &name) {
        infrastructure::whoHasOpenForTesting() = [&other, &db, name](const std::string &path) -> std::optional<infrastructure::FileHolders> {
            if (!other.isOpen() || pathFromUtf8(path) != db) {
                return std::nullopt;
            }
            return infrastructure::FileHolders{infrastructure::FileHolders::Answer::Others, {{4242, name}}};
        };
    };
    write(db, "before");
    namedAs("Engine DJ");
    other.open();
    start(replace());
    check(noticeSays("Engine DJ has m.db on") && session->writeNotice().contains("as soon as Engine DJ lets go")
              && session->writeNotice().contains("Nothing has been written yet") && !session->writeNotice().contains("nother program"),
          "Engine DJ has it before the save: the wait names it: " + session->writeNotice().toStdString());
    check(stillWaits(), "and waits");
    session->cancelWrite();
    ended([&] { return error().empty() && session->dirty() && read(db) == "before"; }, "Cancel keeps the changes");
    other.close();
    // A virus scanner that lets go within the wait: saved, nothing left said.
    write(db, "before");
    namedAs("MsMpEng");
    other.open();
    start(replace());
    check(noticeSays("MsMpEng has m.db on"), "a scanner has it: named while it does: " + session->writeNotice().toStdString());
    other.close();
    ended([&] { return error().empty() && read(db) == "after"; }, "the scanner lets go, the save carries on");
    check(session->writeNotice().isEmpty(), "and nothing of it is left said");
    infrastructure::whoHasOpenForTesting() = nullptr;

    // A save in two halves, the file opened as the first one ends: the wait
    // before the second does not say that nothing was written.
    for (const bool cancels : {true, false}) {
        write(db, "before");
        start(std::make_unique<ScriptedChange>("test:first-half", dbName,
                                               [&] {
                                                   write(db, "first half");
                                                   other.open();
                                                   return ChangeOutcome::success();
                                               }),
              std::make_unique<TreeChange>("test:tree", dbName, [&] {
                  return infrastructure::writeFileDurablyAtomic(dbName, "both halves")
                             ? ChangeOutcome::success()
                             : ChangeOutcome::failure("m.db not written");
              }));
        check(noticeSays("Your other edits are saved") && !session->writeNotice().contains("Nothing has been written")
                  && read(db) == "first half",
              "open before the second half: it says what is saved");
        if (cancels) {
            session->cancelWrite();
            ended([&] { return error().empty() && session->dirty() && session->canUndo() && read(db) == "first half"; },
                  "Cancel keeps the second half waiting, and the undo of the first");
            other.close();
        } else {
            other.close();
            ended([&] { return error().empty() && !session->dirty() && read(db) == "both halves"; },
                  "let go, the second half is saved");
        }
    }

    // The same wait, and the stick goes or the library is closed: what is
    // said then never claims that nothing was changed either.
    {
        PrefetchRegistry &reads = PrefetchRegistry::instance();
        const std::string root = pathToUtf8(stick);
        const struct
        {
            std::string what;
            std::function<void()> happens;
            std::string says;
            bool held = true;
        } ends[] = {
            {"another stick in its place", [&] { reads.stickBack(root, "uuid-X", false); }, "could not be verified"},
            {"the stick back at another place", [&] { reads.stickBack(root + "-elsewhere", "uuid-E", true); }, "at another place"},
            {"the library closed", [&] { reads.libraryClosed(root); }, "was closed"},
            {"the file changed meanwhile", [&] { write(db, "theirs, and longer"); other.close(); }, "changed by another program"},
            {"another stick there between the halves", [] {}, "another stick is there now", false},
        };
        for (const auto &end : ends) {
            write(db, "before");
            start(std::make_unique<ScriptedChange>("test:first-half", dbName,
                                                   [&] {
                                                       write(db, "first half");
                                                       if (end.held) {
                                                           other.open();
                                                       } else {
                                                           anotherStick = true;
                                                       }
                                                       return ChangeOutcome::success();
                                                   }),
                  std::make_unique<TreeChange>("test:tree", dbName, [] { return ChangeOutcome::success(); }));
            if (end.held) {
                check(noticeSays("Your other edits are saved"), "waiting before the second half, for " + end.what);
            }
            if (end.says.find("verified") != std::string::npos || end.says.find("another place") != std::string::npos) {
                reads.stickGone(root);
                check(waitUntil([&] { return session->writeLabel().contains("was removed"); })
                          && session->writeLabel().contains("Your other edits are saved")
                          && !session->writeLabel().contains("Nothing was"),
                      "the stick pulled before the second half: " + session->writeLabel().toStdString());
            }
            end.happens();
            ended([&] {
                return error().find(end.says) != std::string::npos && error().find("Your other edits are saved") == 0
                       && error().find("nothing was changed") == std::string::npos
                       && error().find("Nothing was") == std::string::npos
                       && error().find("wrote nothing.") == std::string::npos && session->dirty();
            }, end.what);
            other.close();
            anotherStick = false;
            reads.resetForTesting();
        }
    }

    write(db, "before");
    other.open();
    start(replace());
    check(noticeSays("Nothing has been written yet"), "open again");
    write(db, "theirs, and longer");
    other.close();
    ended([&] { return error().find("changed by another program") != std::string::npos
                  && error().find("Seabass wrote nothing") != std::string::npos
              && read(db) == "theirs, and longer"; }, "changed meanwhile, nothing is written");

    write(db, "before");
    other.open();
    start(replace());
    check(noticeSays("Nothing has been written yet"), "open again");
    other.close();
    fs::remove(db);
    ended([&] { return error().find("m.db is no longer on USB Stick E") != std::string::npos && !fs::exists(db); },
          "deleted meanwhile, it is said to be gone");

    write(db, "before");
    other.open();
    start(replace());
    check(noticeSays("Nothing has been written yet"), "open again");
    PrefetchRegistry::instance().stickGone(pathToUtf8(stick));
    check(waitUntil([&] { return session->writeNotice().isEmpty() && session->writeLabel().contains("was removed"); }),
          "a pulled stick ends that wait");
    other.close();
    session->cancelWrite();
    ended([&] { return read(db) == "before"; }, "with nothing written");

    // Halfway.
    start(openThenReplace());
    check(noticeSays("carries on as soon as") && stillWaits(), "open halfway: it says so, and waits");
    other.close();
    ended([&] { return error().empty() && read(db) == "after"; }, "let go, the save carries on");
    check(session->writeNotice().isEmpty(), "and the notice is gone");

    write(db, "before");
    start(openThenReplace());
    check(noticeSays("carries on as soon as") && stillWaits(), "open halfway again");
    session->cancelWrite();
    ended([&] { return read(db) == "before"; }, "Cancel goes back");
    other.close();

    // Cancel and quitting end that wait at its next try, not once the 5 s
    // every replace has are over: those are some 25 tries. Counted from
    // after it was told, so a slow machine can only make the count smaller.
    for (const bool quits : {false, true}) {
        const std::string what = quits ? "quitting" : "Cancel";
        write(db, "before");
        start(openThenReplace());
        check(noticeSays("carries on as soon as"), "open halfway, for " + what);
        if (quits) {
            PrefetchRegistry::instance().beginShutdown();
        } else {
            session->cancelWrite();
        }
        const int told = other.asked();
        ended([&] { return read(db) == "before"; }, what + " goes back");
        const int more = other.asked() - told;
        check(more <= 8, what + " ends the wait: the file was asked for " + std::to_string(more) + " times more");
        other.close();
        if (quits) {
            PrefetchRegistry::instance().resetForTesting();
        }
    }

    // Cancelled before the file is met: what landed is still committed, and
    // a short hold then is waited out, not taken for a failed save.
    {
        write(db, "before");
        std::atomic<bool> landed{false};
        std::atomic<bool> held{false};
        bool secondRan = false;
        start(std::make_unique<ScratchChange>(dbName, pathToUtf8(engine),
                                              [&] {
                                                  landed = true;
                                                  while (!held) {
                                                      std::this_thread::sleep_for(5ms);
                                                  }
                                                  return ChangeOutcome::success();
                                              }),
              std::make_unique<ScriptedChange>("test:not-run", dbName, [&] {
                  secondRan = true;
                  return ChangeOutcome::success();
              }));
        check(waitUntil([&] { return landed.load(); }), "a change has landed in the copy");
        session->cancelWrite();
        other.open();
        held = true;
        // Let go as soon as the commit has met it and tried again: that has
        // to be within the 5 s of ReplaceRetryFor, a limit of the save
        // itself.
        check(triedOn() && read(db) == "before",
              "cancelled, the commit of it is still tried");
        other.close();
        ended([&] { return error().empty() && read(db) == "after"; }, "let go, what landed is on the stick");
        check(!finished.isEmpty() && finished.first().at(0).toMap().value("cancelled").toBool() && !secondRan && session->dirty(),
              "and the save ends as cancelled, with the other change still to save");
        write(db, "before");
    }

    // Whether an undo ended on its question.
    const auto asks = [](const QSignalSpy &undone) {
        return !undone.first().at(0).toMap().value("undoQuestion").toString().isEmpty();
    };

    // Going back.
    writeThenFail();
    check(noticeSays("as it was") && session->waitingToPutBack(), "open while it goes back: it says so");
    session->cancelWrite();
    check(stillWaits() && read(db) == "after", "and waits, whatever Cancel says");
    check(registry.onlyWaitingToPutBack(), "the window may be closed");
    other.close();
    ended([&] { return read(db) == "before"; }, "let go, it is back as it was");

    // Quitting leaves a file that goes back the rest of its 5 s.
    writeThenFail();
    check(noticeSays("as it was"), "open while it goes back, and Seabass quits");
    PrefetchRegistry::instance().beginShutdown();
    // Let go within those 5 s, a limit of the save itself: right after the
    // tries that show it goes on.
    check(triedOn(), "it is still tried");
    other.close();
    ended([&] { return read(db) == "before"; }, "let go in time, it is back as it was");
    PrefetchRegistry::instance().resetForTesting();

    writeThenFail();
    check(noticeSays("as it was"), "open while it goes back again");
    PrefetchRegistry::instance().beginShutdown();
    ended([&] { return read(db) == "after"; }, "quitting ends the wait");
    other.close();
    PrefetchRegistry::instance().resetForTesting();
    {
        // Seabass started again.
        EditSessionRegistry next(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(scratch / "locks2"));
        LibraryEditSession *again =
            next.openSession(QStringLiteral("lib-271"), QStringLiteral("E"), pathToQString(pioneer), pathToQString(engine));
        check(again != nullptr && again->canUndo() && again->interruptedSave(), "and Undo Last Save is offered next time");
        check(session->interruptedSave(), "as in the session that made the save");
        if (again != nullptr) {
            QSignalSpy undone(again, &LibraryEditSession::saveFinished);
            again->undoLastSave();
            // Nothing proves after a restart that m.db is as the cut-off
            // save left it: one question first (#413).
            check(waitUntil([&] { return undone.count() == 1; }) && asks(undone) && read(db) == "after",
                  "which asks first, with nothing put back yet");
            undone.clear();
            again->undoLastSaveOverAsked();
            check(waitUntil([&] { return undone.count() == 1; }) && read(db) == "before", "and after a yes puts m.db back");
        }
    }
    // The session that made the save went with the quit in Seabass. Here
    // it lives on: its cut-off save holds the next Save back until Carry
    // On (#232 S5), though the restart has already put the stick back.
    // Discard lets go of the cut-off save, and leaves the stick as it is.
    check(session->saveFinishesInterruptedFirst() && read(db) == "before",
          "the session that made the save asks for Carry On before its next save");
    session->discard();
    check(!session->saveFinishesInterruptedFirst() && read(db) == "before", "and Discard lets go of the cut-off save");
    // The next Save looks first whether what was cut off left a database
    // damaged (#418). An empty file is a whole one to SQLite; the text this
    // test has for an m.db is none, nor is its export.pdb one (#428).
    const auto saveOverAWholeDatabase = [&] {
        const fs::path standIn = pioneer / "rekordbox" / "export.pdb";
        const std::string text = read(standIn);
        fs::remove(standIn);
        write(db, "");
        start(replace());
        ended([&] { return error().empty() && read(db) == "after"; }, "and the next save goes on over a whole database");
        write(standIn, text);
    };
    saveOverAWholeDatabase();
    // An Undo. Its sentences are its own, and one that is cancelled is
    // offered again, not left behind as a change to save.
    const fs::path pdb = pioneer / "rekordbox" / "export.pdb";
    const auto openedAgain = [&](EditSessionRegistry &in) {
        return in.openSession(QStringLiteral("lib-271"), QStringLiteral("E"), pathToQString(pioneer), pathToQString(engine));
    };
    const auto saved = [&](const fs::path &file) {
        return std::make_unique<ScriptedChange>("test:" + pathToQString(file), pathToUtf8(file), [file] {
            write(file, "after");
            return ChangeOutcome::success();
        });
    };
    write(db, "before");
    write(pdb, "before");
    session->discard();
    start(saved(db), saved(pdb));
    ended([&] { return error().empty() && session->canUndo(); }, "both libraries saved");
    other.open();
    finished.clear();
    session->undoLastSave();
    check(noticeSays("Undo carries on") && session->writeNotice().contains("Nothing has been written yet")
              && !session->writeNotice().contains("Cancel"),
          "an undo waits in its own words");
    session->cancelWrite();
    ended([&] { return !session->dirty() && session->canUndo() && read(db) == "after"; }, "cancelled, it is offered again");
    other.close();

    // Halfway: one library is back, the other open. Cancel, with the first
    // one open now as it goes forward again, and Seabass closed.
    {
        std::atomic<bool> both{false};
        auto hook = std::exchange(infrastructure::fileIsOpenForTesting(), [&](const std::string &path) {
            const bool isDb = path == dbName;
            if (!isDb && path != pathToUtf8(pdb)) {
                return false;
            }
            return both || read(isDb ? pdb : db) == "before";
        });
        finished.clear();
        session->undoLastSave();
        check(waitUntil([&] { return session->writeNotice().contains("Undo carries on"); }), "an undo waits halfway");
        both = true;
        session->cancelWrite();
        check(waitUntil([&] { return session->waitingToPutBack(); }), "cancelled, it waits to go back");
        check(registry.onlyWaitingToPutBack(), "the window may be closed");
        {
            LibraryEditSession *second = registry.openSession(QStringLiteral("lib-2"), QStringLiteral("F"), pathToQString(scratch / "two" / "PIONEER"));
            check(second->stage(std::make_unique<ScriptedChange>("test:two", "", [] { return ChangeOutcome::success(); }))
                      && !registry.onlyWaitingToPutBack(),
                  "not with unsaved changes for another stick");
            second->discard();
        }
        PrefetchRegistry::instance().beginShutdown();
        ended([&] { return read(db) != read(pdb); }, "closed, the stick is half undone");
        infrastructure::fileIsOpenForTesting() = hook;
        PrefetchRegistry::instance().resetForTesting();
        EditSessionRegistry next(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(scratch / "locks3"));
        LibraryEditSession *again = openedAgain(next);
        check(again->canUndo() && again->interruptedSave(), "the undo is offered next time");
        QSignalSpy undone(again, &LibraryEditSession::saveFinished);
        again->undoLastSave();
        check(waitUntil([&] { return undone.count() == 1; }) && asks(undone) && read(db) != read(pdb),
              "which asks first, with the stick as it was");
        undone.clear();
        again->undoLastSaveOverAsked();
        check(waitUntil([&] { return undone.count() == 1; }) && read(db) == "before" && read(pdb) == "before",
              "and after a yes puts both libraries back");
        EditSessionRegistry last(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(scratch / "locks4"));
        check(!openedAgain(last)->canUndo(), "and is then no longer offered");
    }
    check(!session->saveFinishesInterruptedFirst(), "an undo cut off by the quit asks for no Carry On");
    saveOverAWholeDatabase();

    // The file an undo removes is in Seabass's own player, which lets go.
    {
        const fs::path song = stick / "Contents" / "song.mp3";
        struct Import : ScriptedChange
        {
            using ScriptedChange::ScriptedChange;
            // Both, as an import does: the undo looks into every library
            // its save did not back up (#640), and these two do not read.
            std::vector<BackupTarget> libraries;
            std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override
            {
                auto targets = ScriptedChange::filesToBackup(ctx);
                targets[0].removeOnRestoreIfAbsent = true;
                targets.insert(targets.end(), libraries.begin(), libraries.end());
                return targets;
            }
        };
        auto import = std::make_unique<Import>("test:import", pathToUtf8(song), [song] {
            write(song, "audio");
            return ChangeOutcome::success();
        });
        import->libraries = {{pathToUtf8(db), "open-file-wait"}, {pathToUtf8(pdb), "open-file-wait"}};
        start(std::move(import));
        ended([&] { return error().empty() && fs::exists(song); }, "imported");
        OtherProgram player(song);
        player.open();
        std::atomic<int> asked{0};
        infrastructure::letGoOfFile() = [&](const std::string &path) {
            if (path == pathToUtf8(song) && ++asked == 3) {
                player.close();
            }
        };
        finished.clear();
        session->undoLastSave();
        ended([&] { return error().empty() && !fs::exists(song); }, "the player lets go, and the undo removes the file");
        infrastructure::letGoOfFile() = nullptr;
    }
    // Held with no sharing: not to be read either.
    const fs::path anlz = pioneer / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT";
    {
        std::atomic<bool> pdbHeld{false};
        std::atomic<bool> anlzHeld{false};
        std::atomic<bool> dbHeld{false};
        const auto held = [&](const std::string &path) {
            return (pdbHeld && path == pathToUtf8(pdb)) || (anlzHeld && path == pathToUtf8(anlz)) || (dbHeld && path == dbName);
        };
        infrastructure::fileIsOpenForTesting() = held;
        infrastructure::fileIsUnreadableForTesting() = held;
        const auto waitsFor = [&](const QString &file) {
            return waitUntil([&] {
                return session->writeNotice().contains("Nothing has been written yet") && session->writeNotice().contains(file);
            });
        };
        const auto stopped = [&] { return error().find("changed by another program") != std::string::npos; };

        // Every file the save will write, not the libraries alone, and an
        // Undo of that save puts each one back.
        write(db, "m.db before");
        write(pdb, "export.pdb before");
        write(anlz, "analysis before");
        anlzHeld = true;
        start(saved(db), saved(anlz));
        check(waitsFor("ANLZ0000.DAT") && read(db) == "m.db before", "an analysis file is waited for before the save");
        // With its folder: they all have the same few names.
        const QString log = save_activity::snapshot();
        check(log.contains("waiting: for ") && log.contains("00000001") && log.contains("ANLZ0000.DAT"),
              "and the log says which one: " + log.toStdString());
        anlzHeld = false;
        ended([&] { return error().empty() && read(db) == "after" && read(anlz) == "after"; }, "let go, the save carries on");
        finished.clear();
        session->undoLastSave();
        ended([&] { return error().empty() && read(db) == "m.db before" && read(anlz) == "analysis before"
                           && read(pdb) == "export.pdb before"; },
              "its Undo puts back every byte");

        // Changed to as many bytes as before.
        for (const fs::path &file : {db, anlz}) {
            std::atomic<bool> &holds = file == db ? dbHeld : anlzHeld;
            write(file, "before");
            holds = true;
            start(saved(file));
            check(waitsFor(pathToQString(file.filename())), "held again");
            write(file, "theirs");
            // FAT keeps file times to 2 s: move it by more, so the change shows on every file system.
            fs::last_write_time(file, fs::last_write_time(file) + 3s);
            holds = false;
            ended([&] { return stopped() && read(file) == "theirs"; }, "a change of the same size stops the save");
        }

        // export.pdb names the analysis files: held, the lookup misses them.
        struct NamedByPdb : ScriptedChange
        {
            using ScriptedChange::ScriptedChange;
            std::string analysis;
            std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override
            {
                auto targets = ScriptedChange::filesToBackup(ctx);
                if (!infrastructure::unreadableForTesting(targets[0].file)) {
                    targets.push_back({analysis, "open-file-wait"});
                }
                return targets;
            }
        };
        write(anlz, "before");
        bool ran = false;
        auto change = std::make_unique<NamedByPdb>("test:lookup", pathToUtf8(pdb), [&ran] {
            ran = true;
            return ChangeOutcome::success();
        });
        change->analysis = pathToUtf8(anlz);
        pdbHeld = true;
        anlzHeld = true;
        start(std::move(change));
        check(waitsFor("export.pdb"), "export.pdb held while the files are looked up");
        pdbHeld = false;
        check(waitsFor("ANLZ0000.DAT"), "let go, its analysis files are found and waited for");
        // Its content could not be read before: only its time tells, moved on
        // by more than a stick's step.
        write(anlz, "theirs");
        fs::last_write_time(anlz, fs::last_write_time(anlz) + 3s);
        anlzHeld = false;
        ended([&] { return stopped() && !ran && read(anlz) == "theirs"; }, "and one changed meanwhile stops the save");
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
    }
#if defined(_WIN32)
    // Every library file a save replaces, held by a handle that shares
    // nothing (the strictest other program): the save waits, carries on
    // when the file is let go, and leaves everything as it was when it is
    // cancelled. m.db and export.pdb above are held by a reader that
    // shares; exportLibrary.db and an analysis file are held at all only
    // here.
    {
        const fs::path files[] = {db, pioneer / "rekordbox" / "export.pdb", engine / "Database2" / "exportLibrary.db", anlz};
        for (const fs::path &file : files) {
            const std::string name = pathToUtf8(file);
            const std::string label = pathToUtf8(file.filename());
            const auto replaceFile = [&] {
                return std::make_unique<ScriptedChange>("test:no-share", name, [name] {
                    return infrastructure::writeFileDurablyAtomic(name, "after")
                               ? ChangeOutcome::success()
                               : ChangeOutcome::failure("not written: " + QString::fromStdString(infrastructure::lastReplaceNote()));
                });
            };
            // Let go, Cancel, changed by the other program, changed by it
            // to as many bytes as before.
            for (const int mode : {0, 1, 2, 3}) {
                const bool cancel = mode == 1;
                write(file, "before");
                HANDLE held = ::CreateFileW(file.c_str(), mode >= 2 ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ, 0, nullptr,
                                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                check(held != INVALID_HANDLE_VALUE, label + ": held without sharing");
                start(replaceFile());
                check(waitUntil([&] { return session->writing() && session->writeNotice().contains(QString::fromStdString(label)); }),
                      label + (mode == 1 ? " (cancel)" : mode >= 2 ? " (changed)" : " (release)") + ": the save waits and names the file: "
                          + session->writeNotice().toStdString() + " / " + error());
                check(stillWaits(), label + ": and keeps waiting");
                std::error_code sizeEc;
                check(fs::file_size(file, sizeEc) == 6 && !sizeEc, label + ": nothing written while it is held (still the 6 bytes of before)");
                if (cancel) {
                    session->cancelWrite();
                    check(waitUntil(done), label + ": Cancel ends the wait");
                    ::CloseHandle(held);
                    check(session->dirty() && read(file) == "before", label + ": Cancel leaves everything as it was: " + error());
                } else if (mode >= 2) {
                    // The other program writes while Seabass waits: that
                    // still stops the save, and Seabass writes nothing.
                    const std::string theirs = mode == 2 ? "written by the other program" : "theirs";
                    DWORD wrote = 0;
                    ::WriteFile(held, theirs.data(), static_cast<DWORD>(theirs.size()), &wrote, nullptr);
                    ::FlushFileBuffers(held);
                    ::CloseHandle(held);
                    ended([&] { return error().find("changed by another program") != std::string::npos && read(file) == theirs; },
                          label + ": changed meanwhile, the save stops");
                } else {
                    ::CloseHandle(held);
                    ended([&] { return error().empty() && read(file) == "after"; }, label + ": let go, the save finishes");
                    finished.clear();
                    session->undoLastSave();
                    ended([&] { return error().empty() && read(file) == "before"; }, label + ": and its Undo puts it back");
                }
            }
        }
    }
#endif
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
