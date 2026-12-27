// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure
{

// Files whose content doesn't read, so that only their size, time and first
// bytes can tell a write, looked at until every write from then on moves the
// time (#517). That is once the clock is past the time's step or, for a time
// well ahead of the clock (timeIsWellAhead()), once the file was seen as it is
// for two steps, by a clock that only runs forward: a write now gets the
// clock's time, which is another one until the clock comes near.
//
// It says nothing about the time before: a write in the step the file was
// last written in may have left all three as they were. Who asks has to be
// allowed to lose that one.
class TimeTells
{
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds SeenFor{4};

    explicit TimeTells(const std::vector<std::string> &files)
    {
        for (const std::string &file : files) {
            Seen seen{pathFromUtf8(file), Clock::now(), {}};
            seen.stamp = StickDatabaseStamp::fileStamp(seen.file, 100);
            m_files.push_back(std::move(seen));
        }
    }

    // Looks once more at all of them: whether the time of each tells now.
    bool lookAgain()
    {
        bool all = true;
        for (Seen &seen : m_files) {
            // Before the look: the file is at least that long as it is.
            const Clock::time_point at = Clock::now();
            auto now = StickDatabaseStamp::fileStamp(seen.file, 100);
            if (!now.sameAsFarAsRead(seen.stamp)) {
                m_changed = true;
                seen.since = at;
                seen.stamp = std::move(now);
            }
            all = all && tells(seen, at);
        }
        return all;
    }
    // One of them was seen to change, or could not be looked at.
    bool changed() const { return m_changed; }

    // The files whose time is well ahead of the clock, by normalizedPathKey(),
    // for ContentStamp::goByTimesAhead().
    std::map<std::string, std::filesystem::file_time_type> timesAhead() const
    {
        std::map<std::string, std::filesystem::file_time_type> ahead;
        for (const Seen &seen : m_files) {
            if (seen.stamp.looked && seen.stamp.present && timeIsWellAhead(seen.stamp.modified)) {
                ahead.emplace(application::normalizedPathKey(pathToUtf8(seen.file)), seen.stamp.modified);
            }
        }
        return ahead;
    }

private:
    struct Seen {
        std::filesystem::path file;
        Clock::time_point since;
        StickDatabaseStamp::File stamp;
    };
    static bool tells(const Seen &seen, Clock::time_point at)
    {
        return !seen.stamp.looked || !seen.stamp.present || !timeMayHideAWrite(seen.stamp.modified)
               || (timeIsWellAhead(seen.stamp.modified) && at - seen.since >= SeenFor);
    }

    std::vector<Seen> m_files;
    bool m_changed = false;
};

}  // namespace seabass::infrastructure
