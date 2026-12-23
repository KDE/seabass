// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The watchdog of a running save (gui/edit/save_activity.hpp, #144): a save that makes no progress says where it
// stopped, one that moves says nothing. The stuck change is a worker waiting on a gate, which the test opens.

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#include "gui/edit/save_activity.hpp"
#include "hang_limit.hpp"

using namespace std::chrono_literals;
namespace activity = seabass::gui::save_activity;

namespace
{
struct Told
{
    std::mutex lock;
    std::condition_variable heard;
    std::vector<QString> messages;

    void add(const QString &text)
    {
        {
            const std::lock_guard<std::mutex> guard(lock);
            messages.push_back(text);
        }
        heard.notify_all();
    }

    bool waitFor(std::size_t count, std::chrono::milliseconds limit)
    {
        std::unique_lock<std::mutex> guard(lock);
        return heard.wait_for(guard, limit, [&] { return messages.size() >= count; });
    }

    std::size_t size()
    {
        const std::lock_guard<std::mutex> guard(lock);
        return messages.size();
    }
};

struct Gate
{
    std::mutex lock;
    std::condition_variable opened;
    bool isOpen = false;

    void open()
    {
        {
            const std::lock_guard<std::mutex> guard(lock);
            isOpen = true;
        }
        opened.notify_all();
    }

    void wait()
    {
        std::unique_lock<std::mutex> guard(lock);
        opened.wait(guard, [&] { return isOpen; });
    }
};
}  // namespace

int main()
{
    activity::setStallAfterForTesting(200ms, 20ms);

    // A change that never ends: the watchdog names the stage and the change, and says it again while it goes on.
    {
        Told told;
        activity::setStallObserverForTesting([&](const QString &text) { told.add(text); });
        Gate gate;
        bool began = false;
        std::mutex beganLock;
        std::condition_variable beganHeard;
        std::thread worker([&] {
            activity::Scope scope;
            activity::stage(QStringLiteral("loop: undo copy done"));
            activity::change(3, 10, QStringLiteral("artwork:engine:1307"));
            {
                const std::lock_guard<std::mutex> guard(beganLock);
                began = true;
            }
            beganHeard.notify_all();
            gate.wait();  // the change that does not return
        });
        {
            std::unique_lock<std::mutex> guard(beganLock);
            beganHeard.wait(guard, [&] { return began; });
        }
        assert(told.waitFor(1, seabass::tests::HangLimit) && "a save with no progress says so");
        {
            const std::lock_guard<std::mutex> guard(told.lock);
            const QString &text = told.messages.front();
            std::cout << "said: " << text.toStdString() << "\n";
            assert(text.contains(QStringLiteral("change 3 of 10 (artwork:engine:1307)")) && "it names the change");
            assert(text.contains(QStringLiteral("stage \"loop: undo copy done\"")) && "and the stage");
            assert(text.contains(QStringLiteral("descriptors waiting to be closed: ")) && "and what waits to be closed");
        }
        const QString snap = activity::snapshot();
        assert(snap.contains(QStringLiteral("change 3 of 10")) && "a test that gives up can read the same from snapshot()");
        assert(told.waitFor(2, seabass::tests::HangLimit) && "and it says so again while the stall goes on");
        gate.open();
        worker.join();
        assert(activity::snapshot().isEmpty() && "a save that has ended is not watched");
        const std::size_t after = told.size();
        std::this_thread::sleep_for(500ms);
        assert(told.size() == after && "nothing more is said once it has ended");
        std::cout << "case 1 (a save with no progress names its stage and change) OK\n";
    }

    // A save that moves, though slowly, says nothing.
    {
        Told told;
        activity::setStallObserverForTesting([&](const QString &text) { told.add(text); });
        std::thread worker([&] {
            activity::Scope scope;
            for (int i = 1; i <= 25; ++i) {
                activity::change(static_cast<std::size_t>(i), 25, QStringLiteral("change-%1").arg(i));
                std::this_thread::sleep_for(40ms);
            }
        });
        worker.join();
        assert(told.size() == 0 && "progress every 40 ms against a stall at 200 ms says nothing");
        std::cout << "case 2 (a save that moves says nothing) OK\n";
    }

    // A wait the page says is reported as a wait, not as a stall; asking again for the same wait (every retry does) is no
    // progress, so it is still reported after the time; and a later stage names no change.
    {
        Told told;
        activity::setStallObserverForTesting([&](const QString &text) { told.add(text); });
        Gate gate;
        std::thread worker([&] {
            activity::Scope scope;
            activity::change(7, 9, QStringLiteral("artwork:last"));
            activity::changesOver();
            for (int i = 0; i < 40; ++i) {
                activity::stage(QStringLiteral("waiting: for the stick to come back"));
                std::this_thread::sleep_for(20ms);
            }
            gate.wait();
        });
        assert(told.waitFor(1, seabass::tests::HangLimit) && "a wait that goes on is reported");
        {
            const std::lock_guard<std::mutex> guard(told.lock);
            const QString &text = told.messages.front();
            std::cout << "said: " << text.toStdString() << "\n";
            assert(text.startsWith(QStringLiteral("save waiting: ")) && "as a wait");
            assert(!text.contains(QStringLiteral("stalled")));
            assert(text.contains(QStringLiteral("waiting: for the stick to come back")));
            assert(!text.contains(QStringLiteral("change 7 of 9")) && "no change once the changes are over");
        }
        gate.open();
        worker.join();
        std::cout << "case 3 (a wait is reported as a wait, with no change named after the loop) OK\n";
    }

    activity::setStallObserverForTesting({});
    std::cout << "All save_activity tests passed." << std::endl;
    return 0;
}
