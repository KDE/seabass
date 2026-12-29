// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "domain/step_estimate.hpp"

using seabass::domain::StepEstimate;

#define CHECK(cond, msg)                                                                                              \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, msg);                                                \
            std::exit(1);                                                                                             \
        }                                                                                                             \
    } while (0)

namespace
{
// A pretend job counted in steps: each step takes stepMs(i), and the
// estimate is asked every 250 ms, as the overlay's timer and the
// progress signals would.
struct Job
{
    StepEstimate est;
    std::int64_t now = 0;
    std::int64_t done = 0;
    std::int64_t total;
    std::int64_t nextAt = 0;
    explicit Job(std::int64_t steps) : total(steps) { est.restart(0, 0, total); }
    template<typename F>
    void runFor(std::int64_t ms, F stepMs, std::vector<int> *shown = nullptr)
    {
        const std::int64_t until = now + ms;
        if (nextAt <= now) {
            nextAt = now + stepMs(done);
        }
        while (now < until) {
            now += 250;
            while (done < total && nextAt <= now) {
                ++done;
                nextAt += stepMs(done);
            }
            est.update(now, done, total);
            if (shown) {
                shown->push_back(est.etaSeconds());
            }
        }
    }
};

bool within(int shown, double truth, double share)
{
    return shown >= 0 && std::fabs(shown - truth) <= share * truth + 10.0;
}
} // namespace

int main()
{
    // Nothing in the first five seconds, nor before three steps.
    {
        Job job(100);
        job.runFor(4750, [](std::int64_t) { return 500; });
        CHECK(job.est.etaSeconds() == -1, "no time in the first five seconds");
        Job slow(100);
        slow.runFor(5500, [](std::int64_t) { return 2500; });
        CHECK(slow.done == 2, "two steps done");
        CHECK(slow.est.etaSeconds() == -1, "no time before three steps");
        slow.runFor(2500, [](std::int64_t) { return 2500; });
        CHECK(slow.est.etaSeconds() >= 0, "a time after three steps");
    }

    // A new phase starts from nothing: a quick first pass (a step every
    // 100 ms) and then a slow one (a step every 2 s, a new total). The
    // average since the start would say about a minute; the truth is about
    // 180 seconds.
    {
        Job job(200);
        job.runFor(20000, [](std::int64_t) { return 100; });
        CHECK(job.done == 200, "first phase done");
        job.total = 100;
        job.done = 0;
        job.nextAt = job.now;
        job.runFor(20000, [](std::int64_t) { return 2000; });
        const double truth = (job.total - job.done) * 2.0;
        CHECK(within(job.est.etaSeconds(), truth, 0.15), "the slow phase gets its own pace");
    }

    // Steps of 40 seconds each (one slow track after another): a time
    // still comes, and it is about right.
    {
        Job job(12);
        job.runFor(130000, [](std::int64_t) { return 40000; });
        CHECK(job.done == 3, "three slow steps");
        const double truth = (job.total - job.done) * 40.0 - 10.0;
        CHECK(within(job.est.etaSeconds(), truth, 0.15), "slow steps have a pace");
    }

    // Steps alternating 1 s and 3 s: the time falls, changes at most every
    // five seconds, and once the window is full it never steps up. Before
    // that a guess from a few steps may be corrected upwards, a little.
    {
        Job job(400);
        std::vector<int> shown;
        job.runFor(300000, [](std::int64_t i) { return i % 2 == 0 ? 1000 : 3000; }, &shown);
        int previous = -1, changes = 0, first = -1;
        std::int64_t lastChange = -100000;
        for (std::size_t i = 0; i < shown.size(); ++i) {
            const int eta = shown[i];
            if (eta < 0) {
                continue;
            }
            if (first < 0) {
                first = eta;
            }
            if (previous >= 0 && eta != previous) {
                const std::int64_t at = static_cast<std::int64_t>(i) * 250;
                if (at >= StepEstimate::windowMs + StepEstimate::etaEveryMs) {
                    CHECK(eta < previous, "the time never steps up once the window is full");
                } else {
                    CHECK(eta < previous * 1.25, "an early correction upwards stays small");
                }
                CHECK(at - lastChange >= StepEstimate::etaEveryMs, "at most one change in five seconds");
                lastChange = at;
                ++changes;
            }
            previous = eta;
        }
        CHECK(first > 0 && previous < first - 100, "and it falls");
        CHECK(within(previous, (job.total - job.done) * 2.0, 0.15), "and it ends near the truth");
        CHECK(changes > 0, "and it does change");
    }

    // A step that takes far longer than the others: unknown, not a growing
    // number; back once steps come again.
    {
        Job job(1000);
        job.runFor(30000, [](std::int64_t) { return 1000; });
        CHECK(job.est.etaSeconds() > 0, "a time while steps come");
        job.nextAt = job.now + 60000;
        job.runFor(45000, [](std::int64_t) { return 1000; });
        CHECK(job.est.etaSeconds() == -1, "unknown while one step hangs");
        job.runFor(30000, [](std::int64_t) { return 1000; });
        CHECK(job.est.etaSeconds() > 0, "back when steps come again");
        CHECK(within(job.est.etaSeconds(), (job.total - job.done) * 1.0, 0.15), "at the pace after the hang, not with it");
    }

    // Above a day: never shown.
    {
        Job job(100000);
        job.runFor(400000, [](std::int64_t) { return 100000; });
        CHECK(job.done == 4, "four steps");
        CHECK(job.est.etaSeconds() == -1, "no time above 24 hours");
    }

    // All done: no time. The clock going back starts again.
    {
        Job job(20);
        job.runFor(15000, [](std::int64_t) { return 500; });
        CHECK(job.done == 20, "all done");
        CHECK(job.est.etaSeconds() == -1, "no time when all is done");
        StepEstimate est;
        est.restart(10000, 0, 50);
        for (int s = 1; s <= 10; ++s) {
            est.update(10000 + s * 1000, s, 50);
        }
        CHECK(est.etaSeconds() > 0, "a time");
        est.update(5000, 10, 50);
        CHECK(est.etaSeconds() == -1, "the clock going back starts again");
    }

    std::puts("step_estimate_test: all passed");
    return 0;
}
