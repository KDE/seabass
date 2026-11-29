// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cmath>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>

namespace seabass::infrastructure
{

// A double as text in a file of Seabass's own, and back, to the bit.
//
// Not std::to_chars and std::from_chars: for a double, Apple's libc++ has
// the first only since macOS 13.3 and the second only since macOS 26, and
// the macOS package is built for macOS 12 (tools/macos-monterey-dmg.sh).
// Nothing says so on Linux or Windows; the macOS build stops compiling.
// no_float_charconv_test keeps them out of src/ and lib/.
//
// Not snprintf and strtod either: they follow LC_NUMERIC, which
// QCoreApplication sets from the environment on Unix, and under nl_NL
// write and expect a comma. A stream imbued with the classic locale
// knows only the point.

// Reads what exactDoubleText() wrote, and what std::to_chars wrote before
// it: digits, a point, an exponent, a minus sign. The whole text is the
// number, or it is refused: nothing before it (no space, no plus sign),
// nothing after it, nothing that is not finite, nothing out of a double's
// range at either end: a number too small to hold reads as nothing, not
// as 0. A subnormal number may be refused too (libc++ takes the C
// library's word that it is out of range); the positions in milliseconds
// this is for never are.
inline bool parseExactDouble(std::string_view text, double &into)
{
    if (text.empty()) {
        return false;
    }
    for (const char c : text) {
        const bool digit = c >= '0' && c <= '9';
        if (!digit && c != '.' && c != '-' && c != '+' && c != 'e' && c != 'E') {
            return false;
        }
    }
    if (text.front() == '+') {
        return false;
    }
    std::istringstream in{std::string(text)};
    in.imbue(std::locale::classic());
    double value = 0.0;
    in >> value;
    // eof() with nothing left over; peek() sets it where the read stopped
    // exactly at the end without looking further.
    if (in.fail() || (in.peek(), !in.eof()) || !std::isfinite(value)) {
        return false;
    }
    // Underflow: libstdc++ reads "1e-999" as 0 without failing, where
    // std::from_chars and libc++ refuse it. A zero written as one has no
    // digit but 0 before its exponent.
    if (value == 0.0) {
        for (const char c : text) {
            if (c == 'e' || c == 'E') {
                break;
            }
            if (c >= '1' && c <= '9') {
                return false;
            }
        }
    }
    into = value;
    return true;
}

// The shortest of 15, 16 or 17 significant digits that reads back as the
// same double: "0.1" for 0.1, not "0.10000000000000001". 17 always does.
// The text can differ from std::to_chars' in form (1000000 and 0.0001
// where that wrote 1e+06 and 1e-04, now and then a digit more), never in
// the value read back; nothing compares a kept file's text.
inline std::string exactDoubleText(double value)
{
    std::string text;
    for (int digits = std::numeric_limits<double>::digits10; digits <= std::numeric_limits<double>::max_digits10;
         ++digits) {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out.precision(digits);
        out << value;
        text = out.str();
        double back = 0.0;
        if (parseExactDouble(text, back) && back == value) {
            break;
        }
    }
    return text;
}

}  // namespace seabass::infrastructure
