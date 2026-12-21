// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_write_speed.hpp"

#include <algorithm>
#include <cstdio>

namespace seabass::domain
{

namespace
{

double medianOf(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    return n % 2 == 1 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2.0;
}

template <typename Keep>
std::optional<double> newestMedian(const std::vector<WriteSpeedSample> &samples, const std::string &kind, int count,
                                   Keep keep, int *found)
{
    std::vector<double> values;
    for (auto it = samples.rbegin(); it != samples.rend() && static_cast<int>(values.size()) < count; ++it) {
        if (it->kind == kind && it->value > 0.0 && keep(*it)) {
            values.push_back(it->value);
        }
    }
    if (found) {
        *found = static_cast<int>(values.size());
    }
    if (values.empty()) {
        return std::nullopt;
    }
    return medianOf(std::move(values));
}

// Days since the epoch of an ISO 8601 UTC stamp's date; nullopt when it
// is not one.
std::optional<long> dayOf(const std::string &utc)
{
    int y = 0, m = 0, d = 0;
    if (std::sscanf(utc.c_str(), "%4d-%2d-%2d", &y, &m, &d) != 3 || m < 1 || m > 12 || d < 1 || d > 31) {
        return std::nullopt;
    }
    // Days from civil, proleptic Gregorian (H. Hinnant's algorithm).
    y -= m <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const long yoe = y - era * 400;
    const long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

constexpr long kOtherPortRecentDays = 30;

}  // namespace

std::optional<double> recentMedian(const std::vector<WriteSpeedSample> &samples, const StickPort &where,
                                   const std::string &kind, int count, int *found)
{
    return newestMedian(samples, kind, count, [&](const WriteSpeedSample &s) { return where.matches(s); }, found);
}

MeasuredWriteCosts measuredWriteCostsFor(const std::vector<WriteSpeedSample> &samples, const StickPort &where)
{
    const auto pick = [&](const char *kind) {
        if (auto here = recentMedian(samples, where, kind, kWriteSpeedMedianOf)) {
            return here;
        }
        return newestMedian(samples, kind, kWriteSpeedMedianOf, [](const WriteSpeedSample &) { return true; },
                            nullptr);
    };
    MeasuredWriteCosts costs;
    costs.writeBytesPerSec = pick(WriteSpeedSample::kWrite);
    costs.engineEditSeconds = pick(WriteSpeedSample::kEngineEdit);
    costs.oneLibraryEditSeconds = pick(WriteSpeedSample::kOneLibraryEdit);
    costs.foldSeconds = pick(WriteSpeedSample::kFold);
    return costs;
}

std::optional<WriteSpeedSample> nextBaseline(const std::vector<WriteSpeedSample> &samples, const StickPort &where,
                                             const std::string &nowUtc)
{
    int found = 0;
    const auto median = recentMedian(samples, where, WriteSpeedSample::kWrite, kWriteSpeedMedianOf, &found);
    if (!median || found < kWriteSpeedMedianOf) {
        return std::nullopt;
    }
    std::optional<WriteSpeedSample> current;
    for (const auto &s : samples) {
        if (s.kind == WriteSpeedSample::kBaseline && where.matches(s)) {
            current = s;
        }
    }
    WriteSpeedSample next{nowUtc, where.port, where.usbSpeedMbps, WriteSpeedSample::kBaseline, *median};
    if (!current) {
        return next;
    }
    if (*median > current->value) {
        return next;
    }
    if (*median >= 0.75 * current->value) {
        next.value = current->value;
        return next;
    }
    return std::nullopt;
}

std::optional<WriteSpeedSample> baselineFor(const std::vector<WriteSpeedSample> &samples, const StickPort &where)
{
    std::optional<WriteSpeedSample> baseline;
    for (const auto &s : samples) {
        if (s.kind == WriteSpeedSample::kBaseline && where.matches(s)) {
            baseline = s;
        }
    }
    return baseline;
}

std::optional<SlowWriteWarning> slowWriteWarningFor(const std::vector<WriteSpeedSample> &samples,
                                                    const StickPort &where, const std::string &nowUtc)
{
    // No port known (macOS and Windows give none yet): every save lands
    // under the same "" whichever socket the stick sat in, so "this port"
    // and "another port" would be claims the history cannot back.
    if (where.port.empty()) {
        return std::nullopt;
    }
    int found = 0;
    const auto now = recentMedian(samples, where, WriteSpeedSample::kWrite, kWriteSpeedMedianOf, &found);
    if (!now || found < kWriteSpeedMedianOf) {
        return std::nullopt;
    }
    const std::optional<WriteSpeedSample> baseline = baselineFor(samples, where);
    if (!baseline || *now > baseline->value / 2.0) {
        return std::nullopt;
    }
    SlowWriteWarning warning;
    warning.nowBytesPerSec = *now;
    warning.baselineBytesPerSec = baseline->value;
    warning.baselineUntilUtc = baseline->measuredAtUtc;

    // The fastest other port measured lately, by its own recent median.
    const auto today = dayOf(nowUtc);
    std::vector<StickPort> others;
    for (const auto &s : samples) {
        if (s.kind != WriteSpeedSample::kWrite || where.matches(s)) {
            continue;
        }
        const auto day = dayOf(s.measuredAtUtc);
        if (!today || !day || *today - *day > kOtherPortRecentDays) {
            continue;
        }
        const StickPort other{s.port, s.usbSpeedMbps};
        if (std::none_of(others.begin(), others.end(), [&](const StickPort &o) {
                return o.port == other.port && o.usbSpeedMbps == other.usbSpeedMbps;
            })) {
            others.push_back(other);
        }
    }
    for (const auto &other : others) {
        const auto there = recentMedian(samples, other, WriteSpeedSample::kWrite, kWriteSpeedMedianOf);
        if (there && *there >= 2.0 * *now && (!warning.otherPortBytesPerSec || *there > *warning.otherPortBytesPerSec)) {
            warning.otherPortBytesPerSec = there;
        }
    }
    return warning;
}

}  // namespace seabass::domain
