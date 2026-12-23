// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// A long operation as the game sees it: a title, how far along it is, and
// whether it is still running, finished or failed. A page that runs a long
// operation owns one of these and feeds it from the signals it already has;
// the game only reads it. Nothing here runs the operation or measures it.

#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

namespace seabass::gui
{

class WaitingJob : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString title READ title NOTIFY titleChanged)
    // 0..1, or -1 when the operation cannot say how far along it is.
    Q_PROPERTY(double progress READ progress WRITE setProgress NOTIFY progressChanged)
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)

public:
    enum State {
        Running,
        Done,
        Failed,
    };
    Q_ENUM(State)

    explicit WaitingJob(QObject *parent = nullptr);

    QString title() const { return m_title; }
    double progress() const { return m_progress; }
    State state() const { return m_state; }
    QString message() const { return m_message; }

    // Values outside 0..1 are clamped; anything below 0 means "unknown" (-1).
    // Ignored once the job has finished or failed.
    void setProgress(double progress);

    // Starts (or restarts) the job: Running, indeterminate, no message.
    Q_INVOKABLE void begin(const QString &title);
    // Done and complete. Ignored unless the job is Running.
    Q_INVOKABLE void finish(const QString &message);
    // Failed. Ignored unless the job is Running.
    Q_INVOKABLE void fail(const QString &message);

Q_SIGNALS:
    void titleChanged();
    void progressChanged();
    void stateChanged();
    void messageChanged();

private:
    QString m_title;
    double m_progress = -1.0;
    State m_state = Running;
    QString m_message;
};

} // namespace seabass::gui
