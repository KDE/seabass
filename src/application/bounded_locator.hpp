// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "application/bounded_look.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/removable_media_locator.hpp"

namespace seabass::application
{

// A locator for a task on one drive that must end when that drive does not
// answer (#637): the look then throws, or as soon as `cancel` is set. The
// locator behind it is shared with looks that were left behind.
class BoundedLocator : public RemovableMediaLocator
{
    // First, as its return type is deduced.
    template <typename Look>
    auto answered(Look look)
    {
        auto seen = lookWithin(driveAnswersWithin(), m_cancel, std::move(look));
        if (!seen.answer) {
            throw std::runtime_error(seen.cancelled ? "Stopped. Nothing was changed."
                                                    : "The drive you picked doesn't answer. Nothing was changed on it. Try "
                                                      "again in a moment. If it still doesn't answer and nothing is being "
                                                      "copied to it, unplug it, plug it back in and pick it in the list again.");
        }
        return std::move(*seen.answer);
    }

public:
    BoundedLocator(std::shared_ptr<RemovableMediaLocator> behind, CancellationToken cancel)
        : m_behind(std::move(behind)), m_cancel(std::move(cancel))
    {
    }

    std::vector<DetectedStick> detect() override
    {
        return answered([behind = m_behind] { return behind->detect(); });
    }
    StickIdentity identityAt(const std::string &mountPoint) override
    {
        return answered([behind = m_behind, mountPoint] { return behind->identityAt(mountPoint); });
    }
    std::vector<DetectedStick> onDisk(const std::string &wholeDiskPath) override
    {
        return answered([behind = m_behind, wholeDiskPath] { return behind->onDisk(wholeDiskPath); });
    }
    std::optional<DetectedStick> onDevice(const std::string &devicePath) override
    {
        return answered([behind = m_behind, devicePath] { return behind->onDevice(devicePath); });
    }

private:
    std::shared_ptr<RemovableMediaLocator> m_behind;
    CancellationToken m_cancel;
};

}  // namespace seabass::application
