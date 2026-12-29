// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "application/ports/removable_media_locator.hpp"

namespace seabass::infrastructure::media
{

// Finds candidate USB sticks and SD cards via IOKit and DiskArbitration:
// every partition of a removable physical drive is reported (a drive with
// no partitions at all as itself), mounted or not, with the on-disk
// signature of either format checked for on any that are mounted. The
// same shape as LinuxRemovableMediaLocator.
class MacRemovableMediaLocator : public application::RemovableMediaLocator
{
public:
    std::vector<application::DetectedStick> detect() override;
    application::StickIdentity identityAt(const std::string &mountPoint) override;
    std::vector<application::DetectedStick> onDisk(const std::string &wholeDiskPath) override;
    std::optional<application::DetectedStick> onDevice(const std::string &devicePath) override;

private:
    // What the system itself knows of the drives. No drive is asked anything.
    std::vector<application::DetectedStick> list();
};

}  // namespace seabass::infrastructure::media
