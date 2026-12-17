// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

// How a cancel() from another thread reaches the long loops: the public
// call that works puts its analyzer's flag in scope on its own thread,
// and a loop asks checkCancelled() once a step (a block of audio, or an
// outer iteration; never in an inner loop). A set flag ends the work by
// throwing Cancelled, which runUnlessCancelled() catches: it never
// leaves the library.

#pragma once

#include <atomic>
#include <utility>

namespace musicanalyze::internal
{

// Thrown by checkCancelled(), caught by runUnlessCancelled().
struct Cancelled {
};

// The flag of the work under way on this thread, for as long as it runs.
class CancelScope
{
public:
    explicit CancelScope(const std::atomic<bool> &flag) : m_previous(current())
    {
        current() = &flag;
    }
    ~CancelScope()
    {
        current() = m_previous;
    }
    CancelScope(const CancelScope &) = delete;
    CancelScope &operator=(const CancelScope &) = delete;

    static const std::atomic<bool> *&current()
    {
        thread_local const std::atomic<bool> *flag = nullptr;
        return flag;
    }

private:
    const std::atomic<bool> *m_previous;
};

// Ends the work under way if it was cancelled. Outside a scope (a helper
// called by a test, say) it never does.
inline void checkCancelled()
{
    const std::atomic<bool> *flag = CancelScope::current();
    if (flag && flag->load(std::memory_order_relaxed)) {
        throw Cancelled{};
    }
}

// Runs `work` with `flag` in scope. False where it was cancelled, before
// or during; then what `work` changed is part done and must be let go of.
template<class Work>
bool runUnlessCancelled(const std::atomic<bool> &flag, Work &&work)
{
    if (flag.load(std::memory_order_relaxed)) {
        return false;
    }
    CancelScope scope(flag);
    try {
        std::forward<Work>(work)();
    } catch (const Cancelled &) {
        return false;
    }
    return true;
}

}  // namespace musicanalyze::internal
