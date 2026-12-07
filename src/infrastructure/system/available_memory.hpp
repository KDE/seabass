// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>

namespace seabass::infrastructure::system
{

// Memory a new allocation could have now without the system swapping:
// MemAvailable on Linux, free, inactive and purgeable pages on macOS,
// available physical memory on Windows. nullopt when it cannot be read.
std::optional<std::uint64_t> availableMemoryBytes();

// Free swap, which the files of a tmpfs can move to. Linux only; 0 elsewhere
// and when it cannot be read.
std::uint64_t freeSwapBytes();

}  // namespace seabass::infrastructure::system
