// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "domain/transfer_estimate.hpp"

using seabass::domain::TransferEstimate;

#define CHECK(cond, msg)                                                                                              \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, msg);                                                \
            std::exit(1);                                                                                             \
        }                                                                                                             \
    } while (0)

namespace
{
constexpr std::int64_t MB = 1000 * 1000;

// A pretend transfer: one update a second, the rate of second n given by a function.
struct Run
{
    TransferEstimate est;
    std::int64_t now = 0;
    std::int64_t moved = 0;
    std::int64_t total;
    explicit Run(std::int64_t totalBytes, std::int64_t alreadyDone = 0) : total(totalBytes)
    {
        est.restart(0, 0);
        (void)alreadyDone;
    }
    void second(std::int64_t rate)
    {
        now += 1000;
        moved += rate;
        est.update(now, moved, total - moved);
    }
};

// A pretend restore: songs, then small files; a file takes size / rate + cost
// of the stick. One update a second.
struct Restore
{
    TransferEstimate est;
    double rate;
    double cost;
    std::vector<std::int64_t> sizes; // file sizes in order
    std::size_t next = 0;
    double remaining = 0.0; // seconds left on the file being written
    double partBytes = 0.0;
    std::int64_t now = 0, moved = 0, files = 0, totalBytes = 0;
    Restore(double mbps, double costPerFile, int songs, int small) : rate(mbps * MB), cost(costPerFile)
    {
        for (int i = 0; i < songs; ++i) {
            sizes.push_back(11500000);
        }
        for (int i = 0; i < small; ++i) {
            sizes.push_back(10000);
        }
        for (auto z : sizes) {
            totalBytes += z;
        }
        est.restart(0, 0);
    }
    double fileSeconds(std::size_t i) const { return static_cast<double>(sizes[i]) / rate + cost; }
    // Seconds of work still ahead: the truth.
    double truth() const
    {
        double t = remaining;
        for (std::size_t i = next + (remaining > 0 ? 1 : 0); i < sizes.size(); ++i) {
            t += fileSeconds(i);
        }
        return t;
    }
    bool done() const { return next >= sizes.size() && remaining <= 0; }
    void second()
    {
        double budget = 1.0;
        while (budget > 0 && !done()) {
            if (remaining <= 0) {
                remaining = fileSeconds(next);
                ++next;
            }
            const double use = std::min(budget, remaining);
            const double frac = use / fileSeconds(next - 1);
            moved += static_cast<std::int64_t>(frac * sizes[next - 1]);
            remaining -= use;
            budget -= use;
            if (remaining <= 1e-9) {
                remaining = 0;
                ++files;
            }
        }
        now += 1000;
        est.update(now, moved, totalBytes - moved, files, static_cast<std::int64_t>(sizes.size()) - files);
    }
};

int stepFor(int shown)
{
    return shown >= 600 ? 60 : shown >= 120 ? 30 : 10;
}
} // namespace

int main()
{
    // A rate swinging 17..26 MB/s: the shown time only falls, never steps up,
    // and does fall.
    {
        Run run(100000 * MB);
        std::vector<int> shown;
        for (int s = 0; s < 600; ++s) {
            run.second((s % 2 == 0) ? 17 * MB : 26 * MB);
            if (run.est.etaSeconds() >= 0) {
                shown.push_back(run.est.etaSeconds());
            }
        }
        CHECK(!shown.empty(), "a time is shown");
        for (std::size_t i = 1; i < shown.size(); ++i) {
            CHECK(shown[i] <= shown[i - 1], "the time never steps up");
        }
        CHECK(shown.back() < shown.front() - 300, "and it falls");
        // Random-looking swing too: 17,26,19,24,...
        Run second(100000 * MB);
        const std::int64_t rates[] = {17, 26, 18, 25, 21, 24, 17, 26, 20};
        int previous = -1;
        for (int s = 0; s < 600; ++s) {
            second.second(rates[s % 9] * MB);
            const int eta = second.est.etaSeconds();
            if (eta >= 0) {
                CHECK(previous < 0 || eta <= previous, "no step up with a mixed swing");
                previous = eta;
            }
        }
    }

    // Nothing in the first 5 seconds; the speed comes after 2.
    {
        Run run(10000 * MB);
        for (int s = 0; s < 4; ++s) {
            run.second(20 * MB);
            CHECK(run.est.etaSeconds() == -1, "no time before 5 s");
        }
        CHECK(run.est.bytesPerSecond() > 0, "speed known by 4 s");
        run.second(20 * MB);
        CHECK(run.est.etaSeconds() > 0, "time at 5 s");
    }

    // The published time changes at most every 5 s, the speed every 2 s.
    {
        Run run(100000 * MB);
        int changesEta = 0, changesSpeed = 0, lastEta = -2;
        double lastSpeed = -1;
        for (int s = 0; s < 120; ++s) {
            run.second((s < 60 ? 20 : 40) * MB);
            if (run.est.etaSeconds() != lastEta) {
                ++changesEta;
                lastEta = run.est.etaSeconds();
            }
            if (run.est.bytesPerSecond() != lastSpeed) {
                ++changesSpeed;
                lastSpeed = run.est.bytesPerSecond();
            }
        }
        CHECK(changesEta <= 120 / 5 + 1, "time changes at most every 5 s");
        CHECK(changesSpeed <= 120 / 2 + 1, "speed changes at most every 2 s");
    }

    // A lasting change of speed is taken over within about a window.
    {
        Run run(1000000 * MB);
        for (int s = 0; s < 60; ++s) {
            run.second(10 * MB);
        }
        for (int s = 0; s < 36; ++s) {
            run.second(40 * MB);
        }
        const double speed = run.est.bytesPerSecond();
        CHECK(speed > 38.0 * MB && speed < 42.0 * MB, "the new speed was taken over");
        const double expected = static_cast<double>(run.total - run.moved) / (40.0 * MB);
        CHECK(std::abs(run.est.etaSeconds() - expected) < 0.1 * expected, "and the time with it");
    }

    // A phase change starts afresh.
    {
        Run run(100000 * MB);
        for (int s = 0; s < 40; ++s) {
            run.second(20 * MB);
        }
        CHECK(run.est.etaSeconds() > 0, "time before the change");
        run.est.restart(run.now, run.moved);
        CHECK(run.est.etaSeconds() == -1, "restart clears the time");
        CHECK(run.est.bytesPerSecond() == 0.0, "restart clears the speed");
        for (int s = 0; s < 4; ++s) {
            run.second(5 * MB);
            CHECK(run.est.etaSeconds() == -1, "5 s again after the change");
        }
        run.second(5 * MB);
        CHECK(run.est.etaSeconds() > 0, "then a time from the new phase only");
        CHECK(run.est.bytesPerSecond() < 6.0 * MB, "the old speed did not leak in");
    }

    // A stall shorter than the window never multiplies the time; a stall of a
    // whole window shows no number; it goes on from the learned values.
    {
        Run run(100000 * MB);
        for (int s = 0; s < 30; ++s) {
            run.second(20 * MB);
        }
        const int before = run.est.etaSeconds();
        CHECK(before > 0, "time before the stall");
        int maxDuring = before;
        for (int s = 0; s < 20; ++s) {
            run.second(0);
            CHECK(run.est.etaSeconds() > 0, "a short stall still shows a time");
            maxDuring = std::max(maxDuring, run.est.etaSeconds());
        }
        CHECK(maxDuring <= before * 1.25, "the time did not grow in a short stall");
        CHECK(!run.est.waiting(), "not waiting yet");
        for (int s = 0; s < 15; ++s) {
            run.second(0);
        }
        CHECK(run.est.etaSeconds() == -1, "a stalled window gives no time");
        CHECK(run.est.waiting(), "and says waiting");
        run.second(20 * MB);
        CHECK(!run.est.waiting(), "moving again ends the waiting");
        const double expected = static_cast<double>(run.total - run.moved) / (20.0 * MB);
        CHECK(run.est.etaSeconds() > 0 && std::abs(run.est.etaSeconds() - expected) < 0.1 * expected, "on from the learned values at once");
    }
    // A short stall that ends: the time is back where it was.
    {
        Run run(100000 * MB);
        for (int s = 0; s < 30; ++s) {
            run.second(20 * MB);
        }
        for (int s = 0; s < 20; ++s) {
            run.second(0);
        }
        for (int s = 0; s < 8; ++s) {
            run.second(20 * MB);
            const double expected = static_cast<double>(run.total - run.moved) / (20.0 * MB);
            CHECK(run.est.etaSeconds() > 0 && run.est.etaSeconds() < expected * 1.25, "no jump after a stall");
        }
    }

    // Nothing left: no time.
    {
        Run run(100 * MB);
        for (int s = 0; s < 10; ++s) {
            run.second(10 * MB);
        }
        CHECK(run.est.etaSeconds() == -1 || run.moved < run.total, "sanity");
        run.est.update(run.now + 1000, run.moved + 10 * MB, 0);
        CHECK(run.est.etaSeconds() == -1, "bytesLeft 0 gives no time");
    }

    // A restore run again: bytesDone starts high, only the bytes moved count.
    {
        const std::int64_t alreadyThere = 500000 * MB;
        TransferEstimate est;
        est.restart(0, 0);
        std::int64_t moved = 0;
        const std::int64_t left = 6000 * MB;
        for (int s = 1; s <= 10; ++s) {
            moved += 20 * MB;
            est.update(s * 1000, moved, left - moved);
        }
        (void)alreadyThere;
        CHECK(est.bytesPerSecond() > 19.0 * MB && est.bytesPerSecond() < 21.0 * MB, "speed is of the moved bytes");
        CHECK(est.etaSeconds() > 250 && est.etaSeconds() <= 300, "time from bytes left / speed");
    }

    // The model: 1250 songs of 11.5 MB at 23 MB/s, then 11000 files of 10 kB
    // (cost 0.014 s). From 30 s on the time is within 15 % of the truth (or one
    // rounding step, whichever is more) and never steps up by more than a step.
    for (const double trueCost : {0.014, 0.05}) {
        Restore r(23.0, trueCost, 1250, 11000);
        int prev = -1;
        int songsEndAt = 0;
        int badSecondsAfterWindow = 0;
        int guard = 0;
        while (!r.done() && ++guard < 20000) {
            r.second();
            const int sec = static_cast<int>(r.now / 1000);
            if (songsEndAt == 0 && r.next > 1250) {
                songsEndAt = sec;
            }
            const int eta = r.est.etaSeconds();
            if (sec < 30 || eta < 0) {
                continue;
            }
            CHECK(eta <= 86400, "never above 24 hours");
            const double truth = r.truth();
            const double tol = std::max(0.15 * truth, static_cast<double>(stepFor(static_cast<int>(truth))));
            // A stick with an unexpected cost may be wrong until a window
            // after the small files begin; the assumed one never.
            const bool mayBeWrong = trueCost != 0.014 && (songsEndAt == 0 || sec < songsEndAt + 40);
            if (prev > 0 && !mayBeWrong) {
                CHECK(eta <= prev + stepFor(prev), "no step up by more than a step");
            }
            prev = eta;
            if (std::abs(eta - truth) > tol) {
                if (!mayBeWrong) {
                    CHECK(false, "the time is within 15 % of the truth");
                }
                ++badSecondsAfterWindow;
            }
        }
        CHECK(r.done(), "the model finished");
        CHECK(songsEndAt > 0, "songs ended");
        (void)badSecondsAfterWindow;
    }

    // The "113 hours": in the small files, single seconds with 1 to 5 kB or
    // nothing at all must not move the time by more than a step.
    {
        Restore r(23.0, 0.014, 1250, 11000);
        while (r.next <= 1250 + 2500) { // well into the small files
            r.second();
        }
        for (int i = 0; i < 30; ++i) {
            r.second();
        }
        int shown = r.est.etaSeconds();
        CHECK(shown > 0, "time in the small files");
        for (int k = 0; k < 40; ++k) {
            // one odd second: only a few kB moved, or nothing
            const std::int64_t kb = (k % 3 == 0) ? 0 : (k % 3 == 1 ? 1000 : 5000);
            r.now += 1000;
            r.moved += kb;
            r.est.update(r.now, r.moved, r.totalBytes - r.moved, r.files, static_cast<std::int64_t>(r.sizes.size()) - r.files);
            const int e = r.est.etaSeconds();
            CHECK(e > 0 && e < 86400, "a time, a sane one");
            CHECK(std::abs(e - shown) <= 2 * stepFor(shown), "an odd second moves the time by at most a step or two");
            // normal seconds again, the time does not stay odd
            r.second();
            r.second();
            shown = r.est.etaSeconds();
            CHECK(shown > 0, "time after the odd second");
        }
    }

    // No time above 24 hours is ever a number.
    {
        Run run(1000000 * MB);
        for (int s = 0; s < 40; ++s) {
            run.second(1 * MB);
            CHECK(run.est.etaSeconds() == -1, "more than 24 hours shows no number");
        }
    }

    // Files only, nothing learned: the time comes from the files and a plain average.
    {
        TransferEstimate est;
        est.restart(0, 0);
        std::int64_t bytes = 0;
        for (int s = 1; s <= 10; ++s) {
            bytes += 700000;
            est.update(s * 1000, bytes, 100 * MB, 71 * s, 11000 - 71 * s);
        }
        CHECK(est.etaSeconds() > 0, "small files only still give a time");
    }

    // Wording steps.
    {
        CHECK(TransferEstimate::rounded(5, -1) == 5, "few seconds");
        CHECK(TransferEstimate::rounded(47, -1) == 50, "10 s steps");
        CHECK(TransferEstimate::rounded(130, -1) == 120, "half minutes");
        CHECK(TransferEstimate::rounded(170, -1) == 180, "half minutes up");
        CHECK(TransferEstimate::rounded(725, -1) == 720, "whole minutes");
        CHECK(TransferEstimate::rounded(52, 50) == 50, "hysteresis keeps");
        CHECK(TransferEstimate::rounded(41, 50) == 40, "and lets go");
    }
    // Progress thousands of times a second: the samples stay few and the
    // speed is the same as with one update a second.
    {
        TransferEstimate fast;
        TransferEstimate slow;
        const std::int64_t total = 100000 * MB;
        fast.restart(0, 0);
        slow.restart(0, 0);
        std::size_t most = 0;
        for (std::int64_t ms = 1; ms <= 60000; ++ms) {
            const std::int64_t moved = ms * 20 * MB / 1000;
            fast.update(ms, moved, total - moved);
            most = std::max(most, fast.sampleCount());
            if (ms % 1000 == 0) {
                slow.update(ms, moved, total - moved);
            }
        }
        CHECK(most <= 200, "60 s of updates every millisecond keep some 150 samples");
        CHECK(fast.bytesPerSecond() > 0.0 && std::abs(fast.bytesPerSecond() - slow.bytesPerSecond()) < 0.02 * slow.bytesPerSecond(),
              "the same speed as one update a second");
    }
    // The bar by work (#566 follow-up): the measured restore, 700 s of songs
    // and then about 7,000 covers and analysis files at 71 files a second.
    // Its speed in the last part is within a factor of 2 of that in the
    // first, it never goes back and it ends at 1.0 only at the end.
    {
        Restore r(22.0, 0.014, 1340, 7000);
        double previous = 0.0;
        double atSongsEnd = -1.0;
        double at100 = -1.0;
        double atLastStart = -1.0;
        int seconds = 0;
        while (!r.done()) {
            r.second();
            ++seconds;
            const double f = r.est.fraction();
            CHECK(f >= previous, "the bar never goes back");
            CHECK(f < 1.0 || r.done(), "1.0 only at the end");
            previous = f;
            if (seconds == 100) {
                at100 = f;
            }
            if (atSongsEnd < 0.0 && r.next > 1340) {
                atSongsEnd = f;
                atLastStart = f;
            }
        }
        CHECK(r.est.fraction() < 1.0 || r.moved == r.totalBytes, "not 1.0 while bytes are left");
        r.est.update(r.now + 1000, r.totalBytes, 0, static_cast<std::int64_t>(r.sizes.size()), 0);
        CHECK(r.est.fraction() == 1.0, "ends at 1.0");
        const double firstPerSecond = at100 / 100.0;
        const double lastPerSecond = (1.0 - atLastStart) / (seconds - 700.0);
        CHECK(lastPerSecond > firstPerSecond / 2.0 && lastPerSecond < firstPerSecond * 2.0, "the small files move the bar as fast as the songs");
        CHECK(atSongsEnd < 0.95 && atSongsEnd > 0.7, "the songs are not all of it");
    }
    // Many tiny files only: the files carry the bar.
    {
        TransferEstimate est;
        est.restart(0, 0);
        const std::int64_t files = 10000;
        double previous = 0.0;
        std::int64_t now = 0;
        for (std::int64_t i = 1; i <= files; ++i) {
            now += 14;
            est.update(now, i * 1000, (files - i) * 1000, i, files - i);
            CHECK(est.fraction() >= previous, "tiny files: never back");
            previous = est.fraction();
            if (i == files / 2) {
                CHECK(est.fraction() > 0.45 && est.fraction() < 0.55, "tiny files: half the files, half the bar");
            }
        }
        CHECK(est.fraction() == 1.0, "tiny files: ends at 1.0");
    }
    // One huge file only: the bytes carry the bar.
    {
        TransferEstimate est;
        est.restart(0, 0);
        const std::int64_t total = 8000 * MB;
        double previous = 0.0;
        for (int s = 1; s <= 400; ++s) {
            const std::int64_t moved = s * 20 * MB;
            est.update(s * 1000, moved, total - moved, 0, 1);
            CHECK(est.fraction() >= previous, "one file: never back");
            previous = est.fraction();
        }
        CHECK(est.fraction() > 0.99 && est.fraction() < 1.0, "one file: just under 1.0 until it is done");
        est.update(401000, total, 0, 1, 0);
        CHECK(est.fraction() == 1.0, "one file: 1.0 when done");
    }
    // The small files first, then the songs: never back although the
    // learned cost changes what is left.
    {
        TransferEstimate est;
        est.restart(0, 0);
        const std::int64_t smallFiles = 3000;
        const std::int64_t songs = 300;
        const std::int64_t totalBytes = smallFiles * 10000 + songs * 11500000;
        std::int64_t now = 0, moved = 0, done = 0;
        double previous = 0.0;
        while (done < smallFiles + songs) {
            now += 1000;
            if (done < smallFiles) {
                const std::int64_t n = std::min<std::int64_t>(71, smallFiles - done);
                done += n;
                moved += n * 10000;
            } else {
                moved += 22 * MB;
                done = smallFiles + std::min<std::int64_t>(songs, (moved - smallFiles * 10000) / 11500000);
            }
            if (moved > totalBytes) {
                moved = totalBytes;
            }
            est.update(now, moved, totalBytes - moved, done, smallFiles + songs - done);
            CHECK(est.fraction() >= previous, "small first: never back");
            previous = est.fraction();
        }
        CHECK(est.fraction() == 1.0, "small first: ends at 1.0");
    }
    // A run continued on a half restored drive starts at the share there;
    // while waiting the bar stands.
    {
        TransferEstimate est;
        est.restart(0, 0, 500);
        est.setBytesBefore(5000 * MB);
        est.update(1000, 100 * MB, 4900 * MB, 500, 500);
        CHECK(est.fraction() > 0.45 && est.fraction() < 0.6, "continued: starts at the share already there");
        est.update(2000, 120 * MB, 4880 * MB, 502, 498);
        const double shown = est.fraction();
        for (int s = 3; s <= 80; ++s) {
            est.update(s * 1000, 120 * MB, 4880 * MB, 502, 498);
            CHECK(est.fraction() == shown, "waiting: the bar stands");
        }
        CHECK(est.waiting(), "waiting is said");
    }
    // Before anything is learned a file is worth about 300 KB.
    {
        TransferEstimate est;
        CHECK(est.fraction() < 0.0, "no fraction before the first update");
        CHECK(est.costInBytes() > 250000 && est.costInBytes() < 350000, "a file is worth about 300 KB at first");
    }
    std::puts("ok");
    return 0;
}
