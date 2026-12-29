// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include "application/ports/cancellation_token.hpp"

namespace seabass::application
{

// How long a drive has to answer before a task says that it doesn't. Long
// enough for a hard disk that has to spin up. Tests make it shorter.
inline std::atomic<int> driveAnswersWithinMs{30000};

inline std::chrono::milliseconds driveAnswersWithin()
{
    return std::chrono::milliseconds(driveAnswersWithinMs.load());
}

// The looks still running, those left behind too: while there is one the
// process ends without running static destructors under it (endProcess()).
inline std::atomic<int> looksRunning{0};

template <typename Answer>
struct BoundedLook
{
    std::optional<Answer> answer;
    // Without an answer: stopped by the user, not by the limit.
    bool cancelled = false;
};

// Asks a drive something that may never come back (#637). A system call that
// hangs cannot be stopped, so `look` runs on a thread of its own, which is
// left behind at the limit or at a cancel and ends whenever the drive answers
// or goes. So `look` only reads, and holds all it uses by value: it may
// outlive the caller. What it throws in time is thrown here.
template <typename Look>
auto lookWithin(std::chrono::milliseconds limit, const CancellationToken &cancel, Look look)
    -> BoundedLook<std::invoke_result_t<Look &>>
{
    using Answer = std::invoke_result_t<Look &>;
    struct State
    {
        explicit State(Look &&asked) : look(std::move(asked)) {}
        Look look;
        std::mutex mutex;
        std::condition_variable done;
        std::optional<Answer> answer;
        std::exception_ptr thrown;
    };
    if (cancel.cancelled()) {
        return {std::nullopt, true};
    }
    auto state = std::make_shared<State>(std::move(look));
    ++looksRunning;
    try {
        std::thread([state]() mutable {
            std::optional<Answer> answer;
            std::exception_ptr thrown;
            try {
                answer.emplace(state->look());
            } catch (...) {
                thrown = std::current_exception();
            }
            {
                const std::lock_guard<std::mutex> lock(state->mutex);
                state->answer = std::move(answer);
                state->thrown = thrown;
            }
            state->done.notify_all();
            state.reset();
            --looksRunning;
        }).detach();
    } catch (const std::system_error &) {
        --looksRunning;
        // No thread to be had: nobody looked, which is no answer.
        return {};
    }
    const auto until = std::chrono::steady_clock::now() + limit;
    std::unique_lock<std::mutex> lock(state->mutex);
    while (!state->answer && !state->thrown) {
        if (cancel.cancelled()) {
            return {std::nullopt, true};
        }
        if (std::chrono::steady_clock::now() >= until) {
            return {};
        }
        state->done.wait_for(lock, std::chrono::milliseconds(20));
    }
    if (state->thrown) {
        std::rethrow_exception(state->thrown);
    }
    return {std::move(state->answer), false};
}

}  // namespace seabass::application
