// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace seabass::infrastructure::media
{

// The label the volume mounted at `root` carries itself. The mount folder
// is not always named after it: of two sticks with one name, the second is
// mounted as NAME1 (Linux) or "NAME 1" (macOS). Nothing when `root` is not
// the root of a volume (a folder on the computer), when the volume has no
// label, or when the system does not say. Asks the system, never the stick's
// own files: one call per read of a library.
std::optional<std::string> mountedVolumeLabel(const std::string &root);

// udev's ID_FS_LABEL_ENC as the label it stands for: "\x20" is a space.
std::string decodedUdevLabel(std::string_view encoded);

// Test hook: asked before the system, for a folder that stands in for a
// stick. Nothing answered: the system is asked as always.
inline std::function<std::optional<std::string>(const std::string &root)> volumeLabelForTesting;

}  // namespace seabass::infrastructure::media
