// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// PrefetchRegistry on its own (#229): what a task writing a stick does to
// the prefetches on it, and what ends its wait. prefetch_yield_test runs
// it under a real save; this covers the corners: the end of the process,
// an owner that went, another stick, a stick that went and came back.

#include <atomic>
#include <cassert>
#include <chrono>
#include <future>
#include <iostream>
#include <thread>

#include "application/prefetch_registry.hpp"

using seabass::application::CancellationToken;
using seabass::application::PrefetchRegistry;
using namespace std::chrono_literals;

namespace
{

// A writer on its own thread, so the test can see it wait.
std::future<PrefetchRegistry::WriteScope> writeAsync(PrefetchRegistry &registry, const std::string &root,
                                                     PrefetchRegistry::WaitOptions options = {})
{
    return std::async(std::launch::async, [&registry, root, options] { return registry.beginWrite(root, options); });
}

bool stillWaiting(std::future<PrefetchRegistry::WriteScope> &writer)
{
    return writer.wait_for(200ms) == std::future_status::timeout;
}

}  // namespace

int main()
{
    // Case 1: a writer cancels the prefetch on its stick and goes on only
    // once it has let go; one on another stick is left alone.
    {
        PrefetchRegistry registry;
        CancellationToken mine;
        CancellationToken other;
        int owner = 0;
        std::atomic<int> reruns{0};
        auto ticket = registry.begin("/media/a/PIONEER", mine, &owner, "k", [&] { ++reruns; });
        auto elsewhere = registry.begin("/media/b/PIONEER", other, &owner, "o", [] {});
        assert(ticket.admitted() && elsewhere.admitted());
        auto writer = writeAsync(registry, "/media/a");
        assert(stillWaiting(writer) && "waits for the prefetch");
        assert(mine.cancelled() && !other.cancelled());
        ticket.release();
        auto scope = writer.get();
        assert(scope.clear() && !scope.stickCameBack());
        assert(reruns == 0 && "not while the task runs");
        scope.leave();
        assert(reruns == 1 && "run again once it is over");
        std::cout << "case 1 (a writer stops its stick's prefetch, waits for it, and has it rerun) OK\n";
    }

    // Case 2: a prefetch asked for while a task writes the stick does not
    // start, and starts once; twice asked is run once.
    {
        PrefetchRegistry registry;
        int owner = 0;
        std::atomic<int> reruns{0};
        auto scope = registry.beginWrite("/media/a");
        assert(scope.clear());
        assert(!registry.begin("/media/a/Engine Library", CancellationToken(), &owner, "k", [&] { ++reruns; }).admitted());
        assert(!registry.begin("/media/a/Engine Library", CancellationToken(), &owner, "k", [&] { ++reruns; }).admitted());
        assert(registry.begin("/media/b/Engine Library", CancellationToken(), &owner, "x", [] {}).admitted());
        scope.leave();
        assert(reruns == 1);
        std::cout << "case 2 (a prefetch asked for during a task starts once, after it) OK\n";
    }

    // Case 3: the end of the process ends a wait on a read that never
    // lets go (a pulled stick), and no prefetch starts after it.
    {
        PrefetchRegistry registry;
        int owner = 0;
        auto stuck = registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [] {});
        auto writer = writeAsync(registry, "/media/a");
        assert(stillWaiting(writer));
        registry.beginShutdown();
        assert(writer.wait_for(5s) == std::future_status::ready);
        assert(writer.get().entered() == PrefetchRegistry::Entered::Quitting);
        assert(!registry.begin("/media/c", CancellationToken(), &owner, "k", [] {}).admitted());
        std::cout << "case 3 (quitting ends the wait on a stuck read) OK\n";
    }

    // Case 4: the task's own Cancel ends the wait at once.
    {
        PrefetchRegistry registry;
        int owner = 0;
        auto stuck = registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [] {});
        PrefetchRegistry::WaitOptions options;
        options.cancel = CancellationToken();
        std::atomic<int> waiting{0};
        options.waitingShownAfter = 50ms;
        options.onWaiting = [&] { ++waiting; };
        auto writer = writeAsync(registry, "/media/a", options);
        assert(stillWaiting(writer));
        assert(waiting == 1 && "said once that it waits");
        options.cancel.cancel();
        registry.wakeWriters();
        assert(writer.wait_for(5s) == std::future_status::ready);
        assert(writer.get().entered() == PrefetchRegistry::Entered::Cancelled);
        std::cout << "case 4 (Cancel ends the wait) OK\n";
    }

    // Case 5: the stick goes while the task waits: the stuck read counts
    // no more, the task waits for the stick. Back verified, it goes on
    // (stickCameBack); back unverified, it ends.
    for (const bool same : {true, false}) {
        PrefetchRegistry registry;
        int owner = 0;
        std::atomic<int> reruns{0};
        auto stuck = registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [&] { ++reruns; });
        PrefetchRegistry::WaitOptions options;
        std::atomic<int> gone{0};
        options.onStickGone = [&] { ++gone; };
        auto writer = writeAsync(registry, "/media/a", options);
        assert(stillWaiting(writer));
        registry.stickGone("/media/a");
        assert(stillWaiting(writer) && "waits for the stick to come back");
        assert(gone == 1);
        registry.stickBack("/media/a", same);
        assert(writer.wait_for(5s) == std::future_status::ready);
        auto scope = writer.get();
        if (same) {
            assert(scope.clear() && scope.stickCameBack());
        } else {
            assert(scope.entered() == PrefetchRegistry::Entered::StickGone);
        }
        scope.leave();
        assert(reruns == (same ? 1 : 0) && "rerun on the same stick only");
        stuck.release();  // the read let go at last: nothing left to do
        assert(registry.liveTicketsForTesting() == 0 && registry.owedForTesting() == 0);
        std::cout << "case 5 (stick gone and back " << (same ? "verified: carries on" : "unverified: ends")
                  << ") OK\n";
    }

    // Case 6: an owner that is gone is not called back.
    {
        PrefetchRegistry registry;
        int owner = 0;
        std::atomic<int> reruns{0};
        auto scope = registry.beginWrite("/media/a");
        assert(!registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [&] { ++reruns; }).admitted());
        registry.forgetOwner(&owner);
        scope.leave();
        assert(reruns == 0);
        std::cout << "case 6 (an owner gone is not called back) OK\n";
    }

    std::cout << "prefetch_registry_test OK\n";
    return 0;
}
