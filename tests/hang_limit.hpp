// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// The limits of waits and holds that end on an event. Such a limit is there
// for one thing: a test that hangs ends, and says where. It is no measure of
// how fast the work is, so it is far longer than the work takes on the
// slowest machine with its disk busy: 30 s was not (#419).
//
// Not for a limit the case is about (an answer within a second, say), nor
// for a wait that shows that something does NOT happen: that one always
// lasts its whole time, so it has to be short.
//
// A test with a TIMEOUT of its own in CMakeLists.txt needs more than these
// ten minutes there, or ctest ends the hang without a word. One without goes
// in the list with TIMEOUT 1200 near that file's end: CI's ctest gives it
// five minutes otherwise.

#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <thread>

namespace seabass::tests
{

// For the wait of the case itself, whose failed check names what it waited
// for. As a number too, for Qt's waits, which take milliseconds.
inline constexpr std::chrono::milliseconds HangLimit = std::chrono::minutes(10);
inline constexpr int HangLimitMs = static_cast<int>(HangLimit.count());

// For a worker the case holds. A minute longer, so that where both hang the
// case's own wait fails first: it knows what did not come.
inline constexpr std::chrono::milliseconds HoldLimit = HangLimit + std::chrono::minutes(1);

// Holds the calling thread until `letGo` says so: the worker a case keeps at
// one place while it looks. It never lets go by the clock, as the case would
// then go on with work that is already over. At the limit the test ends
// here, with `what` as its words.
inline void holdUntil(const char *what, const std::function<bool()> &letGo, std::chrono::milliseconds limit = HoldLimit)
{
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!letGo()) {
        if (std::chrono::steady_clock::now() >= until) {
            std::cerr << "FAIL: still held after " << std::chrono::duration_cast<std::chrono::milliseconds>(limit).count()
                      << " ms, nothing let it go: " << what << std::endl;
            std::abort();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

}  // namespace seabass::tests
