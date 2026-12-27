// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cctype>
#include <charconv>
#include <cmath>
#include <concepts>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// The fields of Seabass's own tab-separated records on the stick. Text goes
// through BackupManifest's escape rule.
namespace seabass::infrastructure::local
{

inline std::vector<std::string_view> splitTabs(std::string_view line)
{
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (true) {
        const std::size_t tab = line.find('\t', start);
        if (tab == std::string_view::npos) {
            fields.push_back(line.substr(start));
            return fields;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
}

template<std::integral T>
bool parseInteger(std::string_view text, T &out)
{
    if (text.empty()) {
        return false;
    }
    const auto result = std::from_chars(text.data(), text.data() + text.size(), out);
    return result.ec == std::errc() && result.ptr == text.data() + text.size();
}

// Streams in the classic locale rather than std::from_chars and
// std::to_chars for doubles, which macOS 12's libc++ does not have.
inline bool parseDouble(std::string_view text, double &out)
{
    if (text.empty() || std::isspace(static_cast<unsigned char>(text.front()))) {
        return false;
    }
    std::istringstream in{std::string(text)};
    in.imbue(std::locale::classic());
    in >> out;
    return !in.fail() && in.eof() && std::isfinite(out);
}

// max_digits10 digits read back as the same double, so a position
// survives the file to the bit.
inline std::string formatDouble(double value)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out.precision(std::numeric_limits<double>::max_digits10);
    out << value;
    return out.str();
}

inline bool parseBool(std::string_view text, bool &out)
{
    if (text == "0" || text == "1") {
        out = text == "1";
        return true;
    }
    return false;
}

}  // namespace seabass::infrastructure::local
