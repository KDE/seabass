// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <thread>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"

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
// answer came (not since it was asked: on a busy computer a question can
// take that long by itself): the loop waits on, and goes on with its other work at its own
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
        const auto told = m_told.find(path);
        if (const auto it = m_heldAt.find(path); (it != m_heldAt.end() && now - it->second < Every)
                                                  || (told != m_told.end() && now - told->second.first < Every)) {
            fromMemory();
            return true;
        }
        m_lastFromMemory = false;
        const bool held = ask();
        if (held) {
            // From when the answer came: a question can itself take that long
            // on a busy computer.
            m_heldAt[path] = paceNow();
        } else {
            forget(path);
        }
        return held;
    }

    // fileIsHeldOpen(path), the whole question: a library file's answer
    // (whoHasOpen()) and any other file's open shared with nobody (#520).
    bool held(const std::string &path)
    {
        return held(path, [&path] { return fileIsHeldOpen(path); });
    }

    // whoHasOpen(path) at this pace, for a caller that goes by the whole
    // answer (ContentStamp::contentSince()): one that another program has it
    // is kept for Every, any other is asked for every time. Each path has
    // its own, so a database's answer is never taken for its log's.
    FileHolders holders(const std::string &path)
    {
        const PaceClock::time_point now = paceNow();
        if (const auto it = m_told.find(path); it != m_told.end() && now - it->second.first < Every) {
            fromMemory();
            return it->second.second;
        }
        m_lastFromMemory = false;
        FileHolders told = whoHasOpen(path);
        if (told.answer == FileHolders::Answer::Others) {
            m_told[path] = {paceNow(), told};  // from when it came, as above
        } else {
            forget(path);
        }
        return told;
    }

    // The next question about `path` asks: right before something is
    // written or given up on.
    void askAfresh(const std::string &path) { forget(path); }

    // Whether the last question answered from an earlier one.
    bool lastFromMemory() const { return m_lastFromMemory; }
    // How many answers came from earlier questions, in all: a loop that sees
    // this move in a pass knows that pass went by one.
    int answersFromMemory() const { return m_fromMemory; }

private:
    void fromMemory()
    {
        m_lastFromMemory = true;
        ++m_fromMemory;
    }
    // Found free: no earlier held answer of it stands any more.
    void forget(const std::string &path)
    {
        m_heldAt.erase(path);
        m_told.erase(path);
    }

    std::map<std::string, PaceClock::time_point> m_heldAt;  // when each was last found held
    std::map<std::string, std::pair<PaceClock::time_point, FileHolders>> m_told;  // whoHasOpen()'s, where Others
    bool m_lastFromMemory = false;
    int m_fromMemory = 0;
};

}  // namespace seabass::infrastructure
