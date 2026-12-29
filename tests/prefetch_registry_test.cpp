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
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "application/prefetch_registry.hpp"
#include "hang_limit.hpp"

using seabass::application::CancellationToken;
using seabass::application::PrefetchRegistry;
using namespace std::chrono_literals;

namespace
{

// A writer on its own thread, so the test can see it wait. Not std::async:
// MSVC runs that on a pool, and a later read on the writer's thread would
// count as the writer's own.
std::future<PrefetchRegistry::WriteScope> writeAsync(PrefetchRegistry &registry, const std::string &root,
                                                     PrefetchRegistry::WaitOptions options = {})
{
    std::packaged_task<PrefetchRegistry::WriteScope()> write(
        [&registry, root, options] { return registry.beginWrite(root, options); });
    auto scope = write.get_future();
    std::thread(std::move(write)).detach();
    return scope;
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
        assert(writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready);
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
        options.onWaiting = [&](const std::string &) { ++waiting; };
        auto writer = writeAsync(registry, "/media/a", options);
        assert(stillWaiting(writer));
        assert(waiting == 1 && "said once that it waits");
        options.cancel.cancel();
        assert(writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready);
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
        options.stickIdentity = "uuid-a";
        std::atomic<int> gone{0};
        options.onStickGone = [&] { ++gone; };
        auto writer = writeAsync(registry, "/media/a", options);
        assert(stillWaiting(writer));
        registry.stickGone("/media/a");
        assert(stillWaiting(writer) && "waits for the stick to come back");
        assert(gone == 1);
        registry.stickBack("/media/a", same ? "uuid-a" : "", same);
        assert(writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready);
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

    // A writer of /media/a that waits on a stuck read there, its stick
    // pulled, for the cases below.
    struct Pulled
    {
        PrefetchRegistry registry;
        int owner = 0;
        PrefetchRegistry::Ticket stuck;
        std::future<PrefetchRegistry::WriteScope> writer;
        explicit Pulled(const std::string &identity, const std::string &serial = {})
        {
            stuck = registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [] {});
            PrefetchRegistry::WaitOptions options;
            options.stickIdentity = identity;
            options.stickSerial = serial;
            writer = writeAsync(registry, "/media/a", options);
            assert(stillWaiting(writer));
            registry.stickGone("/media/a");
            assert(stillWaiting(writer));
        }
        PrefetchRegistry::Entered ended()
        {
            const bool ready = writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready;
            if (!ready) {
                registry.beginShutdown();  // let the thread go before failing
            }
            assert(ready && "the wait ended");
            return writer.get().entered();
        }
    };

    // Case 7 (#229 review 1): another stick at the place, even one the
    // stick list calls a return (a stick it awaited for another task): the
    // writer ends, nothing written. Its own stick back is the one that
    // carries on.
    {
        Pulled pulled("uuid-a");
        pulled.registry.stickBack("/media/a", "uuid-b", true);
        assert(pulled.ended() == PrefetchRegistry::Entered::StickGone);
        std::cout << "case 7 (a different strong stick back at the place: the writer ends) OK\n";
    }
    // An exact copy of its stick has the same identity (#626): only the USB
    // serial tells them apart, where both are known.
    for (const std::string serial : {"TWO", "ONE", ""}) {
        Pulled pulled("uuid-a", "ONE");
        pulled.registry.stickBack("/media/a", "uuid-a", true, serial);
        assert(pulled.ended() == (serial == "TWO" ? PrefetchRegistry::Entered::StickGone : PrefetchRegistry::Entered::Clear));
        std::cout << "case 7a (back with the serial '" << serial << "') OK\n";
    }
    // And a stick swapped at the place without the writer seeing its own
    // go (both in one detection): the writer ends too.
    {
        PrefetchRegistry registry;
        int owner = 0;
        auto stuck = registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [] {});
        PrefetchRegistry::WaitOptions options;
        options.stickIdentity = "uuid-a";
        auto writer = writeAsync(registry, "/media/a", options);
        assert(stillWaiting(writer));
        registry.stickBack("/media/a", "uuid-b", false);
        const bool ready = writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready;
        if (!ready) {
            registry.beginShutdown();
        }
        assert(ready && writer.get().entered() == PrefetchRegistry::Entered::StickGone);
        std::cout << "case 7b (another stick at the place, the writer's own never seen to go: it ends) OK\n";
    }

    // Case 8 (#229 review 6): the waits that never ended. Its stick back
    // at another place; a stick with no identity back at its place; a
    // writer that never had a strong identity, its stick back; the folder
    // library closed.
    {
        Pulled pulled("uuid-a");
        pulled.registry.stickBack("/media/a1", "uuid-a", true);
        assert(pulled.ended() == PrefetchRegistry::Entered::StickElsewhere);
        std::cout << "case 8a (its stick back at another place: the writer ends) OK\n";
    }
    {
        Pulled pulled("uuid-a");
        pulled.registry.stickBack("/media/a", "", false);
        assert(pulled.ended() == PrefetchRegistry::Entered::StickGone);
        std::cout << "case 8b (a stick with no identity back at the place: the writer ends) OK\n";
    }
    {
        Pulled pulled("");
        pulled.registry.stickBack("/media/a", "uuid-a", true);
        assert(pulled.ended() == PrefetchRegistry::Entered::StickGone);
        std::cout << "case 8c (a writer with no strong identity: nothing back is trusted) OK\n";
    }
    {
        Pulled pulled("/home/u/folder");
        pulled.registry.libraryClosed("/media/a");
        assert(pulled.ended() == PrefetchRegistry::Entered::LibraryClosed);
        std::cout << "case 8d (the folder library closed: the writer ends) OK\n";
    }

    // Case 9 (#229 review 3): the task's token alone ends its wait. Nobody
    // calls wakeWriters(): a controller's destructor that cancels and
    // then waits for its task is not left waiting.
    {
        PrefetchRegistry registry;
        int owner = 0;
        auto stuck = registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [] {});
        PrefetchRegistry::WaitOptions options;
        options.cancel = CancellationToken();
        auto writer = writeAsync(registry, "/media/a", options);
        assert(stillWaiting(writer));
        CancellationToken byTheController = options.cancel;
        byTheController.cancel();
        const bool ready = writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready;
        if (!ready) {
            registry.wakeWriters();
        }
        assert(ready && "the cancel alone ended the wait");
        assert(writer.get().entered() == PrefetchRegistry::Entered::Cancelled);
        // Made either() of it, the same.
        CancellationToken page;
        PrefetchRegistry::WaitOptions both;
        both.cancel = CancellationToken::either(CancellationToken(), page);
        auto second = writeAsync(registry, "/media/a", both);
        assert(stillWaiting(second));
        page.cancel();
        const bool secondReady = second.wait_for(seabass::tests::HangLimit) == std::future_status::ready;
        if (!secondReady) {
            registry.wakeWriters();
        }
        assert(secondReady && second.get().entered() == PrefetchRegistry::Entered::Cancelled);
        std::cout << "case 9 (the task's own token ends its wait, nobody waking it) OK\n";
    }

    // Case 10 (#229 review 8): either() nests, whichever side holds the
    // nesting; every token in it sets it.
    {
        for (int which = 0; which < 3; ++which) {
            CancellationToken a;
            CancellationToken b;
            CancellationToken c;
            const CancellationToken left = CancellationToken::either(CancellationToken::either(a, b), c);
            const CancellationToken right = CancellationToken::either(a, CancellationToken::either(b, c));
            assert(!left.cancelled() && !right.cancelled());
            (which == 0 ? a : which == 1 ? b : c).cancel();
            assert(left.cancelled() && "either(either(a, b), c)");
            assert(right.cancelled() && "either(a, either(b, c))");
        }
        std::cout << "case 10 (either() nests and keeps every token) OK\n";
    }

    // Case 11: a folder library inside a stick, closed or gone, is not the
    // stick: a writer of the stick waiting on its prefetch is unaffected.
    {
        PrefetchRegistry registry;
        int owner = 0;
        auto stuck = registry.begin("/media/x/PIONEER", CancellationToken(), &owner, "k", [] {});
        PrefetchRegistry::WaitOptions options;
        options.stickIdentity = "uuid-x";
        std::atomic<int> gone{0};
        std::atomic<int> clear{0};
        options.onStickGone = [&] { ++gone; };
        options.onClear = [&] { ++clear; };
        auto writer = writeAsync(registry, "/media/x", options);
        assert(stillWaiting(writer));
        registry.libraryClosed("/media/x/Backups/lib");
        registry.stickGone("/media/x/Backups/lib");
        const bool unaffected = stillWaiting(writer) && gone == 0;
        stuck.release();
        assert(writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready);
        const auto scope = writer.get();
        assert(unaffected && "still waiting on its prefetch, its stick not gone");
        assert(scope.clear() && !scope.stickCameBack() && clear == 1);
        std::cout << "case 11 (a folder library inside the stick closed or gone: the writer is unaffected) OK\n";
    }

    // Case 11b (#619): the stick went while the task wrote, back since or not,
    // and only that. Before the wait ended Clear it is stickCameBack()'s.
    {
        PrefetchRegistry registry;
        PrefetchRegistry::WaitOptions options;
        options.stickIdentity = "uuid-a";
        auto scope = writeAsync(registry, "/media/a", options).get();
        assert(scope.clear() && !scope.stickWent());
        registry.libraryClosed("/media/a");
        assert(scope.interrupted() && !scope.stickWent() && "a folder library closed is no pull");
        registry.stickGone("/media/b");
        assert(!scope.stickWent() && "another stick");
        registry.stickGone("/media/a");
        assert(scope.stickWent());
        registry.stickBack("/media/a", "uuid-a", true);
        assert(scope.stickWent() && "it did go, though it is back");
        scope.leave();

        auto swapped = writeAsync(registry, "/media/a", options).get();
        assert(swapped.clear() && !swapped.stickWent() && "the next task starts anew");
        registry.stickBack("/media/a", "", false);
        assert(!swapped.stickWent() && "a stick nobody can tell apart may be its own");
        registry.stickBack("/media/a", "uuid-b", false);
        assert(swapped.stickWent() && "another stick is there now");
        swapped.leave();

        auto last = writeAsync(registry, "/media/a", options).get();
        registry.beginShutdown();
        assert(last.interrupted() && !last.stickWent() && "the process ending is no pull");
        std::cout << "case 11b (the stick went while the task wrote) OK\n";
    }

    // The reads the user asked for (#271). Off, as it is except on Windows,
    // a save and a read do not wait for each other.
    const CancellationToken none;
    const bool byDefault = PrefetchRegistry::readsHoldUpWrites();
#if defined(_WIN32)
    assert(byDefault);
#else
    assert(!byDefault);
#endif
    (void)byDefault;
    PrefetchRegistry::setReadsHoldUpWritesForTesting(false);
    {
        PrefetchRegistry registry;
        auto read = registry.beginRead("/media/a/m.db", CancellationToken(), none, true);
        auto writer = writeAsync(registry, "/media/a");
        assert(writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready && writer.get().clear());
        std::cout << "case 12 (switched off, nobody waits) OK\n";
    }
    PrefetchRegistry::setReadsHoldUpWritesForTesting(true);
    const auto readAsync = [&none](PrefetchRegistry &registry, const std::string &path) {
        return std::async(std::launch::async,
                          [&registry, &none, path] { registry.beginRead(path, CancellationToken(), none, true).release(); });
    };

    // Case 13: a writer waits for a read, and says for what, again when
    // that changes. The reading thread's next read is let through, or the
    // two would wait for each other; another thread's waits for the writer.
    {
        PrefetchRegistry registry;
        CancellationToken stop;
        PrefetchRegistry::Ticket first;
        PrefetchRegistry::Ticket second;
        std::thread([&] {
            const seabass::application::ReadingFor page(none, "Sync");
            second = registry.beginRead("/media/a/hm.db", CancellationToken(), none, true);
        }).join();
        std::mutex mutex;
        std::vector<std::string> said;
        PrefetchRegistry::WaitOptions options;
        options.waitingShownAfter = 50ms;
        options.onWaiting = [&](const std::string &what) {
            std::lock_guard<std::mutex> lock(mutex);
            said.push_back(what);
        };
        const seabass::application::ReadingFor page(none, "Library Health");
        first = registry.beginRead("/media/a/m.db", stop, none, true);
        auto writer = writeAsync(registry, "/media/a", options);
        assert(stillWaiting(writer) && stop.cancelled());
        auto nested = registry.beginRead("/media/a/m.db", CancellationToken(), none, true);
        assert(nested.admitted() && "a read inside a read does not wait");
        auto other = readAsync(registry, "/media/a/m.db");
        assert(other.wait_for(200ms) == std::future_status::timeout && "a new read waits");
        assert(readAsync(registry, "/media/b/m.db").wait_for(seabass::tests::HangLimit) == std::future_status::ready && "not on another stick");
        second.release();
        assert(stillWaiting(writer));
        first.release();
        assert(stillWaiting(writer) && "the one inside is still open");
        nested.release();
        assert(writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready);
        auto scope = writer.get();
        assert(scope.clear());
        assert((said == std::vector<std::string>{"Sync", "Library Health"}));
        assert(other.wait_for(200ms) == std::future_status::timeout && "until the writer is done");
        scope.leave();
        assert(other.wait_for(seabass::tests::HangLimit) == std::future_status::ready);
        std::cout << "case 13 (a writer and the user's reads wait for each other, never both) OK\n";
    }

    // Case 14: the writer's own reads, before and during; the GUI thread's;
    // and a prefetch's, whose ticket was taken on another thread.
    {
        PrefetchRegistry registry;
        auto before = registry.beginRead("/media/a/m.db", CancellationToken(), none, true);
        auto scope = registry.beginWrite("/media/a");
        assert(scope.clear() && "its own read is not waited for");
        registry.beginRead("/media/a/m.db", CancellationToken(), none, true).release();
        auto gui = std::async(std::launch::async, [&] { return registry.beginRead("/media/a/m.db", CancellationToken(), none, false); });
        assert(gui.wait_for(seabass::tests::HangLimit) == std::future_status::ready && !gui.get().admitted());
        scope.leave();
        before.release();

        int owner = 0;
        auto ticket = registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [] {});
        auto writer = writeAsync(registry, "/media/a");
        assert(stillWaiting(writer));
        auto work = std::async(std::launch::async, [&] {
            ticket.workingHere();
            registry.beginRead("/media/a/m.db", CancellationToken(), none, true).release();
            ticket.release();
        });
        assert(work.wait_for(seabass::tests::HangLimit) == std::future_status::ready && "a prefetch that has begun may read");
        assert(writer.wait_for(seabass::tests::HangLimit) == std::future_status::ready && writer.get().clear());
        std::cout << "case 14 (the writer's own reads, the GUI thread's and a prefetch's do not wait) OK\n";
    }

    // Case 15: what ends a read's wait: its token, its page's, the end of
    // the process; and the stick going (the read ends too, #271).
    for (const std::string how : {"token", "page", "quit", "stick"}) {
        PrefetchRegistry registry;
        auto scope = registry.beginWrite("/media/a");
        CancellationToken token;
        CancellationToken pageToken;
        auto read = std::async(std::launch::async, [&] {
            const seabass::application::ReadingFor page(pageToken, "Sync");
            try {
                return registry.beginRead("/media/a/m.db", CancellationToken(), token, true).admitted() ? "admitted" : "let go";
            } catch (const seabass::application::OperationCancelled &) {
                return "cancelled";
            }
        });
        assert(read.wait_for(200ms) == std::future_status::timeout);
        if (how == "token") {
            token.cancel();
        } else if (how == "page") {
            pageToken.cancel();
        } else if (how == "quit") {
            registry.beginShutdown();
        } else {
            registry.stickGone("/media/a");
        }
        assert(read.wait_for(seabass::tests::HangLimit) == std::future_status::ready);
        assert(read.get() == std::string("cancelled"));
        std::cout << "case 15 (a waiting read ends: " << how << ") OK\n";
    }

    // Case 16: a page is told as a task begins to write its stick, and
    // writing() says so until the task is over.
    {
        PrefetchRegistry registry;
        int page = 0;
        int told = 0;
        registry.watchWrites(&page, "/media/a/PIONEER", [&] { ++told; });
        {
            const auto elsewhere = registry.beginWrite("/media/ab");
            assert(told == 0 && !registry.writing("/media/a/PIONEER"));
        }
        {
            const auto scope = registry.beginWrite("/media/a");
            assert(told == 1 && registry.writing("/media/a/PIONEER"));
        }
        assert(told == 1 && !registry.writing("/media/a/PIONEER"));
        registry.forgetWriteWatch(&page);
        const auto scope = registry.beginWrite("/media/a");
        assert(told == 1);
        std::cout << "case 16 (a page is told of a write) OK\n";
    }

    // Case 17: a read beside a save pauses and tries again only while a
    // task of another thread really writes that stick (#371): not for one
    // that still waits for the reads, not on the task's own thread, not on
    // another stick, and not for a read no page can cancel.
    {
        PrefetchRegistry registry;
        const seabass::application::ReadingFor page(CancellationToken(), "Browse");
        const auto asked = [&registry](const std::string &path) {
            return std::async(std::launch::async, [&registry, path] {
                       const seabass::application::ReadingFor page(CancellationToken(), "Browse");
                       return registry.pauseWhileWritten(path, 0ms);
                   }).get();
        };
        assert(!asked("/media/a/m.db") && "nobody writes");
        int owner = 0;
        auto ticket = registry.begin("/media/a/PIONEER", CancellationToken(), &owner, "k", [] {});
        auto writer = writeAsync(registry, "/media/a");
        assert(stillWaiting(writer));
        assert(!asked("/media/a/m.db") && "it waits, and has written nothing");
        ticket.release();
        auto scope = writer.get();
        assert(scope.clear() && asked("/media/a/m.db") && !asked("/media/b/m.db"));
        const bool noPage = std::async(std::launch::async, [&] { return registry.pauseWhileWritten("/media/a/m.db", 0ms); }).get();
        assert(!noPage);
        {
            const auto mine = registry.beginWrite("/media/c");
            assert(!registry.pauseWhileWritten("/media/c/m.db", 0ms) && "its own task's read");
        }
        assert(registry.pauseWhileWritten("/media/a/m.db", 0ms));
        // The pause ends with it, or with the task.
        const auto began = std::chrono::steady_clock::now();
        assert(registry.pauseWhileWritten("/media/a/m.db", 150ms));
        assert(std::chrono::steady_clock::now() - began >= 150ms);
        auto long_ = std::async(std::launch::async, [&] {
            const seabass::application::ReadingFor page(CancellationToken(), "Browse");
            return registry.pauseWhileWritten("/media/a/m.db", 60s);
        });
        assert(long_.wait_for(200ms) == std::future_status::timeout);
        scope.leave();
        assert(long_.wait_for(seabass::tests::HangLimit) == std::future_status::ready && long_.get());
        assert(!asked("/media/a/m.db"));
        std::cout << "case 17 (a read pauses while a save writes its stick) OK\n";
    }

    // Case 18: what else ends that pause: the page's token, the end of the
    // process, and the stick going.
    for (const std::string how : {"page", "quit", "stick"}) {
        PrefetchRegistry registry;
        auto scope = registry.beginWrite("/media/a");
        CancellationToken pageToken;
        auto read = std::async(std::launch::async, [&] {
            const seabass::application::ReadingFor page(pageToken, "Browse");
            try {
                registry.pauseWhileWritten("/media/a/m.db", 60s);
                return "went on";
            } catch (const seabass::application::OperationCancelled &) {
                return "cancelled";
            }
        });
        assert(read.wait_for(200ms) == std::future_status::timeout);
        if (how == "page") {
            pageToken.cancel();
        } else if (how == "quit") {
            registry.beginShutdown();
        } else {
            registry.stickGone("/media/a");
        }
        assert(read.wait_for(seabass::tests::HangLimit) == std::future_status::ready);
        assert(read.get() == std::string("cancelled"));
        std::cout << "case 18 (a pausing read ends: " << how << ") OK\n";
    }

    std::cout << "prefetch_registry_test OK\n";
    return 0;
}
