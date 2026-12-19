// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <vector>

#include "application/ports/removable_media_locator.hpp"
#include "infrastructure/media/media_factory.hpp"

namespace seabass::gui
{

// The one walk of the drives the pages ask for. It may block for as long as a drive does not answer, so it
// is run on a thread of its own, never on the GUI thread (#285). A test holds it with
// infrastructure::media::setStandInSticksForTesting().
inline std::vector<application::DetectedStick> walkDrives()
{
    return infrastructure::media::createRemovableMediaLocator()->detect();
}

}  // namespace seabass::gui
