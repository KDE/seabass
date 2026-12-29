// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "application/bounded_look.hpp"
#include "application/ports/removable_media_locator.hpp"

namespace seabass::infrastructure::media
{

// How long the list of drives waits for one of them (#637). Short, as the
// others wait with it: one that answers later is listed again then. Tests
// change it.
inline std::atomic<int> driveListedWithinMs{3000};

// Counts what Seabass changed on a stick: a look begun before the last change
// may have seen the stick as it was, and does not count as a late answer.
inline std::atomic<unsigned> stickContentsChanges{0};

// Who is told when a drive that was listed as silent has answered after all.
class LateDrives
{
public:
    static LateDrives &instance()
    {
        // Never destroyed: a look left behind may end after main().
        static LateDrives *late = new LateDrives();
        return *late;
    }
    int listen(std::function<void()> onAnswered)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_listeners[++m_last] = std::move(onAnswered);
        return m_last;
    }
    // Nobody is called once this has returned.
    void forget(int listener)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_listeners.erase(listener);
    }
    void answered()
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[listener, onAnswered] : m_listeners) {
            onAnswered();
        }
    }

private:
    std::mutex m_mutex;
    std::map<int, std::function<void()>> m_listeners;
    int m_last = 0;
};

// Asks several drives the same thing, each on a thread of its own, so that one
// that does not answer holds up none of the others (#637). A drive that is
// already known to hang is silent at once and gets no second thread.
template <typename Answer>
class DriveLooks
{
public:
    struct Question
    {
        // The drive as the system names it: another drive, or the same one
        // mounted elsewhere, has another key.
        std::string key;
        // Only reads, and holds all it uses by value: it may be left behind.
        std::function<Answer()> look;
        // Already found silent by another question: not asked again.
        bool knownSilent = false;
    };
    struct Reply
    {
        // Of a silent drive what it answered last, if it ever did.
        std::optional<Answer> answer;
        bool silent = false;
    };

    // One reply for each question, in their order. What a look throws in time
    // is thrown here.
    std::vector<Reply> ask(std::vector<Question> questions)
    {
        const auto until = Clock::now() + std::chrono::milliseconds(driveListedWithinMs.load());
        std::vector<Waiting> waiting(questions.size());
        std::vector<Reply> replies(questions.size());
        std::unique_lock<std::mutex> lock(m_mutex);
        std::set<std::string> asked;
        for (const Question &question : questions) {
            asked.insert(question.key);
        }
        std::erase_if(m_drives, [&](const auto &drive) { return asked.count(drive.first) == 0; });
        for (std::size_t i = 0; i < questions.size(); ++i) {
            std::shared_ptr<Drive> &drive = m_drives[questions[i].key];
            if (!drive) {
                drive = std::make_shared<Drive>();
            }
            waiting[i].drive = drive;
            if (questions[i].knownSilent || (drive->running && drive->running->saidSilent)) {
                waiting[i].settled = true;
                replies[i].silent = true;
            } else if (drive->late && drive->late->changesBefore == stickContentsChanges
                       && Clock::now() - drive->late->ended < LateAnswerHolds) {
                // The answer everybody was just told of. Asked again, a drive
                // that is always this slow would never be listed.
                waiting[i].look = drive->late;
                waiting[i].ours = true;
            } else if (drive->running) {
                // Asked by somebody else, before what this one asks about.
                waiting[i].look = drive->running;
            } else {
                start(waiting[i], questions[i].look);
            }
        }
        for (;;) {
            bool allSettled = true;
            for (std::size_t i = 0; i < questions.size(); ++i) {
                Waiting &one = waiting[i];
                if (one.settled) {
                    continue;
                }
                if (one.look && one.look->ended != Clock::time_point{}) {
                    if (one.ours) {
                        replies[i].answer = one.look->answer;
                        one.settled = true;
                        continue;
                    }
                    if (one.drive->running) {
                        // Begun after that one ended, so late enough for us.
                        one.look = one.drive->running;
                        one.ours = true;
                    } else {
                        start(one, questions[i].look);
                    }
                }
                allSettled = false;
            }
            if (allSettled || Clock::now() >= until) {
                break;
            }
            m_answered.wait_until(lock, until);
        }
        std::exception_ptr thrown;
        for (std::size_t i = 0; i < questions.size(); ++i) {
            Waiting &one = waiting[i];
            if (!one.settled) {
                if (one.look) {
                    one.look->saidSilent = true;
                }
                replies[i].silent = true;
            } else if (one.look && one.look->thrown) {
                thrown = one.look->thrown;
            }
            if (replies[i].silent) {
                replies[i].answer = one.drive->last;
            }
        }
        lock.unlock();
        if (thrown) {
            std::rethrow_exception(thrown);
        }
        return replies;
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds LateAnswerHolds{5};
    struct Look
    {
        bool saidSilent = false;
        unsigned changesBefore = stickContentsChanges;
        Clock::time_point ended;
        std::optional<Answer> answer;
        std::exception_ptr thrown;
    };
    struct Drive
    {
        std::shared_ptr<Look> running;
        std::shared_ptr<Look> late;
        std::optional<Answer> last;
    };
    struct Waiting
    {
        std::shared_ptr<Drive> drive;
        // None when there was no thread to be had: nobody looked, which is no
        // answer.
        std::shared_ptr<Look> look;
        bool ours = false;
        bool settled = false;
    };

    // Called with m_mutex held.
    void start(Waiting &one, std::function<Answer()> work)
    {
        auto look = std::make_shared<Look>();
        ++application::looksRunning;
        try {
            std::thread([this, drive = one.drive, look, work = std::move(work)]() mutable {
                std::optional<Answer> answer;
                std::exception_ptr thrown;
                try {
                    answer.emplace(work());
                } catch (...) {
                    thrown = std::current_exception();
                }
                work = nullptr;
                bool late = false;
                {
                    const std::lock_guard<std::mutex> lock(m_mutex);
                    look->ended = Clock::now();
                    look->answer = std::move(answer);
                    look->thrown = thrown;
                    if (look->answer) {
                        drive->last = look->answer;
                    }
                    if (drive->running == look) {
                        drive->running.reset();
                    }
                    late = look->saidSilent;
                    drive->late = late ? look : nullptr;
                }
                m_answered.notify_all();
                if (late) {
                    LateDrives::instance().answered();
                }
                drive.reset();
                look.reset();
                --application::looksRunning;
            }).detach();
        } catch (const std::system_error &) {
            --application::looksRunning;
            one.look = nullptr;
            return;
        }
        one.drive->running = look;
        one.look = look;
        one.ours = true;
    }

    std::mutex m_mutex;
    std::condition_variable m_answered;
    std::map<std::string, std::shared_ptr<Drive>> m_drives;
};

// The drives the system lists, each mounted one looked into with `lookInto`,
// which fills in what is on it. One that does not answer keeps its place, as
// it was when it last answered, and is marked.
inline std::vector<application::DetectedStick>
lookIntoEach(std::vector<application::DetectedStick> sticks,
             const std::function<void(application::DetectedStick &)> &lookInto)
{
    using Looks = DriveLooks<application::DetectedStick>;
    // Never destroyed: a look left behind may end after main().
    static Looks *looks = new Looks();
    std::vector<Looks::Question> questions;
    std::vector<std::size_t> rows;
    for (std::size_t row = 0; row < sticks.size(); ++row) {
        const application::DetectedStick &stick = sticks[row];
        if (!stick.mounted) {
            continue;
        }
        rows.push_back(row);
        questions.push_back({stick.mountPoint + '\n' + stick.devicePath + '\n' + stick.identity.filesystemUuid + '\n'
                                 + stick.identity.hardwareSerial,
                             [asked = application::DetectedStick(stick), lookInto] {
                                 application::DetectedStick seen = asked;
                                 lookInto(seen);
                                 return seen;
                             }});
    }
    std::vector<Looks::Reply> replies = looks->ask(std::move(questions));
    for (std::size_t i = 0; i < replies.size(); ++i) {
        application::DetectedStick &stick = sticks[rows[i]];
        const bool everAnswered = replies[i].answer.has_value();
        if (everAnswered) {
            stick = std::move(*replies[i].answer);
        }
        stick.silent = replies[i].silent;
        stick.unanswered = replies[i].silent && !everAnswered;
    }
    return sticks;
}

}  // namespace seabass::infrastructure::media
