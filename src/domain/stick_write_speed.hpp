// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <vector>

namespace seabass::domain
{

// What saves measured of a stick's writing on this computer, one figure
// per save and kind. Kept per stick, port and USB link speed: the same
// stick writes at another speed in another port (a computer's two USB-C
// ports are not always alike), and a stick that got slow is told from a
// port that is slow only by comparing like with like.
struct WriteSpeedSample
{
    // The kinds a save records. kWrite: bytes per second over the save's
    // scratch commits of a megabyte or more (not Undo archives).
    // kEngineEdit, kOneLibraryEdit: seconds one playlist edit took written
    // straight into that database on the stick. kFold: seconds OneLibrary's
    // WAL fold took after such edits. kBaseline: the port's best write
    // speed, measuredAtUtc the last time the port still wrote about that
    // fast.
    static constexpr const char *kWrite = "write";
    static constexpr const char *kEngineEdit = "edit-engine";
    static constexpr const char *kOneLibraryEdit = "edit-onelibrary";
    static constexpr const char *kFold = "fold";
    static constexpr const char *kBaseline = "baseline";

    std::string measuredAtUtc;  // ISO 8601, "2026-12-14T16:52:00Z"
    std::string port;           // where the stick was plugged in; "" when not known
    double usbSpeedMbps = 0.0;  // the negotiated link; 0 when not known
    std::string kind;
    double value = 0.0;
};

// Where a stick is plugged in, as the samples key it.
struct StickPort
{
    std::string port;
    double usbSpeedMbps = 0.0;

    bool matches(const WriteSpeedSample &s) const { return s.port == port && s.usbSpeedMbps == usbSpeedMbps; }
};

// How many of the newest samples a median is taken over.
constexpr int kWriteSpeedMedianOf = 10;

// The median of the newest kWriteSpeedMedianOf samples of `kind` in
// `where`, or across every port when `where` has none. Samples oldest
// first, as the history keeps them.
struct MeasuredWriteCosts
{
    std::optional<double> writeBytesPerSec;
    std::optional<double> engineEditSeconds;
    std::optional<double> oneLibraryEditSeconds;
    std::optional<double> foldSeconds;
};
MeasuredWriteCosts measuredWriteCostsFor(const std::vector<WriteSpeedSample> &samples, const StickPort &where);

// The median of the newest `count` samples of `kind` in `where`, and how
// many there were. nullopt with none.
std::optional<double> recentMedian(const std::vector<WriteSpeedSample> &samples, const StickPort &where,
                                   const std::string &kind, int count, int *found = nullptr);

// The port's baseline after a save: the best median of ten write samples
// it has seen, dated the last time its median was at least three quarters
// of that. nullopt when there are fewer than ten write samples in the
// port, or nothing changed.
std::optional<WriteSpeedSample> nextBaseline(const std::vector<WriteSpeedSample> &samples, const StickPort &where,
                                             const std::string &nowUtc);

// The stick writes slowly in this port: the median of its last ten saves
// here is at most half the port's baseline.
struct SlowWriteWarning
{
    double nowBytesPerSec = 0.0;
    double baselineBytesPerSec = 0.0;
    std::string baselineUntilUtc;  // when it last wrote about the baseline here
    // Another port on this computer where the stick wrote at least twice
    // as fast within the last 30 days: the port may be the cause.
    std::optional<double> otherPortBytesPerSec;
};
// The port's baseline as the badge reads it: the newest baseline sample of
// this very port and link speed. nullopt with none.
std::optional<WriteSpeedSample> baselineFor(const std::vector<WriteSpeedSample> &samples, const StickPort &where);
std::optional<SlowWriteWarning> slowWriteWarningFor(const std::vector<WriteSpeedSample> &samples,
                                                    const StickPort &where, const std::string &nowUtc);

}  // namespace seabass::domain
