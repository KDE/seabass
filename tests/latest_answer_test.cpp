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
// - case 4: apply() saying false asks again.
// - case 5: an ask that throws is not applied and does not stop the next.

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

using seabass::gui::LatestAnswer;
using namespace std::chrono_literals;

namespace
{
bool waitUntil(const std::function<bool()> &done, int ms)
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
        LatestAnswer<int> asking(&owner, [&](int &&answer) { applied.push_back(answer); return true; }, 10s);
        asking.ask([&] { ++ran; while (hold) std::this_thread::sleep_for(2ms); return 1; });
        asking.ask([&] { ++ran; return 2; });
        asking.ask([&] { ++ran; return 3; });  // replaces the one before it
        hold = false;
        assert(waitUntil([&] { return applied.size() == 2; }, 5000));
        settle(100);
        assert(ran == 2 && "three asks while one was out are two runs, not three");
        assert(applied == (std::vector<int>{1, 3}) && "the first, then the newest of the rest");
        std::cout << "case 1 (asks while one is out give one more run) OK\n";
    }

    // ---- 2. an ask that hangs does not stop the next -----------------------
    {
        std::atomic<bool> hold{true};
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, [&](int &&answer) { applied.push_back(answer); return true; }, 200ms);
        asking.ask([&] { while (hold) std::this_thread::sleep_for(2ms); return 1; });
        settle(300);  // out longer than stuckAfter
        asking.ask([] { return 2; });
        assert(waitUntil([&] { return applied.size() == 1; }, 5000) && "the next ask is answered while the first hangs");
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
        LatestAnswer<int> asking(&owner, [&](int &&answer) { applied.push_back(answer); return true; }, 10s);
        asking.ask([&] { while (hold) std::this_thread::sleep_for(2ms); return 1; });
        settle(50);
        asking.dropOlder();
        hold = false;
        settle(300);
        assert(applied.empty() && "an answer to an ask made before dropOlder() is not applied");
        asking.ask([] { return 5; });
        assert(waitUntil([&] { return applied.size() == 1; }, 5000));
        assert(applied[0] == 5);
        std::cout << "case 3 (dropOlder() drops what was asked before) OK\n";
    }

    // ---- 4. apply() saying no asks again -----------------------------------
    {
        std::atomic<int> ran{0};
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, [&](int &&answer) {
            applied.push_back(answer);
            return applied.size() > 1;  // the first answer does not fit
        });
        asking.ask([&] { return ++ran; });
        assert(waitUntil([&] { return applied.size() == 2; }, 5000));
        settle(100);
        assert(ran == 2 && applied.size() == 2);
        std::cout << "case 4 (an answer that does not fit is asked again) OK\n";
    }

    // ---- 5. an ask that throws ---------------------------------------------
    {
        std::vector<int> applied;
        LatestAnswer<int> asking(&owner, [&](int &&answer) { applied.push_back(answer); return true; });
        asking.ask([]() -> int { throw std::runtime_error("the drive is gone"); });
        settle(200);
        assert(applied.empty());
        asking.ask([] { return 9; });
        assert(waitUntil([&] { return applied.size() == 1; }, 5000));
        std::cout << "case 5 (an ask that throws is not applied and does not stop the next) OK\n";
    }

    std::cout << "latest_answer_test: all passed\n";
    return 0;
}
