// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>

namespace seabass::domain
{

// Speed and time left of one transfer (a backup, a restore, a clone stage),
// calm enough to read. The clock is passed in, in milliseconds, so a test can
// pretend.
//
//  - Speed is the average over the last 30 seconds (what there is, before
//    that), not over the last second.
//  - Nothing is published for the first 5 seconds of a phase.
//  - The published speed changes every 2 seconds, the published time left
//    every 5 seconds; in between both stand still.
//  - The time left is rounded: whole minutes from 10 minutes, half minutes
//    from 2 minutes, 10 seconds below that, and 5 for "less than 10 seconds"
//    (shown as "a few seconds"). A published value is kept while the new one
//    is less than three quarters of a step below it or less than two steps
//    above it: it does not flip between two neighbours, and an estimate that
//    wobbles upwards early on does not show as the time growing.
//  - A stall never multiplies the time: values learned so far are kept and
//    time standing still is left out of the average. When not a byte and not
//    a file moved for a whole window the time is unknown (-1) and waiting()
//    is true; once it moves again we go on from the learned values, not from
//    the stalled window. A time above 24 hours is never published.
//
// Many small files cost more than their bytes: each file has a cost of its
// own (create, write, flush). Two values are learned from the window: the
// rate (bytes a second, while the files are large) and the cost per file
// (seconds, while the files are small). Time left =
// bytesLeft / rate + filesLeft * cost.
//
// Bytes and files are the amounts this phase MOVED / DONE, not the totals: a
// restore run again onto a half restored drive starts with bytesDone high.
// update() wants calling now and then even when nothing moved (the waiting
// state needs the clock to run).
class TransferEstimate
{
public:
    static constexpr std::int64_t windowMs = 30000;
    static constexpr std::int64_t firstEtaMs = 5000;
    static constexpr std::int64_t etaEveryMs = 5000;
    static constexpr std::int64_t speedEveryMs = 2000;
    static constexpr std::int64_t sampleEveryMs = 200; // at most one sample this often
    static constexpr int fewSeconds = 5; // published for "less than 10 seconds"
    static constexpr int maxEtaSeconds = 24 * 3600;
    static constexpr std::int64_t idleMs = 5000;    // no progress for this long: do not learn
    static constexpr std::int64_t idleGapMs = 3000; // a gap without progress this long is left out
    // Measured during a real restore (USB stick, FAT32, Linux): the small
    // files at the end went 71 files a second at only 0.7 MB/s, 340 to 370
    // writes a second, the stick 100 % busy: 1 / 71 = 0.014 s a file.
    static constexpr double restoreCostPerFile = 0.014;
    // Reading a stick is cheaper per file than writing one.
    static constexpr double readCostPerFile = 0.002;
    static constexpr double minCostPerFile = 0.0005;
    static constexpr double maxCostPerFile = 0.2;
    static constexpr double largeFileBytes = 1000000.0; // average above: learn the rate
    static constexpr double smallFileBytes = 100000.0;  // average below: learn the cost

    explicit TransferEstimate(double assumedCostPerFile = restoreCostPerFile)
        : m_assumedCost(assumedCostPerFile)
        , m_cost(assumedCostPerFile)
    {
    }

    // A new transfer or a new phase: forget everything.
    void restart(std::int64_t nowMs, std::int64_t bytesMoved, std::int64_t filesDone = 0)
    {
        m_samples.clear();
        m_samples.push_back({nowMs, bytesMoved, filesDone});
        m_cost = m_assumedCost;
        m_rate = 0.0;
        m_learnedRate = false;
        m_waiting = false;
        m_start = nowMs;
        m_speedAt = nowMs;
        m_etaAt = nowMs;
        m_speed = 0.0;
        m_eta = -1;
        m_started = true;
    }

    void update(std::int64_t nowMs, std::int64_t bytesMoved, std::int64_t bytesLeft, std::int64_t filesDone = 0, std::int64_t filesLeft = 0)
    {
        if (!m_started || nowMs < m_samples.back().ms || bytesMoved < m_samples.back().bytes || filesDone < m_samples.back().files) {
            restart(nowMs, bytesMoved, filesDone);
            return;
        }
        const Sample last = m_samples.back();
        const bool progressed = bytesMoved > last.bytes || filesDone > last.files;
        if (m_waiting && progressed) {
            // On from the learned values, not from the stalled window.
            m_waiting = false;
            m_samples.clear();
            m_speed = 0.0;
            m_speedAt = nowMs;
            m_etaAt = nowMs;
            m_eta = -1;
        }
        if (!m_samples.empty() && (nowMs == m_samples.back().ms || (m_samples.size() >= 2 && nowMs - m_samples[m_samples.size() - 2].ms < sampleEveryMs))) {
            // Progress can come thousands of times a second: keep about one
            // sample per sampleEveryMs, the newest replacing its neighbour.
            m_samples.back() = {nowMs, bytesMoved, filesDone};
        } else {
            m_samples.push_back({nowMs, bytesMoved, filesDone});
        }
        while (m_samples.size() >= 2 && m_samples[1].ms <= nowMs - windowMs) {
            m_samples.pop_front();
        }
        const Sample &front = m_samples.front();
        const std::int64_t span = nowMs - front.ms;
        const bool nothingInWindow = span >= windowMs && bytesMoved == front.bytes && filesDone == front.files;
        if (nothingInWindow) {
            m_waiting = true;
        }
        const double average = span > 0 ? static_cast<double>(bytesMoved - front.bytes) / (static_cast<double>(span) / 1000.0) : 0.0;
        if (span >= 1000 && nowMs - m_speedAt >= speedEveryMs) {
            m_speed = average;
            m_speedAt = nowMs;
        }
        if (!idleSince(nowMs, bytesMoved, filesDone)) {
            learn(static_cast<double>(bytesMoved - front.bytes), static_cast<double>(filesDone - front.files), learnSeconds(span));
        }
        if (m_waiting || (bytesLeft <= 0 && filesLeft <= 0) || (bytesLeft > 0 && m_rate <= 0.0) || nowMs - m_start < firstEtaMs) {
            m_eta = -1;
            return;
        }
        if (m_eta >= 0 && nowMs - m_etaAt < etaEveryMs) {
            return;
        }
        double raw = static_cast<double>(std::max<std::int64_t>(filesLeft, 0)) * m_cost;
        if (bytesLeft > 0) {
            raw += static_cast<double>(bytesLeft) / m_rate;
        }
        if (raw > maxEtaSeconds) {
            m_eta = -1;
            return;
        }
        m_eta = rounded(raw, m_eta);
        m_etaAt = nowMs;
    }

    // Not a byte and not a file moved for a whole window.
    bool waiting() const { return m_waiting; }
    std::size_t sampleCount() const { return m_samples.size(); }

    double bytesPerSecond() const { return m_speed; }
    // Seconds left, rounded as above; -1 for unknown.
    int etaSeconds() const { return m_eta; }

    // The published value for a raw number of seconds, given the value shown
    // so far (-1 for none). Public for the test.
    static int rounded(double rawSeconds, int shown)
    {
        if (rawSeconds < 10.0) {
            return fewSeconds;
        }
        const double step = rawSeconds >= 600.0 ? 60.0 : rawSeconds >= 120.0 ? 30.0 : 10.0;
        if (shown >= 10 && rawSeconds - shown <= 2.0 * step && shown - rawSeconds <= 0.75 * step) {
            return shown;
        }
        return static_cast<int>(std::lround(rawSeconds / step) * step);
    }

private:
    struct Sample
    {
        std::int64_t ms;
        std::int64_t bytes;
        std::int64_t files;
    };

    // Nothing moved in the last few seconds.
    bool idleSince(std::int64_t nowMs, std::int64_t bytes, std::int64_t files) const
    {
        for (auto it = m_samples.rbegin(); it != m_samples.rend(); ++it) {
            if (it->ms <= nowMs - idleMs) {
                return it->bytes == bytes && it->files == files;
            }
        }
        return false;
    }

    // The window's seconds, without the stretches where nothing moved for
    // idleGapMs or longer: those are a stall, not a speed.
    double learnSeconds(std::int64_t span) const
    {
        std::int64_t idle = 0;
        std::int64_t run = 0;
        for (std::size_t i = 1; i < m_samples.size(); ++i) {
            const Sample &a = m_samples[i - 1];
            const Sample &b = m_samples[i];
            if (b.bytes == a.bytes && b.files == a.files) {
                run += b.ms - a.ms;
                continue;
            }
            if (run >= idleGapMs) {
                idle += run;
            }
            run = 0;
        }
        if (run >= idleGapMs) {
            idle += run;
        }
        return static_cast<double>(span - idle) / 1000.0;
    }

    // Learn the rate or the cost per file from the window: bytes and files
    // moved in it, and its seconds.
    void learn(double bytes, double files, double seconds)
    {
        // A short window is only good enough before anything is learned.
        if (seconds < (m_learnedRate ? 5.0 : 1.0) || bytes < 0.0) {
            return;
        }
        const double plain = bytes / seconds;
        const bool large = files <= 0.0 || bytes / files > largeFileBytes;
        const bool small = files > 0.0 && bytes / files < smallFileBytes;
        if (large) {
            const double net = seconds - files * m_cost;
            const double rate = bytes <= 0.0 ? 0.0 : net >= 0.2 * seconds ? bytes / net : plain;
            if (rate > 0.0) {
                m_rate = rate;
                m_learnedRate = true;
            }
        } else if (small) {
            if (m_learnedRate) {
                const double net = seconds - bytes / m_rate;
                m_cost = std::clamp(net / files, minCostPerFile, maxCostPerFile);
            } else if (plain > 0.0) {
                // No rate yet: bytes at the plain average, the files at the assumed cost.
                m_rate = plain;
            }
        } else if (!m_learnedRate && plain > 0.0) {
            m_rate = plain;
        }
    }

    double m_assumedCost;
    double m_cost;
    double m_rate = 0.0;
    bool m_learnedRate = false;
    bool m_waiting = false;
    std::deque<Sample> m_samples;
    std::int64_t m_start = 0;
    std::int64_t m_speedAt = 0;
    std::int64_t m_etaAt = 0;
    double m_speed = 0.0;
    int m_eta = -1;
    bool m_started = false;
};

} // namespace seabass::domain
