// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>

namespace seabass::infrastructure
{

// Whether the system says that a file's content is not on this computer
// (OneDrive, iCloud Drive), so that reading it would download it. Asked
// without opening the file. False where the system does not say, and on
// Linux, which has no such mark.
bool isOnlineOnly(const std::filesystem::path &file);

}  // namespace seabass::infrastructure
