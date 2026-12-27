// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cctype>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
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
    // Most are whole milliseconds, and a stream for each, or a new one for each
    // of the others, costs seconds in a record of a large library. Up to 15 digits a double is exact.
    if (std::uint64_t whole = 0; text.size() <= 15 && text.find_first_not_of("0123456789") == std::string_view::npos) {
        std::from_chars(text.data(), text.data() + text.size(), whole);
        out = static_cast<double>(whole);
        return true;
    }
    thread_local std::istringstream in = [] {
        std::istringstream made;
        made.imbue(std::locale::classic());
        return made;
    }();
    in.clear();
    in.str(std::string(text));
    in >> out;
    return !in.fail() && in.eof() && std::isfinite(out);
}

// max_digits10 digits read back as the same double, so a position
// survives the file to the bit.
inline std::string formatDouble(double value)
{
    if (value >= 0 && !std::signbit(value) && value < 1e15 && value == std::floor(value)) {
        return std::to_string(static_cast<std::uint64_t>(value));  // as the stream has it
    }
    thread_local std::ostringstream out = [] {
        std::ostringstream made;
        made.imbue(std::locale::classic());
        made.precision(std::numeric_limits<double>::max_digits10);
        return made;
    }();
    out.str({});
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
