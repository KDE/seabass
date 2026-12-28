// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "progress_estimator.hpp"

namespace seabass::gui
{

ProgressEstimator::ProgressEstimator(QObject *parent) : QObject(parent)
{
    m_clock.start();
    m_tick.setInterval(1000);
    connect(&m_tick, &QTimer::timeout, this, &ProgressEstimator::update);
}

std::int64_t ProgressEstimator::now() const
{
    return m_clockMs >= 0 ? static_cast<std::int64_t>(m_clockMs) : m_clock.elapsed();
}

void ProgressEstimator::setRunning(bool running)
{
    if (m_running == running) {
        return;
    }
    m_running = running;
    Q_EMIT runningChanged();
    if (m_running) {
        restart();
    } else {
        m_tick.stop();
        publish(-1);
    }
}

void ProgressEstimator::setDone(int done)
{
    if (m_done == done) {
        return;
    }
    m_done = done;
    Q_EMIT doneChanged();
    update();
}

void ProgressEstimator::setTotal(int total)
{
    if (m_total == total) {
        return;
    }
    m_total = total;
    Q_EMIT totalChanged();
    // StepEstimate starts again itself when the total changes.
    update();
}

void ProgressEstimator::setPhase(const QString &phase)
{
    if (m_phase == phase) {
        return;
    }
    m_phase = phase;
    Q_EMIT phaseChanged();
    if (m_running) {
        restart();
    }
}

void ProgressEstimator::setClockMs(double clockMs)
{
    if (m_clockMs == clockMs) {
        return;
    }
    m_clockMs = clockMs;
    Q_EMIT clockMsChanged();
    if (m_running) {
        if (m_clockMs >= 0) {
            m_tick.stop();
        } else if (!m_tick.isActive()) {
            m_tick.start();
        }
    }
    update();
}

void ProgressEstimator::restart()
{
    m_estimate.restart(now(), m_done, m_total);
    if (m_clockMs < 0) {
        m_tick.start();
    }
    publish(-1);
}

void ProgressEstimator::update()
{
    if (!m_running) {
        return;
    }
    m_estimate.update(now(), m_done, m_total);
    publish(m_estimate.etaSeconds());
}

void ProgressEstimator::publish(int eta)
{
    if (m_eta == eta) {
        return;
    }
    m_eta = eta;
    Q_EMIT etaSecondsChanged();
}

} // namespace seabass::gui
