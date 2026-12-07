// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace seabass::application
{

// Thrown by CancellationToken::throwIfCancelled() from deep inside a read
// (a catalog reader's per-track loop, a directory walk) so the whole
// operation unwinds at once; a controller catches it at the task boundary
// and reports "cancelled", never "failed".
class OperationCancelled : public std::runtime_error
{
public:
    OperationCancelled() : std::runtime_error("operation cancelled") {}
};

// Cooperative cancellation for long-running use cases (the stick backup
// reads tens of GB; the user must be able to stop it). Deliberately not a
// method on ProgressReporter: the reporter is an output channel with
// several implementations already, whereas cancellation is an input that
// the GUI flips from a thread that never touches the reporter. Copies
// share the flag, so a use case receives one by value and the caller keeps
// another copy to cancel() from.
//
// Checked between chunks, never mid-syscall -- "stops after the current
// file" is the contract callers may promise their users.
class CancellationToken
{
    struct State
    {
        std::atomic_bool flag{false};
        std::mutex mutex;
        std::map<std::uint64_t, std::function<void()>> hooks;
        std::uint64_t nextHook = 1;
    };

public:
    CancellationToken() : m_state(std::make_shared<State>()) {}

    // A token nobody holds a cancelling copy of -- for callers that have
    // no cancel affordance (CLI one-shots, tests).
    static CancellationToken none() { return CancellationToken(); }

    void cancel()
    {
        if (m_state->flag.exchange(true)) {
            return;
        }
        std::vector<std::function<void()>> hooks;
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            for (const auto &[id, hook] : m_state->hooks) {
                hooks.push_back(hook);
            }
        }
        // Outside the token's own lock: a hook may take its own. A hook
        // copied out here can still run once after its Subscription was
        // dropped on another thread, so a hook must not capture anything
        // that can be gone by then (PrefetchRegistry's captures the
        // registry, which is never destroyed).
        for (const auto &hook : hooks) {
            hook();
        }
    }
    bool cancelled() const
    {
        if (m_state->flag.load(std::memory_order_relaxed)) {
            return true;
        }
        for (const auto &also : m_also) {
            if (also->flag.load(std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    // A token set when either is: for a read that two parties may stop
    // (its page, and a task that needs the stick's files, #229). Nests:
    // either(either(a, b), c) is set by any of the three. cancel() on it
    // sets `a`'s flag.
    static CancellationToken either(const CancellationToken &a, const CancellationToken &b)
    {
        CancellationToken both = a;
        both.m_also.push_back(b.m_state);
        both.m_also.insert(both.m_also.end(), b.m_also.begin(), b.m_also.end());
        return both;
    }

    // `hook` is called once, on the cancelling thread, when this token is
    // cancelled (or any token it was made either() of), for as long as
    // the subscription lives, give or take one call racing its end (see
    // cancel()): something waiting on a condition rather than polling
    // cancelled() is woken by it. Not called when the token is already
    // set when subscribing: check cancelled() after.
    class Subscription
    {
    public:
        Subscription() = default;
        Subscription(Subscription &&other) noexcept : m_entries(std::exchange(other.m_entries, {})) {}
        Subscription &operator=(Subscription &&other) noexcept
        {
            if (this != &other) {
                drop();
                m_entries = std::exchange(other.m_entries, {});
            }
            return *this;
        }
        Subscription(const Subscription &) = delete;
        Subscription &operator=(const Subscription &) = delete;
        ~Subscription() { drop(); }

    private:
        friend class CancellationToken;
        void drop()
        {
            for (const auto &[state, id] : m_entries) {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->hooks.erase(id);
            }
            m_entries.clear();
        }
        std::vector<std::pair<std::shared_ptr<State>, std::uint64_t>> m_entries;
    };
    [[nodiscard]] Subscription onCancel(const std::function<void()> &hook) const
    {
        Subscription subscription;
        const auto add = [&](const std::shared_ptr<State> &state) {
            std::lock_guard<std::mutex> lock(state->mutex);
            const std::uint64_t id = state->nextHook++;
            state->hooks.emplace(id, hook);
            subscription.m_entries.emplace_back(state, id);
        };
        add(m_state);
        for (const auto &also : m_also) {
            add(also);
        }
        return subscription;
    }

    // For read paths, where there is nothing to keep consistent and
    // unwinding is the simplest way out. Write paths poll cancelled()
    // between items instead, so they stop only at a consistent point.
    void throwIfCancelled() const
    {
        if (cancelled()) {
            throw OperationCancelled();
        }
    }

private:
    std::shared_ptr<State> m_state;
    // The tokens made either() of this one, every level down.
    std::vector<std::shared_ptr<State>> m_also;
};

}  // namespace seabass::application
