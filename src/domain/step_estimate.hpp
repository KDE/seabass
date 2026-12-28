// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>

#include "domain/transfer_estimate.hpp"

namespace seabass::domain
{

// Time left of work counted in steps (tracks, files, rows), for the progress
// overlays that know "3 of 120" and nothing about bytes. The same rules as
// TransferEstimate, which needs bytes or files with sizes (#565):
//
//  - The pace is what the recent steps took, not the average since the
//    start: the steps done in the last 30 seconds, and never fewer than the
//    last few steps, so work whose steps take a minute each still has a
//    pace.
//  - A new phase starts from nothing (restart, or the total changing, or
//    the count going down): a quick first pass does not make a slow second
//    pass look short.
//  - Nothing is published for the first 5 seconds of a phase, nor before a
//    few steps are done in it.
//  - The published time changes every 5 seconds, rounded the way
//    TransferEstimate rounds it and held against flipping between two
//    neighbours.
//  - A step that takes far longer than the steps before it makes the time
//    unknown (-1) rather than a number that keeps growing; it comes back
//    with the next steps. A time above 24 hours is never published.
//
// The clock is passed in, in milliseconds, so a test can pretend. update()
// wants calling now and then even when no step finished.
class StepEstimate
{
public:
    static constexpr std::int64_t windowMs = 30000;
    static constexpr std::int64_t firstEtaMs = 5000;
    static constexpr std::int64_t etaEveryMs = 5000;
    static constexpr std::int64_t minSteps = 3;       // done in this phase before a time is shown
    static constexpr std::int64_t keepSteps = 4;      // steps the pace never looks at fewer than
    static constexpr double stallSteps = 4.0;         // a step this many times the pace: unknown
    static constexpr int maxEtaSeconds = TransferEstimate::maxEtaSeconds;

    void restart(std::int64_t nowMs, std::int64_t done, std::int64_t total = 0)
    {
        m_steps.clear();
        m_steps.push_back({nowMs, done});
        m_start = nowMs;
        m_startDone = done;
        m_total = total;
        m_etaAt = nowMs;
        m_eta = -1;
        m_started = true;
    }

    void update(std::int64_t nowMs, std::int64_t done, std::int64_t total)
    {
        if (!m_started || nowMs < m_steps.back().ms || done < m_steps.back().done || total != m_total) {
            restart(nowMs, done, total);
            return;
        }
        if (done > m_steps.back().done) {
            // The first step after a hang starts the pace again: the hang
            // said nothing about how long the steps after it take.
            if (stalled(nowMs)) {
                restart(nowMs, done, total);
                return;
            }
            m_steps.push_back({nowMs, done});
        }
        // Forget steps older than the window, but keep the last few.
        while (m_steps.size() > static_cast<std::size_t>(keepSteps) + 1 && m_steps[1].ms <= nowMs - windowMs) {
            m_steps.pop_front();
        }
        const Step &front = m_steps.front();
        const Step &last = m_steps.back();
        const std::int64_t left = total - done;
        if (left <= 0 || done - m_startDone < minSteps || nowMs - m_start < firstEtaMs || last.ms <= front.ms) {
            m_eta = -1;
            return;
        }
        if (stalled(nowMs)) {
            m_eta = -1;
            return;
        }
        if (m_eta >= 0 && nowMs - m_etaAt < etaEveryMs) {
            return;
        }
        // The pace counts the time up to now, not to the last step, so the
        // number does not depend on where in a step the clock happens to be.
        const double pace = static_cast<double>(nowMs - front.ms) / 1000.0 / static_cast<double>(last.done - front.done);
        const double raw = static_cast<double>(left) * pace;
        if (raw > maxEtaSeconds) {
            m_eta = -1;
            return;
        }
        m_eta = TransferEstimate::rounded(std::max(raw, 0.0), m_eta);
        m_etaAt = nowMs;
    }

    // True when the step under way has taken far longer than the steps
    // before it (and at least the whole window).
    bool stalled(std::int64_t nowMs) const
    {
        if (m_steps.size() < 2) {
            return false;
        }
        const Step &front = m_steps.front();
        const Step &last = m_steps.back();
        const double perStep = static_cast<double>(last.ms - front.ms) / 1000.0 / static_cast<double>(last.done - front.done);
        const double since = static_cast<double>(nowMs - last.ms) / 1000.0;
        return since > std::max(stallSteps * perStep, static_cast<double>(windowMs) / 1000.0);
    }

    // Seconds left, rounded; -1 for unknown.
    int etaSeconds() const { return m_eta; }

private:
    struct Step
    {
        std::int64_t ms;
        std::int64_t done;
    };

    std::deque<Step> m_steps;
    std::int64_t m_start = 0;
    std::int64_t m_startDone = 0;
    std::int64_t m_total = 0;
    std::int64_t m_etaAt = 0;
    int m_eta = -1;
    bool m_started = false;
};

} // namespace seabass::domain
