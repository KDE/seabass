// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A task whose stick was pulled waits for that very stick (#232). The
// watch answers only for the same stick (strong id), at the same place,
// with the same library on it; then the quick check runs off the GUI
// thread, bounded in time, and the answer comes once: clean, or the
// problems found. Another stick, a stick nobody can tell apart, another
// place: no answer, the task keeps waiting. A check that takes too long
// is "could not check", and its late result says nothing.
//
// Last, the real check on a folder standing in for a stick: clean, an
// interrupted write's leftover, a broken m.db.

#include <QCoreApplication>
#include <QDir>
#include <QSignalSpy>
#include <QTest>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "gui/async_request.hpp"
#include "gui/edit/carry_on_check.hpp"
#include "gui/edit/stick_return_watch.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;
using seabass::gui::StickEvents;
using seabass::gui::StickReturnWatch;

namespace
{

QString q(const fs::path &path)
{
    return QString::fromStdString(seabass::pathToUtf8(path));
}

void back(const QString &mountPoint, const QString &strongId, const QString &strength = QStringLiteral("hardware"))
{
    // Straight to the signal: announceStickBack also tells the prefetch
    // registry, which has nothing to do with this.
    emit StickEvents::instance().stickBack(mountPoint, strength, strongId);
}

// back(), then the answer on `spy`. A check that ends before the watch has
// hung its continuation on it is answered before back() returns, so the
// answer is counted from before back(), not only waited for.
bool backAndHear(QSignalSpy &spy, const QString &mountPoint, const QString &strongId, int ms)
{
    const qsizetype before = spy.count();
    back(mountPoint, strongId);
    return spy.count() > before || (spy.wait(ms) && spy.count() > before);
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const fs::path scratch = fs::temp_directory_path() / ("seabass-stick-return-watch-" + std::to_string(QCoreApplication::applicationPid()));
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    const fs::path stick = scratch / "STICK";
    const QString place = q(stick);
    const QString pioneer = q(stick / "PIONEER");
    const QString engine = q(stick / "Engine Library");

    // Case 1: only the same stick at the same place with the same library
    // gets an answer; the check runs once, then the watch is disarmed.
    {
        StickReturnWatch watch;
        std::atomic<int> checks{0};
        watch.setCheck([&](const std::string &rekordbox, const std::string &eng) {
            assert(rekordbox == pioneer.toStdString() && eng == engine.toStdString());
            ++checks;
            return std::vector<std::string>{};
        });
        QString libraryNow = QStringLiteral("lib-1");
        watch.setLibraryIdAt([&](const QString &mountPoint) {
            assert(QDir::cleanPath(mountPoint) == QDir::cleanPath(place));
            return libraryNow;
        });
        QSignalSpy clean(&watch, &StickReturnWatch::cameBackClean);
        QSignalSpy problems(&watch, &StickReturnWatch::cameBackWithProblems);

        back(place, QStringLiteral("hw-1"));  // not armed yet
        assert(clean.count() == 0 && checks == 0);

        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        assert(watch.armed());
        back(q(scratch / "ELSEWHERE"), QStringLiteral("hw-1"));
        assert(!watch.checking() && "another place: no answer");
        back(place, QStringLiteral("hw-2"));
        assert(!watch.checking() && "another stick: no answer");
        back(place, QString(), QStringLiteral("weak"));
        assert(!watch.checking() && "a stick nobody can tell apart: no answer");
        back(place, QStringLiteral("hw-1"), QString());
        assert(!watch.checking() && "a stick nobody waited for: no answer");
        assert(watch.armed() && clean.count() == 0 && problems.count() == 0 && checks == 0);

        // The same place, spelt with a separator.
        assert(backAndHear(clean, place + QStringLiteral("/"), QStringLiteral("hw-1"), 5000));
        assert(clean.count() == 1 && problems.count() == 0 && checks == 1);
        assert(!watch.armed() && !watch.checking());

        back(place, QStringLiteral("hw-1"));  // answered once: disarmed
        QCoreApplication::processEvents();
        assert(clean.count() == 1 && checks == 1);

        // The same stick, another library on it now: the task is told,
        // and nothing is checked. A library nobody can name is not taken
        // for the same one either.
        libraryNow = QStringLiteral("lib-formatted");
        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 5000));
        assert(problems.count() == 1 && clean.count() == 1 && checks == 1);
        assert(problems.last().first().toStringList().join(QString()).contains(QStringLiteral("another library")));
        assert(!watch.armed());
        libraryNow.clear();
        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 5000));
        assert(problems.count() == 2 && clean.count() == 1 && checks == 1);
        assert(problems.last().first().toStringList().join(QString()).contains(QStringLiteral("could not tell")));
        std::cout << "case 1 (only the same stick, place and library get an answer, once) OK\n";
    }

    // Case 2: what the check finds comes back as problems.
    {
        StickReturnWatch watch;
        watch.setCheck([](const std::string &, const std::string &) {
            return std::vector<std::string>{"first", "second"};
        });
        QSignalSpy clean(&watch, &StickReturnWatch::cameBackClean);
        QSignalSpy problems(&watch, &StickReturnWatch::cameBackWithProblems);
        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 5000));
        assert(problems.first().first().toStringList() == (QStringList{QStringLiteral("first"), QStringLiteral("second")}));
        assert(clean.count() == 0 && !watch.armed());
        std::cout << "case 2 (the check's findings come back as problems) OK\n";
    }

    // Case 3: a check that takes too long is "could not check"; its late
    // result says nothing. While that check still holds its thread, the
    // stick coming back again starts no second one. A result that ends
    // just as a new run starts is not taken for the new run's. Disarming
    // during a check drops it too.
    {
        StickReturnWatch watch;
        watch.setTimeLimit(50);
        std::atomic<int> calls{0};
        std::atomic<bool> firstReturning{false};
        watch.setCheck([&](const std::string &, const std::string &) {
            if (++calls == 1) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                firstReturning = true;
                return std::vector<std::string>{"stale"};
            }
            // Slow enough that the stale answer, already queued, is handed
            // over first: the run token must be what drops it.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            return std::vector<std::string>{};
        });
        QSignalSpy clean(&watch, &StickReturnWatch::cameBackClean);
        QSignalSpy problems(&watch, &StickReturnWatch::cameBackWithProblems);
        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 5000));
        assert(problems.last().first().toStringList().join(QString()).contains(QStringLiteral("in time")));

        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        back(place, QStringLiteral("hw-1"));  // the first check still sleeps
        assert(problems.count() == 2 && calls <= 1 && "no second thread behind a stuck one");
        assert(problems.last().first().toStringList().join(QString()).contains(QStringLiteral("in time")));

        // Hold the GUI thread until the first check has returned, so its
        // answer waits in the queue while the next run starts.
        watch.setTimeLimit(5000);
        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        // Its thread has let go of the work once no worker is left.
        const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while ((!firstReturning || seabass::gui::AsyncWorkers::instance().live() > 0)
               && std::chrono::steady_clock::now() < giveUp) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(firstReturning && seabass::gui::AsyncWorkers::instance().live() == 0);
        // The stuck check has ended: a new one runs (not "in time" at once).
        assert(backAndHear(clean, place, QStringLiteral("hw-1"), 5000));
        QTest::qWait(100);
        assert(clean.count() == 1 && problems.count() == 2 && calls == 2 && "the old answer is not the new run's");

        watch.setCheck([](const std::string &, const std::string &) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            return std::vector<std::string>{};
        });
        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        back(place, QStringLiteral("hw-1"));
        assert(watch.checking());
        watch.disarm();
        QTest::qWait(600);
        assert(clean.count() == 1 && problems.count() == 2 && "a disarmed watch says nothing");
        std::cout << "case 3 (too slow is could not check; one stuck thread at most; a dropped check says nothing) OK\n";
    }

    // Case 3b: no thread to be had for the check (too many stuck reads):
    // the task hears it could not be read, and once threads can be had
    // again the next return is checked, not refused as still stuck.
    {
        StickReturnWatch watch;
        watch.setCheck([](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        QSignalSpy clean(&watch, &StickReturnWatch::cameBackClean);
        QSignalSpy problems(&watch, &StickReturnWatch::cameBackWithProblems);
        seabass::gui::AsyncWorkers::instance().setCeilingForTesting(0);
        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        // A refused thread is a future that already failed: answered at once.
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 5000));
        assert(problems.count() == 1);
        assert(problems.last().first().toStringList().join(QString()).contains(QStringLiteral("could not read")));
        seabass::gui::AsyncWorkers::instance().setCeilingForTesting(seabass::gui::AsyncWorkers::DefaultCeiling);
        watch.arm(place, QStringLiteral("hw-1"), QStringLiteral("lib-1"), pioneer, engine);
        assert(backAndHear(clean, place, QStringLiteral("hw-1"), 5000) && problems.count() == 1 && "a refused check leaves nothing stuck behind");
        std::cout << "case 3b (a check refused a thread leaves nothing stuck) OK\n";
    }

    // Case 4: the real check on a folder standing in for the stick.
    {
        fs::create_directories(stick / "PIONEER" / "rekordbox");
        fs::create_directories(stick / "Engine Library" / "Database2");
        StickReturnWatch watch;
        QSignalSpy clean(&watch, &StickReturnWatch::cameBackClean);
        QSignalSpy problems(&watch, &StickReturnWatch::cameBackWithProblems);

        watch.arm(place, QStringLiteral("hw-1"), QString(), pioneer, engine);
        assert(backAndHear(clean, place, QStringLiteral("hw-1"), 10000) && "nothing there to object to");

        std::ofstream(stick / "PIONEER" / "rekordbox" / "export.pdb.tmp-seabass-write") << "half";
        watch.arm(place, QStringLiteral("hw-1"), QString(), pioneer, engine);
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 10000));
        assert(problems.last().first().toStringList().join(QString()).contains(QStringLiteral("interrupted write")));
        fs::remove(stick / "PIONEER" / "rekordbox" / "export.pdb.tmp-seabass-write");

        std::ofstream(stick / "Engine Library" / "Database2" / "m.db", std::ios::binary)
            << std::string(4096, 'x');
        watch.arm(place, QStringLiteral("hw-1"), QString(), pioneer, engine);
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 10000));
        assert(problems.last().first().toStringList().join(QString()).contains(QStringLiteral("m.db")));
        assert(clean.count() == 1 && problems.count() == 2);
        std::cout << "case 4 (the real check: clean, a leftover, a broken m.db) OK\n";
    }

    // Case 5 (#232 S6 review): a catalog there when the task began must
    // still be there, before the check runs at all; and a stick with
    // nothing to read on it (the archive's drive) gets only the read-only
    // check, which a writable folder passes.
    {
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        std::ofstream(pdb, std::ios::binary) << "pdb";
        StickReturnWatch watch;
        std::atomic<int> checks{0};
        watch.setCheck([&](const std::string &, const std::string &) {
            ++checks;
            return std::vector<std::string>{};
        });
        QSignalSpy clean(&watch, &StickReturnWatch::cameBackClean);
        QSignalSpy problems(&watch, &StickReturnWatch::cameBackWithProblems);

        watch.arm(place, QStringLiteral("hw-1"), QString(), pioneer, engine, QStringList{q(pdb)});
        assert(backAndHear(clean, place, QStringLiteral("hw-1"), 5000) && checks == 1 && "still there: checked, clean");

        fs::remove(pdb);
        watch.arm(place, QStringLiteral("hw-1"), QString(), pioneer, engine, QStringList{q(pdb)});
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 5000));
        assert(problems.last().first().toStringList().join(QString())
                   == QStringLiteral("export.pdb is no longer on the USB Stick"));
        assert(checks == 1 && "a missing catalog is told before any check");

        watch.arm(place, QStringLiteral("hw-1"), QString(), QString(), QString());
        assert(backAndHear(clean, place, QStringLiteral("hw-1"), 5000) && checks == 2
               && "nothing to read: a writable folder passes the read-only check, then the check is asked");
        assert(clean.count() == 2 && problems.count() == 1);

        // A stand-in check is asked with nothing to read too, so a task
        // that arms with no catalog paths (a recording, a backup) can be
        // told "came back with problems" in a test.
        watch.setCheck([&](const std::string &rekordbox, const std::string &eng) {
            ++checks;
            assert(rekordbox.empty() && eng.empty());
            return std::vector<std::string>{"made up"};
        });
        watch.arm(place, QStringLiteral("hw-1"), QString(), QString(), QString());
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 5000) && checks == 3);
        assert(problems.last().first().toStringList() == QStringList{QStringLiteral("made up")});

        // The real check with nothing to read finds nothing.
        StickReturnWatch real;
        QSignalSpy realClean(&real, &StickReturnWatch::cameBackClean);
        real.arm(place, QStringLiteral("hw-1"), QString(), QString(), QString());
        assert(backAndHear(realClean, place, QStringLiteral("hw-1"), 5000)
               && "the real check, nothing to read on a writable folder: clean");
        std::cout << "case 5 (a catalog gone is a problem; nothing to read: read-only, then the check) OK\n";
    }

    // Case 6 (#232 S6b review): a catalog gone does not hide a stick that
    // is now mounted read-only. Carry On refuses a read-only stick, so the
    // answer must name it next to the missing catalog.
    {
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        fs::remove(pdb);
        StickReturnWatch watch;
        watch.setCheck([](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        watch.setReadOnlyAt([](const std::string &) { return true; });
        QSignalSpy problems(&watch, &StickReturnWatch::cameBackWithProblems);

        watch.arm(place, QStringLiteral("hw-1"), QString(), pioneer, engine, QStringList{q(pdb)});
        assert(backAndHear(problems, place, QStringLiteral("hw-1"), 5000));
        const QStringList found = problems.last().first().toStringList();
        assert(found.contains(QString::fromUtf8(seabass::gui::StickMountedReadOnly))
               && "read-only is named even with a catalog missing");
        assert(found.contains(QStringLiteral("export.pdb is no longer on the USB Stick")));
        std::cout << "case 6 (a catalog gone and a read-only stick: both named) OK\n";
    }

    fs::remove_all(scratch);
    std::cout << "stick_return_watch_test OK\n";
    return 0;
}
