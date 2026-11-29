// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/phased_progress.hpp"

#include <algorithm>

namespace seabass::application
{

PhasedProgress::PhasedProgress(ProgressReporter &underlying, const std::string &label, size_t plannedTotal,
                               size_t startAt, bool announce, bool endsOperation)
    : m_underlying(underlying), m_plannedTotal(plannedTotal), m_offset(startAt), m_position(startAt),
      m_endsOperation(endsOperation)
{
    if (announce && plannedTotal > 0) {
        m_underlying.start(label, plannedTotal);
    }
    if (startAt > 0) {
        report(startAt);
    }
}

PhasedProgress::~PhasedProgress()
{
    done();
}

void PhasedProgress::start(const std::string &label, size_t total)
{
    if (m_plannedTotal == 0) {
        m_underlying.start(label, total);
        return;
    }
    endStretch();
    m_offset = m_position;
    m_stretchTotal = total;
    m_inStretch = true;
    m_underlying.phase(label);
    report(m_offset);
}

void PhasedProgress::tick(size_t current)
{
    if (m_plannedTotal == 0) {
        m_underlying.tick(current);
        return;
    }
    if (!m_inStretch || m_stretchTotal == 0) {
        return;
    }
    m_position = m_offset + std::min(current, m_stretchTotal);
    report(m_position);
}

void PhasedProgress::finish()
{
    endStretch();
}

void PhasedProgress::warn(const std::string &message)
{
    m_underlying.warn(message);
}

void PhasedProgress::phase(const std::string &label)
{
    m_underlying.phase(label);
}

void PhasedProgress::done()
{
    if (m_done) {
        return;
    }
    endStretch();
    m_done = true;
    if (m_plannedTotal > 0 && m_endsOperation) {
        m_position = m_plannedTotal;
        report(m_position);
    }
    m_underlying.finish();
}

void PhasedProgress::skip(size_t units)
{
    if (m_plannedTotal == 0) {
        return;
    }
    endStretch();
    m_position += units;
    m_offset = m_position;
    report(m_position);
}

void PhasedProgress::endStretch()
{
    if (!m_inStretch) {
        return;
    }
    // Whatever the stretch counted, it is over: a stretch of n moves the
    // bar n, one with no count moves it 1.
    m_position = m_offset + (m_stretchTotal == 0 ? 1 : m_stretchTotal);
    m_inStretch = false;
    report(m_position);
}

void PhasedProgress::report(size_t position)
{
    if (m_plannedTotal == 0) {
        return;
    }
    const size_t clamped = std::min(position, m_plannedTotal);
    // Forward only: a stretch beginning at an offset the last one ran
    // past (the plan was short) must not pull the bar back.
    if (clamped <= m_reported) {
        return;
    }
    m_reported = clamped;
    m_underlying.tick(clamped);
}

void WeightedStretches::start(const std::string &label, size_t total)
{
    m_count = total;
    m_span = 0;
    if (m_bar.plannedTotal() == 0) {
        // No plan to lay it onto: named, on a sweeping bar.
        m_bar.start(label, 0);
        return;
    }
    if (const auto planned = m_plan.take(label)) {
        m_span = *planned;
    } else if (total > 0) {
        m_span = total * m_plan.weights().weightOf(label);
    }
    // A stretch with no count and no plan is announced as it is, and
    // PhasedProgress moves the bar 1 when it ends; one with no count and a
    // planned span sits at its start and takes the span when it ends.
    m_bar.start(label, m_span);
}

void WeightedStretches::tick(size_t current)
{
    if (m_bar.plannedTotal() == 0 || m_count == 0) {
        return;  // no plan, or nothing counted: nothing to tick through
    }
    // In proportion, in integers: forward only, and exactly the span once
    // the count is done. A pass that ticks past its count is held at it.
    m_bar.tick(std::min(current, m_count) * m_span / m_count);
}

void WeightedStretches::settle()
{
    const size_t rest = m_plan.takeRest();
    if (rest > 0) {
        m_bar.skip(rest);
    }
}

}  // namespace seabass::application
