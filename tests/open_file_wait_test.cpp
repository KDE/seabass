// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A save that finds a library file open in another program waits for it
// and carries on by itself (#271): before its first write, halfway, and
// while it goes back. Cancel, a pulled stick and quitting end the wait.
//
// On Windows the file is really open. Elsewhere, where an open file can be
// replaced, the refusal comes from fileIsOpenForTesting().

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
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "application/prefetch_registry.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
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
#if !defined(_WIN32)
        infrastructure::fileIsOpenForTesting() = [this](const std::string &path) {
            return m_open && path == pathToUtf8(m_file);
        };
#endif
    }
    ~OtherProgram() { infrastructure::fileIsOpenForTesting() = nullptr; }
    void open()
    {
#if defined(_WIN32)
        m_in = std::make_unique<std::ifstream>(m_file, std::ios::binary);
#endif
        m_open = true;
    }
    void close()
    {
        m_in.reset();
        m_open = false;
    }

private:
    fs::path m_file;
    std::atomic<bool> m_open{false};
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

bool waitUntil(const std::function<bool()> &there, std::chrono::milliseconds limit = 20s)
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
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("uuid-E"), true}; });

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

    other.open();
    start(replace());
    check(noticeSays("Nothing has been written yet"), "open again");
    write(db, "theirs, and longer");
    other.close();
    ended([&] { return error().find("changed by another program") != std::string::npos
              && read(db) == "theirs, and longer"; }, "changed meanwhile, nothing is written");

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

    // Going back.
    writeThenFail();
    check(noticeSays("as it was") && session->waitingToPutBack(), "open while it goes back: it says so");
    session->cancelWrite();
    check(stillWaits() && read(db) == "after", "and waits, whatever Cancel says");
    check(registry.onlyWaitingToPutBack(), "the window may be closed");
    other.close();
    ended([&] { return read(db) == "before"; }, "let go, it is back as it was");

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
            check(waitUntil([&] { return undone.count() == 1; }) && read(db) == "before", "which puts m.db back");
        }
    }
    std::cout << (failures == 0 ? "all passed\n" : "FAILED\n");
    return failures == 0 ? 0 : 1;
}
