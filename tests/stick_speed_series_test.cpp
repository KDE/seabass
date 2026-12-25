// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The series behind USB Stick Performance's speed graph (#352): one line
// per port and kind, the port's usual speed and the band below half of it,
// and the date the stick got slower, by the badge's own rule.

// syncs may do nothing: the write speeds are given, none is measured

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "domain/stick_speed_series.hpp"

using namespace seabass::domain;

namespace
{
int failures = 0;
void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

std::string day(int n)  // n days from 2026-10-01 (months of 28 days), as a stamp
{
    char buf[40];
    std::snprintf(buf, sizeof buf, "2026-%02d-%02dT10:00:00Z", 10 + n / 28, 1 + n % 28);
    return buf;
}

WriteSpeedSample write(int d, const std::string &port, double mbps, double link = 5000.0)
{
    return {day(d), port, link, WriteSpeedSample::kWrite, mbps * 1.0e6};
}
WriteSpeedSample baseline(int d, const std::string &port, double mbps, double link = 5000.0)
{
    return {day(d), port, link, WriteSpeedSample::kBaseline, mbps * 1.0e6};
}
ReadSpeedSample read(int d, const std::string &port, double mbps)
{
    return {day(d), mbps * 1.0e6, port, 5000.0};
}

const SpeedLine *lineOf(const SpeedSeries &s, const std::string &port, bool write)
{
    for (const SpeedLine &l : s.lines) {
        if (l.port == port && l.write == write) {
            return &l;
        }
    }
    return nullptr;
}
}  // namespace

int main()
{
    const std::string now = "2027-03-01T12:00:00Z";
    const StickPort here{"2-1", 5000.0};

    // No port is known anywhere: one line of reads, one of writes, and no choice to offer.
    {
        const auto s = buildSpeedSeries({read(0, "", 80), read(3, "", 70)}, {write(1, "", 40), write(2, "", 42)},
                                        StickPort{}, {PortScope::OnePort, "2-1"}, now);
        check(!s.portChoiceAvailable, "no port known: no choice");
        check(s.scope == PortScope::AllPorts, "and everything on show whatever was asked");
        check(s.lines.size() == 2 && lineOf(s, "", false) && lineOf(s, "", true), "a line of reads and one of writes");
        check(lineOf(s, "", false)->points.size() == 2 && lineOf(s, "", false)->points[0].mbps == 80.0, "reads in MB/s");
        check(!s.usualWriteMbps && !s.slowSinceUtc, "no usual line, no mark");
        check(!s.enoughForTrend, "two points are no trend");
    }

    // Two ports and reads from before ports were kept: each port its own line; old reads only in "all ports".
    {
        const std::vector<ReadSpeedSample> reads = {read(0, "", 90), read(5, "2-1", 85), read(6, "2-1", 86), read(7, "2-1", 84),
                                                    read(8, "3-2", 30)};
        const std::vector<WriteSpeedSample> writes = {write(1, "2-1", 60), write(2, "3-2", 20)};
        const auto all = buildSpeedSeries(reads, writes, here, {PortScope::AllPorts, ""}, now);
        check(all.portChoiceAvailable && all.ports == (std::vector<std::string>{"2-1", "3-2"}), "ports in the order they appear");
        check(lineOf(all, "", false) && lineOf(all, "2-1", false) && lineOf(all, "3-2", false), "all ports: every line, the portless one too");
        check(all.enoughForTrend, "three reads in one port make a trend");
        check(!all.usualWriteMbps, "with several ports in one picture there is no usual line");

        const auto mine = buildSpeedSeries(reads, writes, here, {PortScope::ThisPort, ""}, now);
        check(mine.scope == PortScope::ThisPort && mine.scopePort == "2-1", "this port is the one it is in");
        check(!lineOf(mine, "", false) && !lineOf(mine, "3-2", false) && lineOf(mine, "2-1", false) && lineOf(mine, "2-1", true),
              "this port: its reads and writes only");

        const auto other = buildSpeedSeries(reads, writes, here, {PortScope::OnePort, "3-2"}, now);
        check(other.lines.size() == 2 && lineOf(other, "3-2", true) && lineOf(other, "3-2", false), "another port: that port's lines");
    }

    // The usual speed is the port's baseline, the band is half of it.
    {
        const auto s = buildSpeedSeries({}, {write(1, "2-1", 90), baseline(1, "2-1", 100), baseline(2, "3-2", 30)}, here,
                                        {PortScope::ThisPort, ""}, now);
        check(s.usualWriteMbps && *s.usualWriteMbps == 100.0, "usual: this port's baseline");
        check(s.bandBelowMbps && *s.bandBelowMbps == 50.0, "the band is below half of it");
        const auto o = buildSpeedSeries({}, {baseline(2, "3-2", 30)}, here, {PortScope::OnePort, "3-2"}, now);
        check(o.usualWriteMbps && *o.usualWriteMbps == 30.0, "another port's own baseline");
    }

    // The date it got slower: the badge's rule, and the first save from which the median stayed at or below the band.
    {
        std::vector<WriteSpeedSample> w;
        for (int i = 0; i < 4; ++i) {
            w.push_back(write(i, "2-1", 100));
        }
        for (int i = 4; i < 14; ++i) {
            w.push_back(write(i, "2-1", 40));
        }
        w.push_back(baseline(3, "2-1", 100));
        check(slowWriteWarningFor(w, here, now).has_value(), "precondition: the badge applies");
        const auto s = buildSpeedSeries({}, w, here, {PortScope::ThisPort, ""}, now);
        // Windows of ten: samples 0..9 hold four fast and six slow, median 40: the sixth slow one (day 9) is the first.
        check(s.slowSinceUtc && *s.slowSinceUtc == day(9), "the mark is at the save the median crossed: " + (s.slowSinceUtc ? *s.slowSinceUtc : "none"));

        // Not on show when the view is not of the port it is in, or of everything.
        check(!buildSpeedSeries({}, w, here, {PortScope::AllPorts, ""}, now).slowSinceUtc, "all ports: no mark");
        check(!buildSpeedSeries({}, w, here, {PortScope::OnePort, "3-2"}, now).slowSinceUtc, "another port: no mark");

        // A recovered stick has no mark: the badge does not hold.
        std::vector<WriteSpeedSample> back = w;
        for (int i = 14; i < 24; ++i) {
            back.push_back(write(i, "2-1", 95));
        }
        check(!slowWriteWarningFor(back, here, now).has_value() && !buildSpeedSeries({}, back, here, {PortScope::ThisPort, ""}, now).slowSinceUtc,
              "back to speed: no mark");

        // Slow, back to speed, slow again: the mark is where it got slower this time.
        std::vector<WriteSpeedSample> twice;
        for (int i = 0; i < 10; ++i) {
            twice.push_back(write(i, "2-1", 40));
        }
        for (int i = 10; i < 20; ++i) {
            twice.push_back(write(i, "2-1", 100));
        }
        for (int i = 20; i < 30; ++i) {
            twice.push_back(write(i, "2-1", 40));
        }
        twice.push_back(baseline(10, "2-1", 100));
        check(slowWriteWarningFor(twice, here, now).has_value(), "precondition: slow again");
        const auto again = buildSpeedSeries({}, twice, here, {PortScope::ThisPort, ""}, now);
        check(again.slowSinceUtc && *again.slowSinceUtc == day(25), "the second slowdown's date, not the first: " + (again.slowSinceUtc ? *again.slowSinceUtc : "none"));

        // Fewer than ten saves: no badge, so no mark.
        const std::vector<WriteSpeedSample> few = {write(0, "2-1", 10), write(1, "2-1", 10), baseline(0, "2-1", 100)};
        check(!buildSpeedSeries({}, few, here, {PortScope::ThisPort, ""}, now).slowSinceUtc, "two saves: points, no mark");
        check(!buildSpeedSeries({}, few, here, {PortScope::ThisPort, ""}, now).enoughForTrend, "and no trend");
    }

    // One port at two link speeds (#352 review): the baseline is the badge's, by port AND link. In the
    // link the stick is at now there is none, so no usual line and no band; in the other one there is.
    {
        const StickPort fast{"2-1", 10000.0};
        const StickPort slow{"2-1", 5000.0};
        std::vector<WriteSpeedSample> w;
        for (int i = 0; i < 12; ++i) {
            w.push_back(write(i, "2-1", 40, 5000.0));
        }
        w.push_back(baseline(0, "2-1", 100, 10000.0));  // only the fast link has a baseline
        const auto s = buildSpeedSeries({}, w, slow, {PortScope::ThisPort, ""}, now);
        check(!s.usualWriteMbps && !s.bandBelowMbps, "no baseline at this link: no usual line, as the badge has none");
        check(!slowWriteWarningFor(w, slow, now).has_value() && !s.slowSinceUtc, "and the badge and the mark agree");
        const auto f = buildSpeedSeries({}, w, fast, {PortScope::ThisPort, ""}, now);
        check(f.usualWriteMbps && *f.usualWriteMbps == 100.0, "at the link that has one, it is drawn");
        // Another port's baseline is read at the link its newest save had.
        std::vector<WriteSpeedSample> o = {write(0, "3-2", 30, 480.0), baseline(0, "3-2", 33, 480.0), baseline(0, "3-2", 99, 5000.0)};
        const auto other = buildSpeedSeries({}, o, here, {PortScope::OnePort, "3-2"}, now);
        check(other.usualWriteMbps && *other.usualWriteMbps == 33.0, "another port: the baseline of the link it was last used at");
    }

    // The newest baseline is the one that counts, as the badge takes it.
    {
        const std::vector<WriteSpeedSample> w = {baseline(0, "2-1", 80), baseline(5, "2-1", 120)};
        const auto s = buildSpeedSeries({}, w, here, {PortScope::ThisPort, ""}, now);
        check(s.usualWriteMbps && *s.usualWriteMbps == 120.0 && s.bandBelowMbps && *s.bandBelowMbps == 60.0, "the newest baseline");
    }

    // A median exactly at the band is slow, as the badge says (at most half).
    {
        std::vector<WriteSpeedSample> w;
        for (int i = 0; i < 4; ++i) {
            w.push_back(write(i, "2-1", 100));
        }
        for (int i = 4; i < 14; ++i) {
            w.push_back(write(i, "2-1", 50));
        }
        w.push_back(baseline(3, "2-1", 100));
        check(slowWriteWarningFor(w, here, now).has_value(), "precondition: at half is slow");
        const auto s = buildSpeedSeries({}, w, here, {PortScope::ThisPort, ""}, now);
        check(s.slowSinceUtc && *s.slowSinceUtc == day(9), "the mark is there too");
        // Just above the band: neither.
        std::vector<WriteSpeedSample> above = w;
        for (std::size_t i = 4; i < 14; ++i) {
            above[i].value = 50.5e6;
        }
        check(!slowWriteWarningFor(above, here, now).has_value()
                  && !buildSpeedSeries({}, above, here, {PortScope::ThisPort, ""}, now).slowSinceUtc,
              "just above half: no badge and no mark");
    }

    // "This port" when the port the stick is in is not known: everything, not an empty graph.
    {
        const std::vector<WriteSpeedSample> w = {write(0, "2-1", 60)};
        const auto s = buildSpeedSeries({read(1, "3-2", 70)}, w, StickPort{}, {PortScope::ThisPort, ""}, now);
        check(s.portChoiceAvailable && s.scope == PortScope::AllPorts && s.scopePort.empty(), "this port, unknown: all ports");
        check(s.lines.size() == 2, "with every line");
        const auto one = buildSpeedSeries({}, w, here, {PortScope::OnePort, ""}, now);
        check(one.scope == PortScope::AllPorts, "one port with no name: all ports");
    }

    // Zeros are not measurements: no point, no usual line.
    {
        const std::vector<WriteSpeedSample> w = {write(0, "2-1", 0), write(1, "2-1", 50), baseline(0, "2-1", 0)};
        const auto s = buildSpeedSeries({read(0, "2-1", 0), read(1, "2-1", 60)}, w, here, {PortScope::ThisPort, ""}, now);
        check(lineOf(s, "2-1", true) && lineOf(s, "2-1", true)->points.size() == 1, "a save of zero is not drawn");
        check(lineOf(s, "2-1", false) && lineOf(s, "2-1", false)->points.size() == 1, "nor a read of zero");
        check(!s.usualWriteMbps && !s.bandBelowMbps, "a baseline of zero is no usual line");
    }

    if (failures != 0) {
        return 1;
    }
    std::printf("stick_speed_series_test: ok\n");
    return 0;
}
