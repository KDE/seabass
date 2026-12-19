// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/save_activity.hpp"

#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "gui/edit/save_loop.hpp"
#include "infrastructure/durable_file_write.hpp"

namespace seabass::gui::save_activity
{
namespace
{
using Clock = std::chrono::steady_clock;

struct Record
{
    QString stage = QStringLiteral("starting");
    std::size_t number = 0;
    std::size_t total = 0;
    QString changeId;
    Clock::time_point last = Clock::now();
    Clock::time_point lastSaid = Clock::time_point::min();
};

class Registry
{
public:
    static Registry &instance()
    {
        static Registry *const registry = new Registry;  // never destroyed: the watchdog thread may outlive main()'s statics
        return *registry;
    }

    void begin()
    {
        std::unique_lock<std::mutex> guard(m_lock);
        m_records[std::this_thread::get_id()] = Record{};
        startWatchdogLocked();
    }

    void end()
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        m_records.erase(std::this_thread::get_id());
    }

    void stage(const QString &what)
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        if (const auto it = m_records.find(std::this_thread::get_id()); it != m_records.end()) {
            // The same stage said again (a wait that asks for each retry) is no progress.
            if (it->second.stage != what) {
                it->second.stage = what;
                it->second.last = Clock::now();
                it->second.lastSaid = Clock::time_point::min();
            }
        }
    }

    // The changes are over: later stages say no change, so "change M of M" does not hang on to them.
    void changesOver()
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        if (const auto it = m_records.find(std::this_thread::get_id()); it != m_records.end()) {
            it->second.number = 0;
            it->second.total = 0;
            it->second.changeId.clear();
        }
    }

    void change(std::size_t number, std::size_t total, const QString &id)
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        if (const auto it = m_records.find(std::this_thread::get_id()); it != m_records.end()) {
            it->second.number = number;
            it->second.total = total;
            it->second.changeId = id;
            it->second.last = Clock::now();
            it->second.lastSaid = Clock::time_point::min();
        }
    }

    QString snapshot()
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        QString out;
        const auto now = Clock::now();
        for (const auto &[thread, record] : m_records) {
            Q_UNUSED(thread);
            out += describe(record, now) + QLatin1Char('\n');
        }
        return out;
    }

    void setStall(std::chrono::milliseconds after, std::chrono::milliseconds tick)
    {
        {
            const std::lock_guard<std::mutex> guard(m_lock);
            m_after = after;
            m_tick = tick;
        }
        m_wake.notify_all();
    }

    void setObserver(std::function<void(const QString &)> observer)
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        m_observer = std::move(observer);
    }

private:
    static QString describe(const Record &record, Clock::time_point now)
    {
        const double idle = std::chrono::duration<double>(now - record.last).count();
        QString text = QStringLiteral("stage \"%1\"").arg(record.stage);
        if (record.total > 0) {
            text += QStringLiteral(", change %1 of %2 (%3)").arg(record.number).arg(record.total).arg(record.changeId);
        }
        return text + QStringLiteral(", last progress %1 s ago").arg(idle, 0, 'f', 1);
    }

    void startWatchdogLocked()
    {
        if (m_started) {
            return;
        }
        m_started = true;
        try {
            std::thread([this] { watch(); }).detach();
        } catch (...) {
            m_started = false;  // no watchdog, and the save goes on without one
        }
    }

    void watch()
    {
        std::unique_lock<std::mutex> guard(m_lock);
        for (;;) {
            m_wake.wait_for(guard, m_tick);
            const auto now = Clock::now();
            // What to say is put together under the lock, and said without it: asking the deferred closes how many
            // wait, writing to the log or calling the observer must never keep the save's own stage() and
            // change() from getting through (the diagnostic must not deepen the stall it reports).
            struct Said
            {
                QString text;
                bool waiting;
            };
            std::vector<Said> toSay;
            for (auto &[thread, record] : m_records) {
                Q_UNUSED(thread);
                const bool stalled = now - record.last >= m_after;
                const bool toldRecently = record.lastSaid != Clock::time_point::min() && now - record.lastSaid < m_after;
                if (!stalled || toldRecently) {
                    continue;
                }
                record.lastSaid = now;
                // A wait the page says (for the stick, for another program's file, for background reads) is no stall.
                const bool waiting = record.stage.startsWith(QLatin1String("waiting:"));
                toSay.push_back({QStringLiteral("save %1: no progress for %2 s: %3")
                                     .arg(waiting ? QStringLiteral("waiting") : QStringLiteral("stalled"))
                                     .arg(std::chrono::duration<double>(now - record.last).count(), 0, 'f', 0)
                                     .arg(describe(record, now)),
                                 waiting});
            }
            if (toSay.empty()) {
                continue;
            }
            const auto observer = m_observer;
            guard.unlock();
            for (const Said &said : toSay) {
                const QString text = said.text + QStringLiteral("; descriptors waiting to be closed: %1")
                                                     .arg(infrastructure::deferredClosesPending());
                if (said.waiting) {
                    qCInfo(lcSave).noquote() << text;
                } else {
                    qCWarning(lcSave).noquote() << text;
                }
                if (observer) {
                    observer(text);
                }
            }
            guard.lock();
        }
    }

    std::mutex m_lock;
    std::condition_variable m_wake;
    std::map<std::thread::id, Record> m_records;
    std::function<void(const QString &)> m_observer;
    std::chrono::milliseconds m_after{60'000};
    std::chrono::milliseconds m_tick{1'000};
    bool m_started = false;
};
}  // namespace

Scope::Scope()
{
    Registry::instance().begin();
}

Scope::~Scope()
{
    Registry::instance().end();
}

void stage(const QString &what)
{
    Registry::instance().stage(what);
}

void change(std::size_t number, std::size_t total, const QString &id)
{
    Registry::instance().change(number, total, id);
}

void changesOver()
{
    Registry::instance().changesOver();
}

QString snapshot()
{
    return Registry::instance().snapshot();
}

void setStallAfterForTesting(std::chrono::milliseconds after, std::chrono::milliseconds tick)
{
    Registry::instance().setStall(after, tick);
}

void setStallObserverForTesting(std::function<void(const QString &)> observer)
{
    Registry::instance().setObserver(std::move(observer));
}

}  // namespace seabass::gui::save_activity
