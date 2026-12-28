// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QTimer>
#include <QtGlobal>

#include <functional>
#include <utility>

namespace seabass::gui {

// The last numbers a transfer reported, and a timer that asks the owner to
// look at them again about once a second while the transfer runs.
//
// The use cases only report when something moved. A stick that stands
// still sends nothing, so without this the estimate never sees the quiet
// window and "Waiting for the stick" would never appear; the old time
// would just stay. On every tick the owner feeds the same numbers to its
// TransferEstimate again (the clock has moved on) and shows what changed.
// The owner stops it at the end, at a failure, at a cancel and when the
// phase has no bytes.
class TransferKeepAlive
{
public:
    struct Numbers {
        qint64 bytesMoved = 0;
        qint64 bytesLeft = 0;
        qint64 filesDone = 0;
        qint64 filesLeft = 0;
    };

    // tick runs on the owner's thread, on the timer. A short intervalMs is
    // for tests.
    explicit TransferKeepAlive(std::function<void()> tick, int intervalMs = 1000)
        : m_tick(std::move(tick))
    {
        m_timer.setInterval(intervalMs);
        QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this]() {
            if (m_tick) {
                m_tick();
            }
        });
    }

    // Remember the latest numbers and make sure the timer runs.
    void feed(const Numbers &numbers)
    {
        m_last = numbers;
        if (!m_timer.isActive()) {
            m_timer.start();
        }
    }

    void stop() { m_timer.stop(); }
    bool active() const { return m_timer.isActive(); }
    const Numbers &last() const { return m_last; }

private:
    QTimer m_timer;
    Numbers m_last;
    std::function<void()> m_tick;
};

}  // namespace seabass::gui
