// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QDebug>
#include <QFutureWatcher>
#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentRun>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <utility>

#include "gui/future_result.hpp"

namespace seabass::gui
{

// The pool the asks of a stick run in (#285). A stick that does not answer holds its thread for as long as
// it likes; the process must not wait for one at its end, so the pool is never destroyed, and the global
// pool (which Qt waits on at exit) is not used.
inline QThreadPool *stickAskPool()
{
    static QThreadPool *pool = [] {
        auto *made = new QThreadPool();
        made->setMaxThreadCount(4);
        made->setExpiryTimeout(5000);
        return made;
    }();
    return pool;
}

// Asks something of the sticks on a thread of its own and hands the newest answer to the GUI thread (#285).
//
// - One ask at a time. An ask made while one is out is kept (only the newest) and runs when it lands, so
//   any number of asks give one more run, not one each.
// - An ask that has been out longer than `stuckAfter` is left to hang: the next ask starts beside it, so a
//   stick that never answers cannot stop every later look. When both answer, only the newer is applied.
// - dropOlder() says that what was asked before is out of date (the caller has applied a newer state in
//   place, or asks again itself): answers to those asks are dropped, not applied and not asked again.
// - `apply` runs on the GUI thread, with the answer. False means the answer does not fit the state now:
//   the last ask is made again.
// - An ask that throws is logged, and nothing is applied.
//
// Not a QObject: the watchers are children of `owner`, and their finished signals are delivered to it.
template <typename Result>
class LatestAnswer
{
public:
    using Apply = std::function<bool(Result &&)>;

    LatestAnswer(QObject *owner, Apply apply, std::chrono::milliseconds stuckAfter = std::chrono::seconds(10))
        : m_owner(owner), m_apply(std::move(apply)), m_stuckAfter(stuckAfter)
    {
    }

    void ask(std::function<Result()> work)
    {
        m_lastWork = work;
        if (m_running.empty() || oldestOutFor() > m_stuckAfter) {
            m_pending = nullptr;
            start(std::move(work));
        } else {
            m_pending = std::move(work);
        }
    }

    void dropOlder() { m_floor = m_nextSeq; }

    // Whether an ask is out.
    bool asking() const { return !m_running.empty(); }

private:
    struct Run
    {
        QFutureWatcher<Result> *watcher = nullptr;
        std::chrono::steady_clock::time_point started;
    };

    std::chrono::milliseconds oldestOutFor() const
    {
        std::chrono::milliseconds oldest{0};
        for (const auto &[seq, run] : m_running) {
            oldest = std::max(oldest, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - run.started));
        }
        return oldest;
    }

    void start(std::function<Result()> work)
    {
        const std::uint64_t seq = m_nextSeq++;
        auto *watcher = new QFutureWatcher<Result>(m_owner);
        m_running[seq] = {watcher, std::chrono::steady_clock::now()};
        QObject::connect(watcher, &QFutureWatcher<Result>::finished, m_owner, [this, seq] { finished(seq); });
        watcher->setFuture(QtConcurrent::run(stickAskPool(), std::move(work)));
    }

    void finished(std::uint64_t seq)
    {
        const auto found = m_running.find(seq);
        if (found == m_running.end()) {
            return;
        }
        QFutureWatcher<Result> *watcher = found->second.watcher;
        QString thrown;
        Result answer = takeResult(*watcher, &thrown);
        m_running.erase(found);
        watcher->deleteLater();
        bool again = false;
        if (!thrown.isEmpty()) {
            qWarning().noquote() << "Asking the sticks failed:" << thrown;
        } else if (seq < m_applied) {
            // A newer answer is in place already: this one is only older.
        } else if (seq < m_floor) {
            // Out of date by dropOlder(): the caller has put a newer state in place, or asks again itself.
        } else {
            m_applied = seq;
            again = !m_apply(std::move(answer)) && m_running.empty();
        }
        if (m_pending && m_running.empty()) {
            std::function<Result()> next = std::move(m_pending);
            m_pending = nullptr;
            start(std::move(next));
        } else if (again && m_lastWork) {
            start(m_lastWork);
        }
    }

    QObject *m_owner;
    Apply m_apply;
    std::chrono::milliseconds m_stuckAfter;
    std::map<std::uint64_t, Run> m_running;
    std::function<Result()> m_pending;
    std::function<Result()> m_lastWork;
    std::uint64_t m_nextSeq = 1;
    std::uint64_t m_floor = 0;    // answers to asks numbered below this are out of date
    std::uint64_t m_applied = 0;  // the newest ask whose answer was applied
};

}  // namespace seabass::gui
