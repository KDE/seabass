// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// LatestAnswer (gui/latest_answer.hpp), the one way the pages ask the sticks something off the GUI thread
// (#285):
//
// - case 1: asks made while one is out give one more run, with the newest work.
// - case 2: an ask that hangs longer than stuckAfter does not stop the next: the next starts beside it, its
//   answer is applied, and the answer of the hung one, when it comes, is not (it is older).
// - case 3: dropOlder(): an answer to an ask made before it is not applied.
// - case 4: dropOlder() also drops the ask kept for later.
// - case 5: an ask that throws is not applied and does not stop the next.
// - case 6: once one ask is stuck, one more runs beside it, not one for every ask (a dead stick takes two
//   threads, not the pool).
// - case 7: an ask made while that side run is out waits for it and runs, it is not stranded.
// - case 8: a failure of an ask older than the one applied is not told.

#include <QCoreApplication>
#include <QElapsedTimer>

#include <atomic>
#include <cassert>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

#include "gui/latest_answer.hpp"
#include "hang_limit.hpp"

using seabass::gui::AskKind;
using seabass::gui::LatestAnswer;
using namespace std::chrono_literals;

namespace
{
bool waitUntil(const std::function<bool()> &done, int ms = seabass::tests::HangLimitMs)
{
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    return done();
}

void settle(int ms)
{
    QElapsedTimer clock;
    clock.start();
    while (clock.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
}
}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QObject owner;

    // ---- 1. asks while one is out give one more run ------------------------
    {
        std::atomic<bool> hold{true};
        std::atomic<int> ran{0};
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, AskKind::Drives, [&](int &&answer) { applied.push_back(answer); }, {}, 10s);
        asking.ask([&] { ++ran; while (hold) std::this_thread::sleep_for(2ms); return 1; });
        asking.ask([&] { ++ran; return 2; });
        asking.ask([&] { ++ran; return 3; });  // replaces the one before it
        hold = false;
        assert(waitUntil([&] { return applied.size() == 2; }));
        settle(100);
        assert(ran == 2 && "three asks while one was out are two runs, not three");
        assert(applied == (std::vector<int>{1, 3}) && "the first, then the newest of the rest");
        std::cout << "case 1 (asks while one is out give one more run) OK\n";
    }

    // ---- 2. an ask that hangs does not stop the next -----------------------
    {
        std::atomic<bool> hold{true};
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, AskKind::Drives, [&](int &&answer) { applied.push_back(answer); }, {}, 200ms);
        asking.ask([&] { while (hold) std::this_thread::sleep_for(2ms); return 1; });
        settle(300);  // out longer than stuckAfter
        asking.ask([] { return 2; });
        assert(waitUntil([&] { return applied.size() == 1; }) && "the next ask is answered while the first hangs");
        assert(applied[0] == 2);
        hold = false;
        settle(300);
        assert(applied == (std::vector<int>{2}) && "the older answer, when it comes, is not applied");
        std::cout << "case 2 (an ask that hangs does not stop the next; its late answer is dropped) OK\n";
    }

    // ---- 3. dropOlder() -----------------------------------------------------
    {
        std::atomic<bool> hold{true};
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, AskKind::Drives, [&](int &&answer) { applied.push_back(answer); }, {}, 10s);
        asking.ask([&] { while (hold) std::this_thread::sleep_for(2ms); return 1; });
        settle(50);
        asking.dropOlder();
        hold = false;
        settle(300);
        assert(applied.empty() && "an answer to an ask made before dropOlder() is not applied");
        asking.ask([] { return 5; });
        assert(waitUntil([&] { return applied.size() == 1; }));
        assert(applied[0] == 5);
        std::cout << "case 3 (dropOlder() drops what was asked before) OK\n";
    }

    // ---- 4. dropOlder() also drops the ask kept for later ------------------
    {
        std::atomic<bool> hold{true};
        std::atomic<int> ran{0};
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, AskKind::Drives, [&](int &&answer) { applied.push_back(answer); });
        asking.ask([&] { ++ran; while (hold) std::this_thread::sleep_for(2ms); return 1; });
        asking.ask([&] { ++ran; return 2; });  // kept for later
        asking.dropOlder();                    // what was asked before is out of date, the kept one too
        hold = false;
        settle(400);
        assert(ran == 1 && applied.empty() && "the ask kept before dropOlder() is not run");
        std::cout << "case 4 (dropOlder() drops the ask kept for later) OK\n";
    }

    // ---- 5. an ask that throws ---------------------------------------------
    {
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, AskKind::Drives, [&](int &&answer) { applied.push_back(answer); });
        QString told;
        LatestAnswer<int> telling(&owner, AskKind::Drives, [&](int &&answer) { applied.push_back(answer); },
                                  [&](const QString &why) { told = why; });
        telling.ask([]() -> int { throw std::runtime_error("the drive is gone"); });
        assert(waitUntil([&] { return !told.isEmpty(); }) && told.contains(QStringLiteral("the drive is gone")));
        asking.ask([]() -> int { throw std::runtime_error("the drive is gone"); });
        settle(200);
        assert(applied.empty());
        asking.ask([] { return 9; });
        assert(waitUntil([&] { return applied.size() == 1; }));
        std::cout << "case 5 (an ask that throws is not applied and does not stop the next) OK\n";
    }

    // ---- 6. once one ask is stuck, later asks do not each take a thread ------
    {
        std::atomic<bool> hold{true};
        std::atomic<int> started{0};
        std::atomic<int> concurrent{0};
        std::atomic<int> peak{0};
        LatestAnswer<int> asking(&owner, AskKind::Drives, [&](int &&) {}, {}, 50ms);
        const auto stuckWork = [&] {
            ++started;
            const int now = ++concurrent;
            int seen = peak.load();
            while (now > seen && !peak.compare_exchange_weak(seen, now)) {
            }
            while (hold) std::this_thread::sleep_for(2ms);
            --concurrent;
            return 0;
        };
        asking.ask(stuckWork);
        settle(100);
        for (int i = 0; i < 6; ++i) {  // the same dead stick, asked by plug events or the five second tick
            asking.ask(stuckWork);
            settle(80);
        }
        if (peak > 2 || asking.outstanding() > 2) {
            std::cerr << "asks started " << started << ", at most " << peak << " at once, " << asking.outstanding()
                      << " asks out\n";
        }
        assert(peak <= 2 && asking.outstanding() <= 2 && "a dead stick takes two threads, not the pool");
        hold = false;
        settle(300);
        std::cout << "case 6 (a stuck ask lets one more run beside it, not one for every ask) OK\n";
    }

    // ---- 7. an ask made while a side run is out is not stranded --------------
    {
        std::atomic<bool> hold{true};
        std::atomic<bool> holdSide{true};
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, AskKind::Drives, [&](int &&answer) { applied.push_back(answer); }, {}, 50ms);
        asking.ask([&] { while (hold) std::this_thread::sleep_for(2ms); return 1; });  // A: hangs
        settle(100);
        asking.ask([&] { while (holdSide) std::this_thread::sleep_for(2ms); return 2; });  // B: beside it
        settle(20);
        asking.ask([] { return 3; });  // C: waits for B, as for any run
        holdSide = false;
        assert(waitUntil([&] { return applied.size() == 2; }) && "the newest ask runs when the side run lands");
        assert(applied == (std::vector<int>{2, 3}));
        hold = false;
        settle(200);
        assert(applied == (std::vector<int>{2, 3}) && "the hung ask's late answer is older and is not applied");
        std::cout << "case 7 (the newest ask is not stranded by a side run) OK\n";
    }

    // ---- 8. a stale failure is not told ------------------------------------
    {
        std::atomic<bool> hold{true};
        std::vector<int> applied;
        QString told;
        LatestAnswer<int> asking(&owner, AskKind::Drives, [&](int &&answer) { applied.push_back(answer); },
                                 [&](const QString &why) { told = why; }, 50ms);
        asking.ask([&]() -> int {  // A: hangs, then throws
            while (hold) std::this_thread::sleep_for(2ms);
            throw std::runtime_error("late failure");
        });
        settle(100);
        asking.ask([] { return 2; });  // B: beside it, answered and applied
        assert(waitUntil([&] { return applied.size() == 1; }));
        hold = false;
        settle(400);
        assert(told.isEmpty() && "a failure of an ask older than the one applied is not told");
        std::cout << "case 8 (a failure of an older ask, after a newer was applied, is not told) OK\n";
    }

    std::cout << "latest_answer_test: all passed\n";
    return 0;
}
