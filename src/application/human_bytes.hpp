// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>

namespace seabass::application
{

// Byte counts in a message a person reads: "26.0 GiB", not 27917287424.
// The same units and precision as the GUI's humanBytes()
// (gui/backup_changelog_text.hpp), so a size reads the same in a message
// from here as on the page around it.
inline std::string humanBytes(std::uint64_t bytes)
{
    static constexpr const char *Units[] = {"bytes", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    std::ostringstream out;
    if (unit == 0) {
        out << bytes << ' ' << Units[0];
    } else {
        out << std::fixed << std::setprecision(1) << value << ' ' << Units[unit];
    }
    return out.str();
}

}  // namespace seabass::application
