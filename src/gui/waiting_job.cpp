// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "waiting_job.hpp"

#include <QtGlobal>

namespace seabass::gui
{

WaitingJob::WaitingJob(QObject *parent)
    : QObject(parent)
{
}

void WaitingJob::setProgress(double progress)
{
    if (m_state != Running) {
        return;
    }
    const double clamped = progress < 0.0 ? -1.0 : qMin(progress, 1.0);
    if (qFuzzyCompare(clamped + 2.0, m_progress + 2.0)) {
        return;
    }
    m_progress = clamped;
    Q_EMIT progressChanged();
}

void WaitingJob::begin(const QString &title)
{
    const bool titleDiffers = title != m_title;
    const bool progressDiffers = m_progress != -1.0;
    const bool stateDiffers = m_state != Running;
    const bool messageDiffers = !m_message.isEmpty();
    m_title = title;
    m_progress = -1.0;
    m_state = Running;
    m_message.clear();
    if (titleDiffers) {
        Q_EMIT titleChanged();
    }
    if (progressDiffers) {
        Q_EMIT progressChanged();
    }
    if (messageDiffers) {
        Q_EMIT messageChanged();
    }
    if (stateDiffers) {
        Q_EMIT stateChanged();
    }
}

void WaitingJob::finish(const QString &message)
{
    if (m_state != Running) {
        return;
    }
    m_state = Done;
    m_message = message;
    if (m_progress != 1.0) {
        m_progress = 1.0;
        Q_EMIT progressChanged();
    }
    Q_EMIT messageChanged();
    Q_EMIT stateChanged();
}

void WaitingJob::fail(const QString &message)
{
    if (m_state != Running) {
        return;
    }
    m_state = Failed;
    m_message = message;
    Q_EMIT messageChanged();
    Q_EMIT stateChanged();
}

} // namespace seabass::gui
