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
#include <mutex>
#include <thread>
#include <utility>

#include "gui/future_result.hpp"

namespace seabass::gui
{

// The pools the asks of a stick run in (#285), one per kind of ask, two threads each (more for the music
// folders, each of which is an ask of its own): a stick that does not answer holds its thread for as long
// as it likes, and must neither take the threads of the other kinds nor all of its own. The process must
// not wait for a hung one at its end, so the pools are never destroyed, and the global pool (which Qt
// waits on at exit) is not used.
enum class AskKind
{
    Drives,   // the main stick list
    Stamps,   // the catalogs' stamps
    Pages,    // the drive lists of the restore and format pages
    OpenPages,  // whether an open page's stick was changed while it was away
    Folders,  // whether the music folders are there: one may be on a network drive that does not answer
};

inline QThreadPool *stickAskPool(AskKind kind)
{
    static QThreadPool *pools[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    static std::once_flag once;
    std::call_once(once, [] {
        for (QThreadPool *&pool : pools) {
            pool = new QThreadPool();
            pool->setMaxThreadCount(2);
            pool->setExpiryTimeout(5000);
        }
        pools[static_cast<int>(AskKind::Folders)]->setMaxThreadCount(16);
    });
    return pools[static_cast<int>(kind)];
}

// Asks something of the sticks on a thread of its own and hands the newest answer to the GUI thread (#285).
//
// - One ask at a time. An ask made while one is out is kept (only the newest) and runs when it lands, so
//   any number of asks give one more run, not one each.
// - An ask that has been out longer than `stuckAfter` is left to hang. While every run that is out is
//   stuck, one more may start beside them (at most one: a dead stick takes two threads, not the pool), and
//   the newest ask waits for it as it waits for any run. When both answer, only the newer is applied.
// - dropOlder() says that what was asked before is out of date (the caller has put a newer state in place,
//   or asks again itself): the answers to those asks, and the ask kept for later, are dropped.
// - `apply` runs on the GUI thread, with the newest answer. What does not fit the state then is the
//   caller's to ask again, with the state it has then.
// - An ask that throws is logged, `failed` is told, and nothing is applied.
//
// Not a QObject: the watchers are children of `owner`, and their finished signals are delivered to it.
template <typename Result>
class LatestAnswer
{
public:
    using Apply = std::function<void(Result &&)>;
    // Called on the GUI thread with what an ask that threw said, for a page that shows its drives as being
    // looked for to end that state (#285).
    using Failed = std::function<void(const QString &)>;

    LatestAnswer(QObject *owner, AskKind kind, Apply apply, Failed failed = {},
                 std::chrono::milliseconds stuckAfter = std::chrono::seconds(10))
        : m_owner(owner), m_pool(stickAskPool(kind)), m_apply(std::move(apply)), m_failed(std::move(failed)),
          m_stuckAfter(stuckAfter)
    {
    }

    // The watchers go with this: an answer that comes later has nobody to go to.
    ~LatestAnswer()
    {
        for (auto &[seq, run] : m_running) {
            run.watcher->disconnect();
            delete run.watcher;
        }
    }
    LatestAnswer(const LatestAnswer &) = delete;
    LatestAnswer &operator=(const LatestAnswer &) = delete;

    void ask(std::function<Result()> work)
    {
        if (canStart()) {
            m_pending = nullptr;
            start(std::move(work));
        } else {
            m_pending = std::move(work);
        }
    }

    void dropOlder()
    {
        m_floor = m_nextSeq;
        m_pending = nullptr;
    }

    // Gives the newest run that is out `wait` to answer, and applies its answer here, with no event loop,
    // when it does: for the first answer of a window, so a stick list that answers at once is not shown
    // empty for a moment, while one that hangs holds the caller up for `wait` and no longer. Whether it
    // answered.
    bool applyIfAnsweredWithin(std::chrono::milliseconds wait)
    {
        if (m_running.empty()) {
            return false;
        }
        const std::uint64_t seq = m_running.rbegin()->first;
        const auto until = std::chrono::steady_clock::now() + wait;
        while (!m_running.at(seq).watcher->future().isFinished()) {
            if (std::chrono::steady_clock::now() >= until) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        finished(seq);
        return true;
    }

    // Whether an ask is out, and how many.
    bool asking() const { return !m_running.empty(); }
    std::size_t outstanding() const { return m_running.size(); }

private:
    struct Run
    {
        QFutureWatcher<Result> *watcher = nullptr;
        std::chrono::steady_clock::time_point started;
    };

    bool stuck(const Run &run) const { return std::chrono::steady_clock::now() - run.started > m_stuckAfter; }

    // Nothing is out; or everything that is out is stuck, and there is room for one more beside it.
    bool canStart() const
    {
        if (m_running.empty()) {
            return true;
        }
        if (m_running.size() >= 2) {
            return false;
        }
        for (const auto &[seq, run] : m_running) {
            if (!stuck(run)) {
                return false;
            }
        }
        return true;
    }

    void start(std::function<Result()> work)
    {
        const std::uint64_t seq = m_nextSeq++;
        auto *watcher = new QFutureWatcher<Result>(m_owner);
        m_running[seq] = {watcher, std::chrono::steady_clock::now()};
        QObject::connect(watcher, &QFutureWatcher<Result>::finished, m_owner, [this, seq] { finished(seq); });
        watcher->setFuture(QtConcurrent::run(m_pool, std::move(work)));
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
        if (!thrown.isEmpty()) {
            qWarning().noquote() << "Asking the sticks failed:" << thrown;
            // Only an ask that is still the newest: a hung walk that throws late, after a side ask has
            // been applied, says nothing about the list that is shown now.
            if (m_failed && seq >= m_floor && seq > m_applied) {
                m_failed(thrown);
            }
        } else if (seq >= m_floor && seq > m_applied) {
            m_applied = seq;
            m_apply(std::move(answer));
        }
        // A run that came in while the answer was being applied may have been asked for by it.
        if (m_pending && canStart()) {
            std::function<Result()> next = std::move(m_pending);
            m_pending = nullptr;
            start(std::move(next));
        }
    }

    QObject *m_owner;
    QThreadPool *m_pool;
    Apply m_apply;
    Failed m_failed;
    std::chrono::milliseconds m_stuckAfter;
    std::map<std::uint64_t, Run> m_running;
    std::function<Result()> m_pending;
    std::uint64_t m_nextSeq = 1;
    std::uint64_t m_floor = 0;    // answers to asks numbered below this are out of date
    std::uint64_t m_applied = 0;  // the newest ask whose answer was applied
};

}  // namespace seabass::gui
