// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>

namespace seabass::domain
{

// Whether two times this many seconds apart, read at different moments or on
// different computers, can be of one file nobody touched. FAT keeps local
// time: after the change to summer time, or on a trip, it reads whole hours or
// quarters of one earlier or later, 26 hours at most: from UTC-12 to UTC+14.
constexpr bool canBeClockShift(std::int64_t apart)
{
    constexpr std::int64_t QuarterHourSeconds = 15 * 60;
    constexpr std::int64_t LargestShiftSeconds = 26 * 60 * 60;
    constexpr std::int64_t FatStepSeconds = 2;
    const std::int64_t size = apart < 0 ? -apart : apart;
    const std::int64_t rest = size % QuarterHourSeconds;
    return size <= LargestShiftSeconds + FatStepSeconds
        && (rest <= FatStepSeconds || QuarterHourSeconds - rest <= FatStepSeconds);
}

}  // namespace seabass::domain
