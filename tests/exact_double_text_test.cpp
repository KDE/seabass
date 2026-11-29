// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A double written by exactDoubleText() reads back as the same double, to
// the bit, whatever the locale; what std::to_chars wrote into the kept
// files before it is read as well; and what is not a whole finite number
// is refused (infrastructure/exact_double_text.hpp).

#include "infrastructure/exact_double_text.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <locale>
#include <random>
#include <string>
#include <utility>
#include <vector>

using seabass::infrastructure::exactDoubleText;
using seabass::infrastructure::parseExactDouble;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cout << "FAILED: " << what << "\n";
        ++failures;
    }
}

bool sameBits(double a, double b)
{
    return std::memcmp(&a, &b, sizeof a) == 0;
}

// A locale whose numbers have a comma for the point and a point between
// thousands, as nl_NL and de_DE have: what QCoreApplication makes the
// global one from the environment on Unix.
struct CommaNumbers : std::numpunct<char>
{
    char do_decimal_point() const override { return ','; }
    char do_thousands_sep() const override { return '.'; }
    std::string do_grouping() const override { return "\3"; }
};

void roundTrips(const std::string &where)
{
    const std::vector<double> named = {0.0, -0.0, 1.0, -1.0, 0.1, 0.2, 0.3, 0.1 + 0.2, 1234.5, 60000.0, 1000000.0,
                                       123456789.125, 1e-5, 1e15, 1e20, 1.0 / 3.0, 26.122448979591837, 185142.857142857,
                                       9007199254740993.0, 1.7976931348623157e308, 2.2250738585072014e-308, -599999.999};
    for (const double value : named) {
        const std::string text = exactDoubleText(value);
        double back = 12345.0;
        check(parseExactDouble(text, back) && sameBits(back, value), where + ": " + text + " reads back to the bit");
        check(text.find(',') == std::string::npos, where + ": " + text + " has no comma");
    }
    // Positions in milliseconds as an analysis makes them, and doubles of
    // every size.
    std::mt19937_64 random(20261129);
    std::uniform_real_distribution<double> position(0.0, 7.2e6);
    for (int i = 0; i < 100000; ++i) {
        const double value = position(random);
        double back = 0.0;
        if (!parseExactDouble(exactDoubleText(value), back) || !sameBits(back, value)) {
            check(false, where + ": a position did not read back: " + exactDoubleText(value));
            break;
        }
    }
    for (int i = 0; i < 100000; ++i) {
        std::uint64_t bits = random();
        double value = 0.0;
        std::memcpy(&value, &bits, sizeof value);
        // Finite and not subnormal: see the header on the latter.
        if (!std::isfinite(value) || (value != 0.0 && std::fabs(value) < 2.2250738585072014e-308)) {
            continue;
        }
        double back = 0.0;
        if (!parseExactDouble(exactDoubleText(value), back) || !sameBits(back, value)) {
            check(false, where + ": a double did not read back: " + exactDoubleText(value));
            break;
        }
    }
}

}  // namespace

int main()
{
    roundTrips("classic locale");

    // The short text where there is one, not 17 digits of it.
    check(exactDoubleText(0.1) == "0.1", "0.1 is written 0.1, got " + exactDoubleText(0.1));
    check(exactDoubleText(1234.5) == "1234.5", "1234.5 is written 1234.5, got " + exactDoubleText(1234.5));
    check(exactDoubleText(60000.0) == "60000", "60000 is written 60000, got " + exactDoubleText(60000.0));
    check(exactDoubleText(0.1 + 0.2) == "0.30000000000000004", "0.1 + 0.2 keeps its 17 digits, got "
                                                                  + exactDoubleText(0.1 + 0.2));

    // What std::to_chars wrote into kept files before this: its forms are read.
    const std::vector<std::pair<std::string, double>> written = {
        {"0", 0.0},   {"-0", -0.0},   {"1e+06", 1000000.0}, {"1e-05", 1e-5},  {"123456789.125", 123456789.125},
        {"0.30000000000000004", 0.1 + 0.2}, {"26.122448979591837", 26.122448979591837}, {"1e+20", 1e20},
        {"185142.857142857", 185142.857142857}, {"-1", -1.0}, {".5", 0.5},  {"5.", 5.0}, {"1E3", 1000.0},
        {"0e0", 0.0}, {"0.000", 0.0}, {"0e-999", 0.0}, {"1e-04", 0.0001}, {"1e+05", 100000.0}};
    for (const auto &[text, value] : written) {
        double back = 12345.0;
        check(parseExactDouble(text, back) && sameBits(back, value), "reads " + text);
    }

    // The whole text is one finite number, or it is refused, and what was
    // there before is left alone.
    for (const std::string text : {"", " 1", "1 ", "+1", "1,5", "1.5x", "x1.5", "0x10", "inf", "-inf", "nan", "infinity",
                                   "1e999", "-1e999", "1e-999", "-1e-999", "0.0000001e-400", "1.2.3", "1e", "--1", "e5", ".", "-",
                                   "1\t2", "1\n"}) {
        double into = 777.0;
        check(!parseExactDouble(text, into), "refuses \"" + text + "\"");
        check(into == 777.0, "refusing \"" + text + "\" leaves the value alone");
    }

    // Under a locale with a comma for the point, as the application runs
    // under on a Dutch or German desktop: the same text, the same values.
    const std::locale before = std::locale::global(std::locale(std::locale::classic(), new CommaNumbers));
    roundTrips("comma locale");
    check(exactDoubleText(1234.5) == "1234.5", "under a comma locale 1234.5 is still written 1234.5, got "
                                                 + exactDoubleText(1234.5));
    check(exactDoubleText(1000000.0) == "1000000", "under a comma locale no thousands are grouped, got "
                                                     + exactDoubleText(1000000.0));
    double comma = 777.0;
    check(!parseExactDouble("1,5", comma), "under a comma locale 1,5 is still refused");
    std::locale::global(before);

    if (failures != 0) {
        std::cout << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "exact_double_text_test: all checks passed\n";
    return 0;
}
