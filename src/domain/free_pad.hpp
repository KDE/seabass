// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <array>
#include <cstddef>

namespace seabass::domain
{

constexpr int FreePadCount = 8;

// The pad a loop on pad `pad` can go to where a hot cue holds that pad
// (#516): the lowest other pad nothing takes, 0 for none. `taken[i]` is
// pad i + 1 holding anything in any library (a hot cue, a loop, Engine's
// loop beside its hot cue, a row in OneLibrary's cue table), or being
// given away otherwise. The pad menu and Sync decide by this one rule.
inline int firstFreePad(const std::array<bool, FreePadCount> &taken, int pad)
{
    for (int other = 1; other <= FreePadCount; ++other) {
        if (other != pad && !taken[static_cast<std::size_t>(other - 1)]) {
            return other;
        }
    }
    return 0;
}

}  // namespace seabass::domain
