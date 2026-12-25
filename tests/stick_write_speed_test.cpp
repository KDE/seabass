// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The write speeds saves measure of a stick: which figures a save plans
// with, when a port's baseline moves, when "Writes slowly" shows, and the
// file they are kept in.

// syncs may do nothing: the write speeds are given, none is measured

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "domain/stick_write_speed.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/stick_write_speed_history.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

using namespace seabass::domain;
namespace fs = std::filesystem;

namespace
{

constexpr double MB = 1024.0 * 1024.0;

bool closeTo(double a, double b)
{
    return std::fabs(a - b) < 1e-9 * std::max(1.0, std::fabs(b));
}

WriteSpeedSample sample(const std::string &day, const std::string &port, const char *kind, double value,
                        double mbps = 480.0)
{
    return WriteSpeedSample{day + "T12:00:00Z", port, mbps, kind, value};
}

// `count` write samples of `bytesPerSec` in `port`, one a day from `firstDay` of December.
void addWrites(std::vector<WriteSpeedSample> &out, const std::string &port, int count, double bytesPerSec,
               int firstDay = 1, double mbps = 480.0)
{
    for (int i = 0; i < count; ++i) {
        char day[16];
        std::snprintf(day, sizeof day, "2026-12-%02d", firstDay + i);
        out.push_back(sample(day, port, WriteSpeedSample::kWrite, bytesPerSec, mbps));
    }
}

void testMeasuredCostsPreferThisPort()
{
    const StickPort here{"2-1", 480.0};
    std::vector<WriteSpeedSample> s;
    addWrites(s, "2-1", 3, 9 * MB);
    addWrites(s, "3-2", 3, 30 * MB);
    s.push_back(sample("2026-12-05", "3-2", WriteSpeedSample::kEngineEdit, 0.5));
    s.push_back(sample("2026-12-05", "2-1", WriteSpeedSample::kFold, 0.43));
    const MeasuredWriteCosts c = measuredWriteCostsFor(s, here);
    assert(c.writeBytesPerSec && closeTo(*c.writeBytesPerSec, 9 * MB));
    // None in this port: another port's figure beats none at all.
    assert(c.engineEditSeconds && closeTo(*c.engineEditSeconds, 0.5));
    assert(c.foldSeconds && closeTo(*c.foldSeconds, 0.43));
    assert(!c.oneLibraryEditSeconds);

    // The same port at another link speed is another place.
    const MeasuredWriteCosts other = measuredWriteCostsFor(s, StickPort{"2-1", 5000.0});
    assert(other.writeBytesPerSec);
    const double all = *other.writeBytesPerSec;
    assert(all > 9 * MB && all < 30 * MB);
}

void testMedianOfTheNewestTen()
{
    const StickPort here{"2-1", 480.0};
    std::vector<WriteSpeedSample> s;
    addWrites(s, "2-1", 10, 1 * MB, 1);   // old and slow
    addWrites(s, "2-1", 10, 20 * MB, 11); // the newest ten
    int found = 0;
    const auto median = recentMedian(s, here, WriteSpeedSample::kWrite, kWriteSpeedMedianOf, &found);
    assert(found == 10 && median && closeTo(*median, 20 * MB));

    std::vector<WriteSpeedSample> even;
    even.push_back(sample("2026-12-01", "2-1", WriteSpeedSample::kWrite, 2 * MB));
    even.push_back(sample("2026-12-02", "2-1", WriteSpeedSample::kWrite, 4 * MB));
    assert(closeTo(*recentMedian(even, here, WriteSpeedSample::kWrite, 10), 3 * MB));
    // A zero is never a measurement.
    even.push_back(sample("2026-12-03", "2-1", WriteSpeedSample::kWrite, 0.0));
    assert(closeTo(*recentMedian(even, here, WriteSpeedSample::kWrite, 10), 3 * MB));
}

void testBaseline()
{
    const StickPort here{"2-1", 480.0};
    std::vector<WriteSpeedSample> s;
    addWrites(s, "2-1", 9, 10 * MB);
    assert(!nextBaseline(s, here, "2026-12-10T00:00:00Z"));  // fewer than ten
    addWrites(s, "2-1", 1, 10 * MB, 10);
    auto b = nextBaseline(s, here, "2026-12-10T00:00:00Z");
    assert(b && b->kind == WriteSpeedSample::kBaseline && closeTo(b->value, 10 * MB));
    s.push_back(*b);

    // Somewhat slower: the baseline holds, dated today.
    addWrites(s, "2-1", 10, 8 * MB, 11);
    b = nextBaseline(s, here, "2026-12-20T00:00:00Z");
    assert(b && closeTo(b->value, 10 * MB) && b->measuredAtUtc == "2026-12-20T00:00:00Z");
    s.push_back(*b);

    // Much slower: no new date, so "until <month>" keeps saying when it was last fast.
    std::vector<WriteSpeedSample> slow = s;
    addWrites(slow, "2-1", 10, 3 * MB, 21);
    assert(!nextBaseline(slow, here, "2026-12-30T00:00:00Z"));

    // Faster: the baseline rises.
    addWrites(s, "2-1", 10, 12 * MB, 21);
    b = nextBaseline(s, here, "2026-12-30T00:00:00Z");
    assert(b && closeTo(b->value, 12 * MB));
}

void testSlowWriteWarning()
{
    const StickPort here{"2-1", 480.0};
    std::vector<WriteSpeedSample> s;
    s.push_back(WriteSpeedSample{"2026-11-20T12:00:00Z", "2-1", 480.0, WriteSpeedSample::kBaseline, 10 * MB});
    addWrites(s, "2-1", 10, 5.5 * MB);
    assert(!slowWriteWarningFor(s, here, "2026-12-12T00:00:00Z"));  // above half

    std::vector<WriteSpeedSample> half = s;
    addWrites(half, "2-1", 10, 5 * MB, 11);  // exactly half: warned
    auto w = slowWriteWarningFor(half, here, "2026-12-22T00:00:00Z");
    assert(w && closeTo(w->nowBytesPerSec, 5 * MB) && closeTo(w->baselineBytesPerSec, 10 * MB));
    assert(w->baselineUntilUtc == "2026-11-20T12:00:00Z");
    assert(!w->otherPortBytesPerSec);

    // Nine slow saves are not ten.
    std::vector<WriteSpeedSample> nine;
    nine.push_back(s.front());
    addWrites(nine, "2-1", 9, 2 * MB);
    assert(!slowWriteWarningFor(nine, here, "2026-12-12T00:00:00Z"));

    // No baseline, no warning: slow from the start is the stick, not a change.
    std::vector<WriteSpeedSample> none;
    addWrites(none, "2-1", 10, 1 * MB);
    assert(!slowWriteWarningFor(none, here, "2026-12-12T00:00:00Z"));

    // Another port still fast lately: named. One measured long ago: not.
    std::vector<WriteSpeedSample> other = half;
    addWrites(other, "3-2", 3, 11 * MB, 18);
    w = slowWriteWarningFor(other, here, "2026-12-22T00:00:00Z");
    assert(w && w->otherPortBytesPerSec && closeTo(*w->otherPortBytesPerSec, 11 * MB));

    std::vector<WriteSpeedSample> stale = half;
    for (int i = 0; i < 3; ++i) {
        stale.push_back(WriteSpeedSample{"2026-10-01T12:00:00Z", "3-2", 480.0, WriteSpeedSample::kWrite, 11 * MB});
    }
    w = slowWriteWarningFor(stale, here, "2026-12-22T00:00:00Z");
    assert(w && !w->otherPortBytesPerSec);

    // Another port as slow as this one says nothing about the port.
    std::vector<WriteSpeedSample> alike = half;
    addWrites(alike, "3-2", 3, 6 * MB, 18);
    w = slowWriteWarningFor(alike, here, "2026-12-22T00:00:00Z");
    assert(w && !w->otherPortBytesPerSec);

    // No port known (macOS, Windows): the same slow history says nothing,
    // since a "this port" tooltip would be a guess.
    std::vector<WriteSpeedSample> portless;
    portless.push_back(WriteSpeedSample{"2026-11-20T12:00:00Z", "", 480.0, WriteSpeedSample::kBaseline, 10 * MB});
    addWrites(portless, "", 10, 2 * MB, 11);
    assert(!slowWriteWarningFor(portless, StickPort{"", 480.0}, "2026-12-22T00:00:00Z"));
}

void testHistoryFile(const fs::path &root)
{
    using seabass::infrastructure::local::StickWriteSpeedHistory;
    const fs::path file = root / "write-speed" / "history.tsv";
    StickWriteSpeedHistory history(file);
    assert(history.forStick("A").empty());

    std::vector<WriteSpeedSample> many;
    addWrites(many, "2-1", StickWriteSpeedHistory::kKeep + 5, 1 * MB);
    many.back().value = 7 * MB;
    history.append("A", many);
    history.append("B", {sample("2026-12-01", "2-1", WriteSpeedSample::kFold, 0.4)});
    history.append("A", {WriteSpeedSample{"2026-12-01T00:00:00Z", "2-1", 480.0, WriteSpeedSample::kBaseline, 1 * MB}});
    history.append("A", {WriteSpeedSample{"2026-12-02T00:00:00Z", "2-1", 480.0, WriteSpeedSample::kBaseline, 2 * MB}});

    // Read back by a fresh object: from the file, not memory.
    const auto a = StickWriteSpeedHistory(file).forStick("A");
    int writes = 0;
    int baselines = 0;
    for (const auto &s : a) {
        writes += s.kind == WriteSpeedSample::kWrite ? 1 : 0;
        if (s.kind == WriteSpeedSample::kBaseline) {
            ++baselines;
            assert(closeTo(s.value, 2 * MB) && s.measuredAtUtc == "2026-12-02T00:00:00Z");
        }
        assert(s.port == "2-1" && closeTo(s.usbSpeedMbps, 480.0));
    }
    assert(writes == StickWriteSpeedHistory::kKeep && baselines == 1);
    // The oldest went, the newest stayed, in order.
    assert(closeTo(a[writes - 1].value, 7 * MB));
    const auto b = StickWriteSpeedHistory(file).forStick("B");
    assert(b.size() == 1 && b[0].kind == WriteSpeedSample::kFold);

    // A line this code never wrote is skipped, not fatal.
    {
        std::ofstream out(file, std::ios::app);
        out << "garbage\n2026-12-03T00:00:00Z\tA\t2-1\tnot-a-number\twrite\t1\n";
    }
    assert(StickWriteSpeedHistory(file).forStick("A").size() == a.size());
}

// Two instances: while one holds the history's lock, the other's append
// waits for it instead of writing over what the first is about to write.
void testHistoryLock(const fs::path &root)
{
    using seabass::infrastructure::backup::StickWriteLock;
    using seabass::infrastructure::local::StickWriteSpeedHistory;
    const fs::path file = root / "write-speed-lock" / "history.tsv";
    fs::create_directories(file.parent_path());
    fs::path lockPath = file;
    lockPath += ".lock";

    auto held = std::make_unique<StickWriteLock>(lockPath);
    std::atomic<bool> done{false};
    std::thread other([&] {
        StickWriteSpeedHistory(file).append("A", {sample("2026-12-01", "2-1", WriteSpeedSample::kFold, 0.4)});
        done = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    assert(!done && "append waits while another instance holds the lock");
    assert(StickWriteSpeedHistory(file).forStick("A").empty());
    held.reset();
    other.join();
    assert(StickWriteSpeedHistory(file).forStick("A").size() == 1);

    // Held past the wait: it gives up with an error, and writes nothing.
    held = std::make_unique<StickWriteLock>(lockPath);
    bool threw = false;
    try {
        StickWriteSpeedHistory(file).append("A", {sample("2026-12-02", "2-1", WriteSpeedSample::kFold, 0.5)});
    } catch (const std::runtime_error &) {
        threw = true;
    }
    assert(threw);
    held.reset();
    assert(StickWriteSpeedHistory(file).forStick("A").size() == 1);
}

// The history file open in another program (#271): it is worth no wait, so
// the append gives up at its first try and loses this save's samples only.
// Counted by the tries, not by a clock. The file is let go after a few, so
// that an append that does wait ends, and is seen.
void testHistoryNeverWaitsForAnOpenFile(const fs::path &root)
{
    namespace infrastructure = seabass::infrastructure;
    using infrastructure::local::StickWriteSpeedHistory;
    const fs::path file = root / "open" / "speeds.tsv";
    StickWriteSpeedHistory(file).append("A", {sample("2026-12-01", "2-1", WriteSpeedSample::kFold, 0.4)});

    const auto before = infrastructure::openFileWaits();
    int asked = 0;
    infrastructure::fileIsOpenForTesting() = [&, held = seabass::pathToUtf8(file)](const std::string &path) {
        if (path != held) {
            return false;
        }
        ++asked;
        return infrastructure::openFileWaits() - before < 3;
    };
    bool threw = false;
    try {
        StickWriteSpeedHistory(file).append("A", {sample("2026-12-02", "2-1", WriteSpeedSample::kFold, 0.5)});
    } catch (const std::runtime_error &) {
        threw = true;
    }
    infrastructure::fileIsOpenForTesting() = nullptr;
    const auto tries = infrastructure::openFileWaits() - before;
    std::cerr << "open history file: asked " << asked << " time(s), " << tries << " failed tries\n";
    assert(asked > 0 && "precondition: the append met the open file");
    assert(tries == 1 && "one try, and no wait");
    assert(threw && "the samples that were lost are said");
    assert(StickWriteSpeedHistory(file).forStick("A").size() == 1 && "the file is as it was");

    // Let go of, the next save's samples land.
    StickWriteSpeedHistory(file).append("A", {sample("2026-12-03", "2-1", WriteSpeedSample::kFold, 0.6)});
    assert(StickWriteSpeedHistory(file).forStick("A").size() == 2);
}

// A history that cannot be read is not an empty one (#415): appending to it
// would replace what it holds.
void testUnreadableHistoryIsLeftAlone(const fs::path &root)
{
    namespace infrastructure = seabass::infrastructure;
    using infrastructure::local::StickWriteSpeedHistory;
    const auto appendSays = [](const fs::path &file) {
        try {
            StickWriteSpeedHistory(file).append("A", {sample("2026-12-02", "2-1", WriteSpeedSample::kFold, 0.5)});
        } catch (const std::runtime_error &e) {
            return std::string(e.what());
        }
        return std::string();
    };

    const fs::path file = root / "short-read" / "speeds.tsv";
    StickWriteSpeedHistory(file).append("A", {sample("2026-12-01", "2-1", WriteSpeedSample::kFold, 0.4)});
    infrastructure::readStopsAtForTesting() = [held = seabass::pathToUtf8(file)](const std::string &path) {
        return path == held ? std::optional<std::size_t>(5) : std::nullopt;
    };
    const std::string partRead = appendSays(file);
    infrastructure::readStopsAtForTesting() = nullptr;
    assert(partRead.find("could not read") != std::string::npos && "and the caller is told");
    assert(StickWriteSpeedHistory(file).forStick("A").size() == 1 && "the file is as it was");

    const fs::path loop = root / "unlookable" / "speeds.tsv";
    fs::create_directories(loop.parent_path());
    if (seabass::testing::makeUnlookable(loop)) {
        const std::string said = appendSays(loop);
        assert(said.find("could not read") != std::string::npos && "and the caller is told");
        assert(fs::is_symlink(loop) && "the file is not replaced");
    }
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "stick_write_speed_test";
    testMeasuredCostsPreferThisPort();
    testMedianOfTheNewestTen();
    testBaseline();
    testSlowWriteWarning();
    testHistoryFile(root);
    testHistoryLock(root);
    testHistoryNeverWaitsForAnOpenFile(root);
    testUnreadableHistoryIsLeftAlone(root);
    std::cout << "stick_write_speed_test: ok\n";
    return 0;
}
