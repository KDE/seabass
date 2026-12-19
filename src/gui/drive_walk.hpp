// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <utility>
#include <vector>

#include "application/ports/removable_media_locator.hpp"
#include "infrastructure/media/media_factory.hpp"

namespace seabass::gui
{

// The one walk of the drives the pages ask for: the system's locator, or a stand-in while a test has set
// one. It may block for as long as a drive does not answer, so it is run on a thread of its own, never on
// the GUI thread (#285).
inline std::function<std::vector<application::DetectedStick>()> &driveWalkStandIn()
{
    static std::function<std::vector<application::DetectedStick>()> standIn;
    return standIn;
}

// Test seam: what the walk finds, in place of the system's locator, on the thread that walks. A test makes
// a drive that does not answer by blocking in it.
inline void setDriveWalkForTesting(std::function<std::vector<application::DetectedStick>()> walk)
{
    driveWalkStandIn() = std::move(walk);
}

inline std::vector<application::DetectedStick> walkDrives()
{
    if (const auto &standIn = driveWalkStandIn()) {
        return standIn();
    }
    return infrastructure::media::createRemovableMediaLocator()->detect();
}

}  // namespace seabass::gui
