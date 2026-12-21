// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "domain/stick_write_speed.hpp"

namespace seabass::domain
{

// One speed check of a stick's reading, as the performance history keeps it.
struct ReadSpeedSample
{
    std::string measuredAtUtc;
    double bytesPerSecond = 0.0;
    std::string port;  // "" when it could not be told, and for checks made before it was kept
    double usbSpeedMbps = 0.0;
};

struct SpeedPoint
{
    std::string atUtc;
    double mbps = 0.0;  // megabytes per second (10^6 bytes)
};

// The points of one kind in one port, oldest first.
struct SpeedLine
{
    std::string port;  // "" for readings with no port
    bool write = false;
    std::vector<SpeedPoint> points;
};

enum class PortScope
{
    ThisPort,  // the port the stick is in now
    OnePort,   // `port` below
    AllPorts,
};

struct PortChoice
{
    PortScope scope = PortScope::AllPorts;
    std::string port;
};

// What the graph draws (#352), from the two histories.
struct SpeedSeries
{
    std::vector<SpeedLine> lines;
    // The ports the history names, in the order they first appear, without "".
    std::vector<std::string> ports;
    // False where no port is known at all (macOS and Windows for now, and a
    // history with none): one line, and no choice to offer.
    bool portChoiceAvailable = false;
    // The scope the lines are of: the choice made, or all ports where none can be made.
    PortScope scope = PortScope::AllPorts;
    std::string scopePort;
    // The port's best write speed (its baseline), for one port only: the thin
    // line, and half of it the band below it, where "Writes slowly" is said.
    std::optional<double> usualWriteMbps;
    std::optional<double> bandBelowMbps;
    // When the stick got slower in the port it is in now, only while the
    // "Writes slowly" badge holds there (slowWriteWarningFor): the first save
    // from which the median of the last ten has stayed at or below the band.
    std::optional<std::string> slowSinceUtc;
    // Some line has enough points (three) for a trend to mean anything.
    bool enoughForTrend = false;
};

constexpr int kPointsForTrend = 3;

SpeedSeries buildSpeedSeries(const std::vector<ReadSpeedSample> &reads, const std::vector<WriteSpeedSample> &writes,
                             const StickPort &currentPort, const PortChoice &choice, const std::string &nowUtc);

}  // namespace seabass::domain
