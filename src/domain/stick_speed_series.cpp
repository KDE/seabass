// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_speed_series.hpp"

#include <algorithm>

namespace seabass::domain
{

namespace
{

constexpr double kMegabyte = 1.0e6;

double medianOf(std::vector<double> values)
{
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    return n % 2 == 1 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2.0;
}

void noteLine(std::vector<SpeedLine> &lines, const std::string &port, bool write, SpeedPoint point)
{
    for (SpeedLine &line : lines) {
        if (line.port == port && line.write == write) {
            line.points.push_back(std::move(point));
            return;
        }
    }
    lines.push_back({port, write, {std::move(point)}});
}

void notePort(std::vector<std::string> &ports, const std::string &port)
{
    if (!port.empty() && std::find(ports.begin(), ports.end(), port) == ports.end()) {
        ports.push_back(port);
    }
}

}  // namespace

SpeedSeries buildSpeedSeries(const std::vector<ReadSpeedSample> &reads, const std::vector<WriteSpeedSample> &writes,
                             const StickPort &currentPort, const PortChoice &choice, const std::string &nowUtc)
{
    SpeedSeries series;
    for (const ReadSpeedSample &r : reads) {
        notePort(series.ports, r.port);
    }
    for (const WriteSpeedSample &w : writes) {
        if (w.kind == WriteSpeedSample::kWrite) {
            notePort(series.ports, w.port);
        }
    }
    notePort(series.ports, currentPort.port);
    series.portChoiceAvailable = !series.ports.empty();

    // Where no port can be told, one line of everything, whatever was asked.
    PortScope scope = series.portChoiceAvailable ? choice.scope : PortScope::AllPorts;
    std::string port = choice.port;
    if (scope == PortScope::ThisPort) {
        port = currentPort.port;
        if (port.empty()) {
            scope = PortScope::AllPorts;  // this port is not known: nothing to narrow to
        }
    } else if (scope == PortScope::OnePort && port.empty()) {
        scope = PortScope::AllPorts;
    }
    series.scope = scope;
    series.scopePort = scope == PortScope::AllPorts ? std::string() : port;
    const auto inScope = [&](const std::string &p) { return scope == PortScope::AllPorts || p == port; };

    for (const ReadSpeedSample &r : reads) {
        if (r.bytesPerSecond > 0.0 && inScope(r.port)) {
            noteLine(series.lines, r.port, false, {r.measuredAtUtc, r.bytesPerSecond / kMegabyte});
        }
    }
    for (const WriteSpeedSample &w : writes) {
        if (w.kind == WriteSpeedSample::kWrite && w.value > 0.0 && inScope(w.port)) {
            noteLine(series.lines, w.port, true, {w.measuredAtUtc, w.value / kMegabyte});
        }
    }
    for (const SpeedLine &line : series.lines) {
        if (static_cast<int>(line.points.size()) >= kPointsForTrend) {
            series.enoughForTrend = true;
        }
    }

    // The thin line is one port's own best: with several ports in one picture there is no "usual". Found
    // as the badge finds it, by the port AND the link speed it is plugged in at: the stick's own when it
    // is the port it is in now, else the link of the newest save in that port.
    StickPort shown;
    if (scope != PortScope::AllPorts) {
        shown.port = port;
        if (port == currentPort.port) {
            shown.usbSpeedMbps = currentPort.usbSpeedMbps;
        } else {
            bool seen = false;
            for (const WriteSpeedSample &w : writes) {
                if (w.kind == WriteSpeedSample::kWrite && w.port == port) {
                    shown.usbSpeedMbps = w.usbSpeedMbps;
                    seen = true;
                }
            }
            // No save in that port in the file (aged out): the link its newest baseline was taken at.
            for (const WriteSpeedSample &w : writes) {
                if (!seen && w.kind == WriteSpeedSample::kBaseline && w.port == port) {
                    shown.usbSpeedMbps = w.usbSpeedMbps;
                }
            }
        }
        const std::optional<WriteSpeedSample> baseline = baselineFor(writes, shown);
        if (baseline && baseline->value > 0.0) {
            series.usualWriteMbps = baseline->value / kMegabyte;
            series.bandBelowMbps = baseline->value / 2.0 / kMegabyte;
        }
    }

    // The date it got slower: only while the badge holds in the port it is in now, by its own
    // rule, and only when that port is the one on show.
    const bool showingCurrent = !currentPort.port.empty() && scope != PortScope::AllPorts && port == currentPort.port;
    if (showingCurrent && series.bandBelowMbps && slowWriteWarningFor(writes, currentPort, nowUtc)) {
        std::vector<double> inPort;
        std::vector<const WriteSpeedSample *> samples;
        for (const WriteSpeedSample &w : writes) {
            if (w.kind == WriteSpeedSample::kWrite && w.value > 0.0 && currentPort.matches(w)) {
                inPort.push_back(w.value);
                samples.push_back(&w);
            }
        }
        const double band = *series.bandBelowMbps * kMegabyte;
        // The first window of ten from which every window up to the newest is at or below the band.
        std::optional<std::size_t> since;
        for (std::size_t end = inPort.size(); end >= static_cast<std::size_t>(kWriteSpeedMedianOf); --end) {
            const std::vector<double> window(inPort.begin() + (end - kWriteSpeedMedianOf), inPort.begin() + end);
            if (medianOf(window) > band) {
                break;
            }
            since = end - 1;
            if (end == static_cast<std::size_t>(kWriteSpeedMedianOf)) {
                break;
            }
        }
        if (since) {
            series.slowSinceUtc = samples[*since]->measuredAtUtc;
        }
    }
    return series;
}

}  // namespace seabass::domain
