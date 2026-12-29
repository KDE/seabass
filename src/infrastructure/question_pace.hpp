// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <thread>

#include "infrastructure/durable_file_write.hpp"

namespace seabass::infrastructure
{

// The clock of a loop that waits for another program to let go of a file
// (#541): the system's, or a test's, which runs a wait of seconds at once.
using PaceClock = std::chrono::steady_clock;

struct PaceClockForTesting
{
    std::function<PaceClock::time_point()> now;
    std::function<void(std::chrono::milliseconds)> sleepFor;
};

inline PaceClockForTesting &paceClockForTesting()
{
    static PaceClockForTesting clock;
    return clock;
}

inline PaceClock::time_point paceNow()
{
    const auto &clock = paceClockForTesting();
    return clock.now ? clock.now() : PaceClock::now();
}

inline void paceSleep(std::chrono::milliseconds pause)
{
    const auto &clock = paceClockForTesting();
    if (clock.sleepFor) {
        clock.sleepFor(pause);
    } else {
        std::this_thread::sleep_for(pause);
    }
}

// Whether another program has a file open, asked from a loop that waits for
// it to let go (#541). On Windows each question takes the system some 20 ms,
// and a loop that asked every few milliseconds spent its wait asking. One of
// these goes with one loop's one wait, so a new wait asks at once.
//
// The first question about a file is asked at once. A file found held is
// taken as still held, without asking, until Every has passed since that
// question: the loop waits on, and goes on with its other work at its own
// pace. A file found free is never taken as free again: whatever a loop does
// because nobody has the file rests on a question of that same pass. Off
// Windows nobody is ever found holding a file (whoHasOpen()), so nothing is
// ever taken from an earlier answer there.
class QuestionPace
{
public:
    static constexpr std::chrono::milliseconds Every{200};

    // `ask()`, unless `path` was found held less than Every ago.
    bool held(const std::string &path, const std::function<bool()> &ask)
    {
        const PaceClock::time_point now = paceNow();
        if (const auto it = m_heldAt.find(path); it != m_heldAt.end() && now - it->second < Every) {
            m_lastFromMemory = true;
            return true;
        }
        m_lastFromMemory = false;
        const bool held = ask();
        if (held) {
            m_heldAt[path] = now;
        } else {
            m_heldAt.erase(path);
        }
        return held;
    }

    // fileIsHeldOpen(path), the whole question: a library file's answer
    // (whoHasOpen()) and any other file's open shared with nobody (#520).
    bool held(const std::string &path)
    {
        return held(path, [&path] { return fileIsHeldOpen(path); });
    }

    // The next held() of `path` asks: right before something is written or
    // given up on.
    void askAfresh(const std::string &path) { m_heldAt.erase(path); }

    // Whether the last held() answered from an earlier question.
    bool lastFromMemory() const { return m_lastFromMemory; }

private:
    std::map<std::string, PaceClock::time_point> m_heldAt;  // when each was last found held
    bool m_lastFromMemory = false;
};

}  // namespace seabass::infrastructure
