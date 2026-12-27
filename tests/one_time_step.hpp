// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <filesystem>

#include "infrastructure/paths/file_times.hpp"

namespace seabass::testing
{

// While it lives, every file was last written at the same whole even
// second, `ahead` of a clock that stands still: a stick with FAT's or
// exFAT's two-second steps, with everything the test writes in one of them
// (#492). Not left to when a test runs, nor to the disk it runs on.
class OneTimeStep
{
public:
    explicit OneTimeStep(std::chrono::seconds ahead)
    {
        using Time = std::filesystem::file_time_type;
        const Time now = Time::clock::now();
        const Time step = Time(now.time_since_epoch() - now.time_since_epoch() % std::chrono::seconds(2));
        infrastructure::fileTimeHooksForTesting() = {[step](const std::filesystem::path &, Time) { return step; },
                                                     [step, ahead] { return step - ahead; }};
    }
    ~OneTimeStep() { infrastructure::fileTimeHooksForTesting() = {}; }
    // The clock moved on, past the step when far enough. The files' time stays.
    void clockMovesOn(std::chrono::seconds by) const
    {
        auto &clock = infrastructure::fileTimeHooksForTesting().clock;
        clock = [was = clock, by] { return was() + by; };
    }
    OneTimeStep(const OneTimeStep &) = delete;
    OneTimeStep &operator=(const OneTimeStep &) = delete;
};

}  // namespace seabass::testing
