// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QTimer>

#include "domain/step_estimate.hpp"

namespace seabass::gui
{

// The time left for a progress overlay that counts steps ("3 of 120"),
// worked out by domain::StepEstimate: BusyOverlay hands it running, done,
// total and phase and shows etaSeconds. A new phase, or running going off
// and on, starts again from nothing.
//
// clockMs is for tests: at -1 (the default) the estimator reads its own
// clock once a second while running; at 0 or more it uses that value as
// the time, read whenever it or done changes, and no timer runs.
class ProgressEstimator : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool running READ running WRITE setRunning NOTIFY runningChanged)
    Q_PROPERTY(int done READ done WRITE setDone NOTIFY doneChanged)
    Q_PROPERTY(int total READ total WRITE setTotal NOTIFY totalChanged)
    Q_PROPERTY(QString phase READ phase WRITE setPhase NOTIFY phaseChanged)
    Q_PROPERTY(double clockMs READ clockMs WRITE setClockMs NOTIFY clockMsChanged)
    Q_PROPERTY(int etaSeconds READ etaSeconds NOTIFY etaSecondsChanged)

public:
    explicit ProgressEstimator(QObject *parent = nullptr);

    bool running() const { return m_running; }
    void setRunning(bool running);
    int done() const { return m_done; }
    void setDone(int done);
    int total() const { return m_total; }
    void setTotal(int total);
    QString phase() const { return m_phase; }
    void setPhase(const QString &phase);
    double clockMs() const { return m_clockMs; }
    void setClockMs(double clockMs);
    int etaSeconds() const { return m_eta; }

Q_SIGNALS:
    void runningChanged();
    void doneChanged();
    void totalChanged();
    void phaseChanged();
    void clockMsChanged();
    void etaSecondsChanged();

private:
    std::int64_t now() const;
    void restart();
    void update();
    void publish(int eta);

    bool m_running = false;
    int m_done = 0;
    int m_total = 0;
    QString m_phase;
    double m_clockMs = -1;
    int m_eta = -1;
    QElapsedTimer m_clock;
    QTimer m_tick;
    domain::StepEstimate m_estimate;
};

} // namespace seabass::gui
